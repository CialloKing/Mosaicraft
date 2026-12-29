#include "BuildPipeline.h"
#include "core/features/FeatureUtils.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/app/RequestValidation.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"
#include "compute/cuda/TemplateFeatureSizes.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <conio.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace mosaicraft
{
namespace fs = std::filesystem;

namespace
{
constexpr int EXIT_ERR_DB = 2;

static bool stdinIsTty()
{
#ifdef _WIN32
    return _isatty(_fileno(stdin)) != 0;
#else
    return isatty(fileno(stdin)) != 0;
#endif
}
} // namespace

static ServiceResult runBuild(BuildRequest request, RuntimeContext &runtime) try
{
    runtime.stage("validating");
    if (request.normalizeOnly)
    {
        std::lock_guard<std::mutex> lock(pipelineMutex());
        return normalizeImages(request, runtime);
    }
    const auto commandStart = std::chrono::steady_clock::now();
    std::string validationError, validationField;
    if (!validateBuildRequest(request, validationError, &validationField))
    {
        return runtimeFailure(runtime, 1, validationError, "invalid_argument", validationField);
    }
    if (request.inputDir.empty())
    {
        return runtimeFailure(runtime, 1, "inputDir is required", "invalid_argument", "inputDir");
    }
    std::lock_guard<std::mutex> pipelineLock(pipelineMutex());

    auto output = u8path(request.outputDir.empty() ? "library" : request.outputDir);
    auto databasePath = request.dbPath.empty() ? output / "mosaicraft.db"
                                               : u8path(resolveDbPathForService(request.dbPath));
    const auto dbPath = pathToUtf8(fs::absolute(databasePath).lexically_normal());
    std::optional<Database> database;
    const auto openError = [&]()
    {
        return runtimeFailure(runtime, EXIT_ERR_DB, "cannot open database: " + dbPath + "; " + database->error(),
                              database->errorCode(), "dbPath", dbPath);
    };
    if (request.appendMode)
    {
        database.emplace(dbPath, Database::OpenMode::Recover);
        if (!database->isOpen())
        {
            return openError();
        }
        // 恢复、读取库尺寸和追加共用同一把独占锁，期间不能让其他任务看到暂存路径。
        std::string recoveryError;
        if (!recoverLibraryIngest(*database, recoveryError) || !recoverLibraryColorOrder(*database, recoveryError))
        {
            return runtimeFailure(runtime, EXIT_ERR_DB, recoveryError, "library_unavailable", "dbPath", dbPath);
        }
        if (!readLibraryDimensions(*database, request.normalizeWidth, request.normalizeHeight))
        {
            return runtimeFailure(runtime, EXIT_ERR_DB, "invalid library feature dimensions", "library_incompatible",
                                  "dbPath", dbPath);
        }
        output = u8path(database->path()).parent_path();
    }
    output = fs::weakly_canonical(fs::absolute(output));
    const auto outputDir = pathToUtf8(output);

    runtime.stage("scanning");
    std::vector<std::string> files;
    fs::path input;
    try
    {
        input = fs::canonical(u8path(request.inputDir));
        detail::scanSourceImages(input, request.recursive, runtime, [&](const fs::directory_entry &entry)
        {
            files.push_back(pathToUtf8(entry.path()));
            if (files.size() % 64 == 0)
            {
                runtime.advance("source_files", files.size(), -1, "images");
            }
        });
    }
    catch (const fs::filesystem_error &error)
    {
        return runtimeFailure(runtime, 1, "cannot scan input directory: " + std::string(error.what()),
                              "input_unreadable", "inputDir", request.inputDir);
    }
    runtime.advance("source_files", files.size(), -1, "images", true);
    std::sort(files.begin(), files.end());
    std::cout << "Found " << files.size() << " image(s) in " << request.inputDir << std::endl;
    if (files.empty() && (!database || database->totalCount() == 0))
    {
        return runtimeFailure(runtime, 1, "no supported images found", "input_unreadable", "inputDir", request.inputDir);
    }

    std::error_code ec;
    const bool inputIsOutput = fs::equivalent(input, output, ec);
    const cv::Size requestedSize(request.normalizeWidth, request.normalizeHeight);
    std::set<fs::path> reservedPaths;
    const auto reserveExistingPaths = [&](Database &db)
    {
        for (const auto &record : db.metadataRecords(false))
        {
            reservedPaths.insert(fs::absolute(u8path(record.filePath)).lexically_normal());
        }
    };
    if (inputIsOutput)
    {
        if (!database && fs::exists(u8path(dbPath)))
        {
            database.emplace(dbPath, Database::OpenMode::Build);
            if (!database->isOpen())
            {
                return openError();
            }
        }
        if (database)
        {
            reserveExistingPaths(*database);
        }
        // 历史素材已入库。只检查新文件，避免重新导入旧格式或在检查失败前改名。
        auto next = files.begin();
        for (auto file = files.begin(); file != files.end(); ++file)
        {
            const auto path = u8path(*file);
            if (reservedPaths.count(path.lexically_normal()))
            {
                continue;
            }
            bool requiresPngRewrite = false;
            const auto image = ImageNormalizer::readLibrarySource(*file, &requiresPngRewrite);
            if (image.empty())
            {
                runtime.emit("warning", "source_skipped", "cannot decode source or signature does not match",
                             "inputDir", *file);
                continue;
            }
            if (requiresPngRewrite)
            {
                return runtimeFailure(runtime, 1, "in-place library PNG has oversized iTXt: " + *file +
                                      "; use a separate output directory", "invalid_argument", "inputDir", *file);
            }
            if (ImageNormalizer::libraryOutputExtension(*file) != pathToUtf8(path.extension()) ||
                image.size() != requestedSize)
            {
                return runtimeFailure(runtime, 1, "in-place library image requires conversion or resizing: " + *file +
                                      "; use a separate output directory", "invalid_argument", "inputDir", *file);
            }
            if (next != file)
            {
                *next = std::move(*file);
            }
            ++next;
        }
        files.erase(next, files.end());
    }

    // 模型或指定的推理设备不可用时，在写入图库前结束任务。
    SmartCropSessions cropSessions(request, runtime, files.size(), false);
    auto &smartCrop = cropSessions.primary;
    const bool useDualCrop = !inputIsOutput && cropSessions.secondary.has_value();
    ec.clear();
    fs::create_directories(output, ec);
    if (ec)
    {
        return runtimeFailure(runtime, 1, "cannot create output directory: " + outputDir, "output_write_failed",
                              "outputDir", outputDir);
    }
    if (!database)
    {
        database.emplace(dbPath, Database::OpenMode::Build);
        if (!database->isOpen())
        {
            return openError();
        }
    }
    Database &db = *database;
    BuildVisuals visuals;
    const auto existingCount = db.totalCount();
    if (!request.appendMode && !request.forceMode && existingCount > 0)
    {
        if (!request.allowPrompt || !stdinIsTty())
        {
            return runtimeFailure(runtime, 1, "library already exists; use library add or choose a new directory",
                                  "operation_failed", "dbPath", dbPath);
        }
        std::cout << "Database has " << existingCount
                  << " records. Continue building and renumber the entire library by color? [y/N] " << std::flush;
        const char answer = static_cast<char>(std::getchar());
        if (answer != 'y' && answer != 'Y')
        {
            return ServiceResult::success("aborted");
        }
    }
    if (!request.appendMode && !db.createTables(request.normalizeWidth, request.normalizeHeight))
    {
        return runtimeFailure(runtime, EXIT_ERR_DB, db.error().empty() ? "cannot create database tables" : db.error(),
                              db.errorCode(), "dbPath", dbPath);
    }


    if (existingCount > 0 &&
        (db.getMeta("feature_w") != std::to_string(request.normalizeWidth) ||
         db.getMeta("feature_h") != std::to_string(request.normalizeHeight)))
    {
        return runtimeFailure(runtime, 1, "feature dimensions differ; use a new library directory/database",
                              "library_incompatible", "dbPath", dbPath);
    }

    // 入库前持久化尺寸；首次建库被中断后，已有记录仍可用同样尺寸继续追加。
    if (!db.setMeta("feature_w", std::to_string(request.normalizeWidth)) ||
        !db.setMeta("feature_h", std::to_string(request.normalizeHeight)))
    {
        return runtimeFailure(runtime, EXIT_ERR_DB, "cannot save library dimensions", "operation_failed", "");
    }

    auto tBuildStart = std::chrono::steady_clock::now();
    auto tNormStart = tBuildStart;

    auto normalizer = smartCrop ? smartCrop->normalizer(request.normalizeWidth, request.normalizeHeight)
                                : ImageNormalizer(request.normalizeWidth, request.normalizeHeight, {}, nullptr, &runtime, request.threads);
    std::vector<std::string> outPaths(files.size());
    std::vector<uint8_t> okFlags(files.size(), 0);
    // 新图片先用临时名字，避免失败文件和旧编号阻碍最终全库颜色排序。
    if (!inputIsOutput)
    {
        reserveExistingPaths(db);
    }
    std::optional<LibraryIngest> ingest;
    if (!inputIsOutput)
    {
        ingest.emplace(db, output);
    }

    size_t nameIndex = 0;
    bool hasPreencodeOutput = false;
#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
    const auto outputPixelBytes = normalizer.standaloneOutputPixelBytes();
#endif
    for (size_t i = 0; i < files.size(); ++i)
    {
        if (inputIsOutput)
        {
            outPaths[i] = files[i];
            continue;
        }
        fs::path candidate;
        const auto extension = ImageNormalizer::libraryOutputExtension(files[i]);
#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
        hasPreencodeOutput = hasPreencodeOutput ||
            detail::canPreencodeCropOutput(extension, outputPixelBytes, request.encoding);
#endif
        do
        {
            char name[64];
            snprintf(name, sizeof(name), ".mosaicraft-new-%06zu%s",
                     nameIndex++, extension.c_str());
            candidate = u8path(outputDir) / name;
        } while (fs::exists(candidate) || reservedPaths.count(fs::absolute(candidate).lexically_normal()));
        reservedPaths.insert(fs::absolute(candidate).lexically_normal());
        outPaths[i] = pathToUtf8(ingest->staging() / candidate.filename());
    }

    build_detail::BuildPipeline pipeline{request, runtime, db, dbPath, visuals, files, outPaths, okFlags,
                                         normalizer, ingest, cropSessions, inputIsOutput, requestedSize,
                                         useDualCrop, tNormStart};
    return pipeline.run(outputDir, commandStart, hasPreencodeOutput);
}
catch (const ImageNormalizer::WriteError &error)
{
    return runtimeFailure(runtime, 2, error.what(), "library_write_failed", "outputDir", request.outputDir);
}
catch (const SmartCropError &error)
{
    const auto policy = request.cropDevice.value_or(CropDevice::Auto);
    return runtimeFailure(runtime, 1, error.what(), error.code(),
                          policy == CropDevice::Cuda || usesVulkanCropDevice(policy) ? "cropDevice" : "cropMode");
}

ServiceResult BuildService::run(const BuildRequest &request) const
{
    RuntimeContext runtime;
    return run(request, runtime);
}

ServiceResult BuildService::run(const BuildRequest &request, RuntimeContext &runtime) const
{
    auto result = runBuild(request, runtime);
    // SQLite 最终关闭后再刷新图库文件指纹。
    for (const auto &item : runtime.snapshot().artifacts)
    {
        if (item.kind == "database")
        {
            runtime.artifact(item.id, item.kind, item.path, item.mime);
        }
    }
    return runtimeResult(std::move(result), runtime);
}
} // namespace mosaicraft
