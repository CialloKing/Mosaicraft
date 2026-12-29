#include "MosaicGeneration.h"
#include "core/features/FeatureIndex.h"
#include "core/features/FeatureUtils.h"
#include "core/library/storage/LibraryFeatureStore.h"
#include "MosaicPlanning.h"
#include "core/runtime/RuntimeContext.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "third_party/picosha2/picosha2.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <sstream>
#include <string_view>

#ifdef _WIN32
#include <windows.h>
#endif

namespace mosaicraft
{
namespace
{
std::string targetUsageHash(ImageSource &source, const ImageRead &task)
{
    picosha2::hash256_one_by_one hash;
    const auto &meta = source.metadata();
    const auto dimensions = std::to_string(meta.width) + 'x' + std::to_string(meta.height) + '\n';
    hash.process(dimensions.begin(), dimensions.end());
    source.readRows(0, uint32_t(meta.height), [&](const cv::Mat &image)
    {
        const auto rowBytes = size_t(image.cols) * image.elemSize();
        for (int y = 0; y < image.rows; ++y)
        {
            const auto *row = image.ptr<uint8_t>(y);
            hash.process(row, row + rowBytes);
        }
    }, task);
    hash.finish();
    return "pixels-v2:" + picosha2::get_hash_hex_string(hash);
}
} // namespace

bool MosaicEngine::Generation::canceled() const
{
    return runtime.cancellationRequested() || (engine.m_cancelPreview && engine.m_cancelPreview->load(std::memory_order_relaxed));
}

bool MosaicEngine::Generation::prepareTarget()
{
    runtime.stage("preparing_target");
    task = imageRead(&runtime, cfg.threads);

    bool reusedTarget = false;
    if (engine.m_preview || engine.m_renderSelection)
    {
        if (engine.m_preview)
        {
            engine.m_preview->targetStamp = fileStamp(targetPath);
        }
        targetVersion = previewPathVersion(targetPath, task);
        preparedKey = std::to_string(targetVersion) + ":" + std::to_string(cfg.outW) + ":" +
                      std::to_string(cfg.outH) + ":" + std::to_string(cfg.targetPercentMilli);
        reusedTarget = engine.m_previewWorkspace && engine.m_previewWorkspace->targetKey == preparedKey &&
                       !engine.m_previewWorkspace->target.empty();
        if (engine.m_renderSelection && (!targetVersion || targetVersion != engine.m_renderSelection->targetVersion ||
                                 matchingKey(cfg) != engine.m_renderSelection->matchingKey))
        {
            return runtime.fail("preview_stale", "target or matching parameters changed; refresh the preview", "previewId");
        }
    }
    try
    {
        if (reusedTarget)
        {
            target = engine.m_previewWorkspace->target;
        }
        else
        {
            auto source = openImageSource(targetPath, task);
            const auto size = source->metadata().size();
            TargetGeometry geometry;
            std::string error;
            if (!resolveTargetGeometry(size.width, size.height, cfg, geometry, error))
            {
                return runtime.fail("invalid_argument", error, "config");
            }
            // 仍以原始 BGR 像素逐行计算身份，与匹配分辨率及文件封装无关。
            if (!engine.m_preview && !engine.m_matchOnly)
            {
                targetHash = targetUsageHash(*source, task);
            }
            target = TargetImage(source, {geometry.width, geometry.height}, task);
            runtime.metric("inputDiskBytes", double(source->diskBytes()));
            runtime.metric("inputDecoderPeakBytes", double(source->decoderPeakBytes()));
            runtime.metric("inputDecoderMappedBytes", double(source->decoderMappedBytes()));
        }
    }
    catch (const std::exception &error)
    {
        runtime.checkCanceled();
        return runtime.fail("input_unreadable", error.what(), "inputPath", targetPath);
    }
    tilesX = (target.cols + cfg.tileW - 1) / cfg.tileW;
    tilesY = (target.rows + cfg.tileH - 1) / cfg.tileH;
    if (engine.m_preview)
    {
        // The Web viewer maps the original target onto the working grid before mirroring its edges.
        engine.m_preview->referenceSize = target.size();
    }
    const auto totalTiles64 = static_cast<int64_t>(tilesX) * tilesY;
    if (totalTiles64 > INT_MAX)
    {
        return runtime.fail("invalid_argument", "too many tiles", "config");
    }
    totalTiles = static_cast<int>(totalTiles64);
    if (engine.m_previewWorkspace && !reusedTarget)
    {
        // 缓存补边前的目标，改变匹配块大小时可以沿用缩放结果。
        engine.m_previewWorkspace->targetKey = preparedKey;
        engine.m_previewWorkspace->target = target;
    }
    if (canceled())
    {
        return runtime.fail("preview_canceled", "preview canceled");
    }
    return true;
}

bool MosaicEngine::Generation::planOutput()
{
    detail::OutputFormat outputFormat;

    std::string outputError;
    const bool singleImage = cfg.outputMode == OutputMode::Image;
    if (engine.m_preview)
    {
        // 预览的网格与编码器的输出尺寸上限无关。
        outputPlan.tileWidth = cfg.nativeTileW;
        outputPlan.tileHeight = cfg.nativeTileH;
        outputPlan.width = tilesX;
        outputPlan.height = tilesY;
    }
    else if (cfg.outputMode == OutputMode::Html)
    {
        if (!detail::makeOutputPlan({"png", "html"}, outputPath, tilesX, tilesY, cfg.nativeTileW, cfg.nativeTileH,
                                    false, outputPlan, outputError))
        {
            return runtime.fail("invalid_argument", outputError, "outputMode");
        }
    }
    else if (!detail::resolveOutputFormat(targetPath, outputPath, cfg.outputFormat, cfg.formatExplicit,
                                     singleImage, outputFormat, outputError) ||
        !detail::makeOutputPlan(outputFormat, outputPath, tilesX, tilesY, cfg.nativeTileW, cfg.nativeTileH,
                                singleImage, outputPlan, outputError))
    {
        return runtime.fail("invalid_argument", outputError, "format");
    }
    outTileW = outputPlan.tileWidth;
    outTileH = outputPlan.tileHeight;
    const int outW = outputPlan.width, outH = outputPlan.height;
    // 实际编码格式不回写请求和匹配配置；报告、编码及产物使用同一份结果。

    outputConfig = cfg;
    outputConfig.outputFormat = outputPlan.format;
    if (singleImage && !engine.m_preview)
    {
        runtime.planOutput(outputPlan, outputPath);
    }

    // 宽高比校验：DB 特征空间 vs 输出 tile，featW/featH 从meta解析而来
    if (featH <= 0 || featW <= 0) {
        {
            std::ostringstream detail;
            detail << "Invalid DB feature dimensions (" << featW << "x" << featH << ")";
            runtime.fail("library_incompatible", detail.str(), "dbPath", dbPath);
        }
        releaseGpuLib();
        return false;
    }
    float dbAspect = static_cast<float>(featW) / featH;
    float outAspect = static_cast<float>(outTileW) / outTileH;
    if (std::abs(dbAspect - outAspect) > 0.02f)
    {
        std::cout << "  Warning: DB aspect ratio (" << featW << "x" << featH
                  << ") differs from output tile (" << outTileW << "x" << outTileH
                  << "). Output may be distorted." << std::endl;
    }

    const int padRight = tilesX * cfg.tileW - target.cols;
    const int padBottom = tilesY * cfg.tileH - target.rows;
    target.pad({tilesX * cfg.tileW, tilesY * cfg.tileH});

    if (tilesX == 0 || tilesY == 0)
    {
        {
            std::ostringstream detail;
            detail << "Image too small for tile size.";
            runtime.fail("invalid_argument", detail.str(), "config");
        }
        releaseGpuLib();
        return false;
    }

    std::cout << "Tiles: " << tilesX << " x " << tilesY
              << " = " << (static_cast<int64_t>(tilesX) * tilesY)
              << "  (output " << outW << "x" << outH
              << ", tile " << outTileW << "x" << outTileH;
    if (padRight > 0 || padBottom > 0)
    {
        std::cout << ", padded +" << padRight << "x" << padBottom;
    }
    std::cout << ")" << std::endl;
    // 打印宽高比信息
    double srcRatio = static_cast<double>(target.cols) / target.rows;
    double outRatio = static_cast<double>(outW) / outH;
    std::cout << "  Aspect: src=" << std::fixed << std::setprecision(3) << srcRatio
              << " out=" << outRatio << " (diff=" << std::abs(srcRatio - outRatio) << ")"
              << std::endl;
    return true;
}

bool MosaicEngine::Generation::run()
{
    if (!selectDevice() || !prepareTarget())
    {
        return false;
    }

    if (engine.m_preview)
    {
        std::cout << "[Preview] Target " << target.cols << 'x' << target.rows << ", grid " << tilesX << 'x' << tilesY
                  << " (" << totalTiles << " tiles). Reading the library..." << std::endl;
    }
    runtime.stage("reading_library");
    const auto dbOpenStart = Clock::now();
    // 只有小图 CPU fast 单图的配对墙钟通过准入；不向 CUDA、预览或其他输出外推。
    const bool readOnce = MOSAICRAFT_TRIAL_MATCH_READ && !cudaEnabled && !portableRequested &&
                          cfg.scoreMode == ScoreMode::Fast && totalTiles <= 3600 && !engine.m_preview &&
                          !engine.m_renderSelection && cfg.outputMode == OutputMode::Image;
    includeUseCounts = cfg.usePenalty > 0;
    const auto reportRead = [&](size_t completed, size_t total) noexcept
    {
        runtime.advance("reading_library", completed, total, "images", completed == total);
    };

    double snapshotReadMs = 0;
    Database db(dbPath, engine.m_preview ? Database::OpenMode::ReadOnly : Database::OpenMode::Existing,
                readOnce ? &allRecords : nullptr, cfg.benchmark ? &snapshotReadMs : nullptr, includeUseCounts, reportRead);
    if (!db.isOpen())
    {
        return runtime.fail(db.errorCode(), db.error(), "dbPath", dbPath);
    }

    if (cfg.benchmark)
    {
        runtime.metric("matchingSnapshotRead", readOnce ? 1 : 0);
        runtime.metric("databaseOpenValidateMs", Ms(Clock::now() - dbOpenStart).count() - snapshotReadMs);
    }
    if (engine.m_indexSession && (engine.m_indexSession->database != db.path() || engine.m_indexSession->device != actualDevice))
    {
        // 切换库或设备时先释放旧资源，再开始本次任务的图库准备。
        *engine.m_indexSession = {};
    }
    dbCount = readOnce ? static_cast<int>(allRecords.size()) : db.totalCount();
    if (dbCount == 0)
    {
        {
            std::ostringstream detail;
            detail << "Database is empty.";
            runtime.fail(db.errorCode(), detail.str(), "dbPath", dbPath);
        }
        return false;
    }
    std::cout << "Database: " << dbCount << " images" << std::endl;

    if (!readLibraryDimensions(db, featW, featH))
    {
        return runtime.fail("library_incompatible", "Invalid DB feature dimensions. Rebuild the library.",
                            "dbPath", dbPath);
    }
    featPixels = featW * featH;
    featBytes = featPixels * 3;
    std::cout << "  (feature space: " << featW << "x" << featH << ")" << std::endl;
    if (orientOutputTile(cfg, featW, featH))
    {
        std::cout << "  (auto output tile: 320x180, DB is landscape)" << std::endl;
    }

    if (engine.m_preview)
    {
        std::cout << "[Preview] Preparing library features and scoring backend..." << std::endl;
    }
    const auto recordsStart = Clock::now();
    if (!readOnce)
    {
        const auto reportRecords = [&](size_t completed)
        {
            reportRead(completed, dbCount);
        };
        reportRecords(0);
        allRecords = db.allRecords(includeUseCounts, reportRecords);
        if (allRecords.size() != static_cast<size_t>(dbCount))
        {
            return runtime.fail("library_incompatible", db.error().empty()
                ? "Cannot read every Grid row; rebuild the library in a new directory" : db.error(), "dbPath", dbPath);
        }
    }
    runtime.stage("preparing_library");
    if (cfg.benchmark)
    {
        runtime.metric("databaseReadRecordsMs", readOnce ? snapshotReadMs : Ms(Clock::now() - recordsStart).count());
    }
    libraryVersion = engine.m_preview || engine.m_renderSelection
        ? previewLibraryVersion(db.assetKey(), allRecords, featW, featH, includeUseCounts) : 0;
    if (engine.m_renderSelection &&
        (engine.m_renderSelection->dbPath != db.path() || engine.m_renderSelection->libraryVersion != libraryVersion ||
         engine.m_renderSelection->columns != tilesX || engine.m_renderSelection->rows != tilesY ||
         engine.m_renderSelection->indices.size() != static_cast<size_t>(totalTiles) || !previewAssetsCurrent(*engine.m_renderSelection)))
    {
        return runtime.fail("preview_stale", "library or selected images changed; refresh the preview", "previewId");
    }

    // 为 GPU 路径准备连续内存缓冲区，存放 tiny/LBP 特征数据

    struct LibraryGuard
    {
        cuda::GpuLibrary& library;
        ~LibraryGuard()
        {
            cuda::freeLibrary(library);
        }
    } libraryGuard{gpuLib};

    if (!prepareBackends(db) || !planOutput())
    {
        return false;
    }

    // 进度期间隐藏光标，消除 \r 回行首时光标闪烁导致的"跳动"视觉
#ifdef _WIN32
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_CURSOR_INFO ci;
    bool cursorWasVisible = GetConsoleCursorInfo(hOut, &ci) && ci.bVisible;
    struct CursorRestoreGuard
    {
        HANDLE hOut = nullptr;
        bool restore = false;
        CONSOLE_CURSOR_INFO original{};
        ~CursorRestoreGuard()
        {
            if (restore) SetConsoleCursorInfo(hOut, &original);
        }
    };
    CursorRestoreGuard cursorRestore{hOut, cursorWasVisible, ci};
    if (cursorWasVisible) {
        CONSOLE_CURSOR_INFO hidden = ci;
        hidden.bVisible = FALSE;
        SetConsoleCursorInfo(hOut, &hidden);
    }
#endif

    return match(db);
}
} // namespace mosaicraft
