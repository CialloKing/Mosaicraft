#include "NormalizeService.h"
#include "core/normalize/crop/CudaCropPipeline.h"
#include "core/runtime/HostMemory.h"
#include "core/library/LibraryPng.h"
#include "core/mosaic/MosaicService.h"
#include "core/output/OutputPublication.h"
#include "core/app/RequestValidation.h"
#include "core/normalize/crop/SmartCropSession.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <set>
#include <string_view>
#include <thread>

namespace mosaicraft
{
bool detail::scanSourceImages(const std::filesystem::path &root, bool recursive, RuntimeContext &runtime,
                              const std::function<void(const std::filesystem::directory_entry &)> &collect)
{
    namespace fs = std::filesystem;
    bool complete = true;
    const auto isDirectoryLink = [](const fs::directory_entry &entry, std::error_code &error)
    {
#ifdef _WIN32
        // MSVC may not report a junction as a symlink. Never descend into a parent via a junction.
        const auto attributes = GetFileAttributesW(entry.path().c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES)
        {
            const auto code = GetLastError();
            error.assign(code, std::system_category());
        }
        return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
        return entry.is_symlink(error);
#endif
    };
    const auto skip = [&](const fs::path &path, const std::error_code &error)
    {
        complete = false;
        runtime.emit("warning", "source_scan_skipped", "cannot inspect source: " + error.message(),
                     "inputDir", pathToUtf8(path));
    };
    // Keep siblings reachable even when opening or advancing one directory fails.
    std::vector<fs::path> pending{root};
    while (!pending.empty())
    {
        runtime.checkCanceled();
        const auto directory = std::move(pending.back());
        pending.pop_back();
        std::error_code error;
        fs::directory_iterator it(directory, error);
        while (!error && it != fs::directory_iterator{})
        {
            runtime.checkCanceled();
            const auto &entry = *it;
            const auto status = entry.status(error);
            if (recursive && fs::is_directory(status))
            {
                if (!isDirectoryLink(entry, error) && !error)
                {
                    pending.push_back(entry.path());
                }
            }
            else if (fs::is_regular_file(status) && !ImageNormalizer::libraryOutputExtension(pathToUtf8(entry.path())).empty())
            {
                collect(entry);
            }
            if (error)
            {
                skip(entry.path(), error);
            }
            it.increment(error);
        }
        if (error)
        {
            if (directory == root)
            {
                throw fs::filesystem_error("cannot enumerate input directory", root, error);
            }
            skip(directory, error);
        }
    }
    return complete;
}

int normalizationWorkerCount(int requestedThreads)
{
    return static_cast<int>(cpuLimit(requestedThreads));
}

static ServiceResult normalizeImagesImpl(const BuildRequest &request, RuntimeContext &runtime, [[maybe_unused]] bool legacyTrial) try
{
    namespace fs = std::filesystem;
    std::string error, field;
    if (!validateBuildRequest(request, error, &field))
    {
        return runtimeFailure(runtime, 1, error, "invalid_argument", field);
    }
    const auto input = fs::weakly_canonical(u8path(request.inputDir));
    const auto output = fs::weakly_canonical(u8path(request.outputDir));
    if (pathWithin(input, output) || pathWithin(output, input))
    {
        return runtimeFailure(runtime, 1, "normalization input and output directories must not overlap",
                              "invalid_argument");
    }
    if (!fs::is_directory(input) || (fs::exists(output) && (!fs::is_directory(output) || !fs::is_empty(output))))
    {
        return runtimeFailure(runtime, 1,
                              "normalization requires an input directory and a new or empty output directory",
                              "invalid_argument");
    }
    std::vector<fs::path> files;
    try
    {
        detail::scanSourceImages(input, request.recursive, runtime, [&](const fs::directory_entry &entry)
        {
            files.push_back(entry.path().lexically_relative(input));
        });
    }
    catch (const fs::filesystem_error &error)
    {
        return runtimeFailure(runtime, 1, error.what(), "input_unreadable", "inputDir", request.inputDir);
    }
    std::sort(files.begin(), files.end());
    if (files.empty())
    {
        return runtimeFailure(runtime, 1, "no supported images found", "input_unreadable");
    }
    const auto policy = request.cropDevice.value_or(CropDevice::Auto);
    const bool dual = policy == CropDevice::CudaVulkan;
    const bool useVulkan = usesVulkanCropDevice(policy);
    const char *diagnosticField = useVulkan || policy == CropDevice::Cuda ? "cropDevice" : "cropMode";
    const char *setting = std::getenv("MOSAICRAFT_SMART_CROP_PIPELINE");
    const std::string_view trial = setting ? setting : "";
    std::optional<SmartCropSessions> sessions;
    const auto start = std::chrono::steady_clock::now();
    try
    {
        sessions.emplace(request, runtime, files.size(), true, legacyTrial);
    }
    catch (const SmartCropError &problem)
    {
        return runtimeFailure(runtime, 1, problem.what(), problem.code(), diagnosticField);
    }
    auto &smartCrop = sessions->primary;
    auto &secondary = sessions->secondary;
    const auto vulkanMaxPixels = sessions->vulkanMaxPixels;
    if (smartCrop && (useVulkan || trial == "0" || trial == "1"))
    {
        runtime.metric("smartCropStartupMs", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
    fs::create_directories(output);
    if (request.recursive)
    {
        // Prepare each relative output directory once before starting parallel writers.
        std::set<fs::path> directories;
        for (const auto &file : files)
        {
            if (const auto parent = file.parent_path(); !parent.empty() && directories.insert(parent).second)
            {
                fs::create_directories(output / parent);
            }
        }
    }
    // 保留原后缀以区分同名的不同格式。转换输出也不能覆盖已有同名 PNG。
    std::set<fs::path> names(files.begin(), files.end());
    std::vector<std::string> destinations;
    for (const auto &file : files)
    {
        auto name = u8path(ImageNormalizer::standaloneOutputPath(pathToUtf8(file)));
        if (name != file)
        {
            while (!names.insert(name).second)
            {
                name += ".png";
            }
        }
        destinations.push_back(pathToUtf8(output / name));
    }
    std::atomic<size_t> completed{0}, failed{0};
    const auto paths = [&](std::size_t index)
    {
        return detail::NormalizePaths{pathToUtf8(input / files[index]), destinations[index]};
    };
    const auto complete = [&](bool ok)
    {
        if (!ok)
        {
            ++failed;
        }
        const auto processed = ++completed;
        // Fast CUDA batches can finish within the progress throttle interval.
        runtime.advance("images", processed, files.size(), "images", processed == files.size());
    };
    const auto process = [&](std::size_t index, ImageNormalizer &normalizer, ImageNormalizer::StandaloneTimings *timings)
    {
        const auto [source, destination] = paths(index);
        complete(normalizer.processStandaloneImage(source, destination, nullptr, timings));
    };
    runtime.stage("normalizing");
    if (!smartCrop)
    {
        WorkerPool workers(cpuWorkers(files.size(), request.threads));
        workers.run(files.size(), [&](size_t index)
        {
            ImageNormalizer normalizer(request.normalizeWidth, request.normalizeHeight, {}, nullptr, &runtime, request.threads);
            process(index, normalizer, nullptr);
        });
    }
    else
    {
        bool pipeline = dual;
#if MOSAICRAFT_SMART_CROP_CUDA && defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
        // 只为分别通过同后端字节一致性与性能门槛的模式默认开启。
        const bool defaultPipeline = request.cropMode == CropMode::SmartReal || request.cropMode == CropMode::SmartAnime;
        pipeline = pipeline || (trial != "0" && (defaultPipeline || trial == "1") && smartCrop->initialDevice() == CropDevice::Cuda &&
                   files.size() >= 8 && normalizationWorkerCount(request.threads) >= 3);
#endif
        if (useVulkan && !dual)
        {
            pipeline = trial != "0" && files.size() >= 8 && normalizationWorkerCount(request.threads) >= 3;
        }
#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
        detail::CudaCropSchedule schedule;
        const bool cudaSessionPolicy = pipeline && !useVulkan && !dual &&
            smartCrop->initialDevice() == CropDevice::Cuda;
        if (cudaSessionPolicy)
        {
            schedule.configure(request, *smartCrop, files.size(), normalizationWorkerCount(request.threads));
        }
#endif
        const bool measure = pipeline || trial == "0" || trial == "1";
        ImageNormalizer::StandaloneTimings timings;
        const auto processStart = std::chrono::steady_clock::now();
        auto processingEnd = processStart;
        const auto emitStats = [&]()
        {
            smartCrop->report(secondary ? &*secondary : nullptr);
#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
            if (cudaSessionPolicy)
            {
                schedule.report(runtime, timings);
            }
#endif
            if (measure)
            {
                runtime.metric("smartCropPipeline", pipeline ? 1 : 0);
                runtime.metric("smartCropReadDecodeMs", timings.readDecodeMs);
                runtime.metric("smartCropCropMs", timings.cropMs);
                runtime.metric("smartCropEncodeWriteMs", timings.encodeWriteMs);
                runtime.metric("smartCropWaitInputMs", timings.waitInputMs);
                runtime.metric("smartCropWaitOutputMs", timings.waitOutputMs);
                if (pipeline && !dual
#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
                    && !schedule.usesPipeline()
#endif
                )
                {
                    runtime.metric("smartCropWaitDecodeMs", timings.decodeWaitMs);
                }
                if (dual)
                {
                    runtime.metric("smartCropDualOverlapMs", timings.dualOverlapMs);
                    runtime.metric("smartCropDualVulkanMaxPixels", static_cast<double>(vulkanMaxPixels));
                    runtime.metric("smartCropDualPendingPeak", static_cast<double>(timings.dualPendingPeak));
                    runtime.metric("smartCropDualQueuePeakBytes", static_cast<double>(timings.dualQueuePeakBytes));
                }
            }
            const auto end = processingEnd == processStart ? std::chrono::steady_clock::now() : processingEnd;
            const double seconds = std::chrono::duration<double>(end - processStart).count();
            runtime.metric("smartCropImagesPerSecond", seconds > 0 ? (completed.load() - failed.load()) / seconds : 0);
        };
        try
        {
            auto normalizer = smartCrop->normalizer(request.normalizeWidth, request.normalizeHeight);
            if (secondary)
            {
                auto other = secondary->normalizer(request.normalizeWidth, request.normalizeHeight);
                const auto budget = hostBufferBudget(8);
                detail::runDualSmartCropPipeline(normalizer, other, files.size(), [&](std::size_t index)
                {
                    runtime.checkCanceled();
                    return paths(index);
                }, complete, timings,
                                                 budget, vulkanMaxPixels);
                secondary->finish();
            }
#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
            else if (schedule.usesPipeline())
            {
                schedule.run(request, *smartCrop, files.size(), paths, complete, timings, [&]()
                {
                    runtime.checkCanceled();
                });
            }
#endif
            else if (pipeline)
            {
                const auto budget = hostBufferBudget(8);
                detail::runSmartCropPipeline(normalizer, files.size(), paths, complete, timings, budget);
            }
            else
            {
                for (size_t index = 0; index < files.size(); ++index)
                {
                    process(index, normalizer, measure ? &timings : nullptr);
                }
            }
            processingEnd = std::chrono::steady_clock::now();
            smartCrop->finish();
#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
            if (!failed)
            {
                schedule.save();
            }
#endif
        }
        catch (const SmartCropError &problem)
        {
            emitStats();
            const auto processed = completed.load();
            runtime.advance("images", processed, files.size(), "images", true);
            const auto saved = processed - failed.load();
            std::string message = problem.what();
            if (request.stagedNormalization)
            {
                message += "; no outputs published";
            }
            else if (saved)
            {
                runtime.artifact("normalized-partial", "directory", pathToUtf8(output));
                message += "; " + std::to_string(saved) + " completed outputs kept in " + pathToUtf8(output);
            }
            return runtimeFailure(runtime, 1, message, problem.code(), diagnosticField);
        }
        emitStats();
#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
        if (schedule.limited())
        {
            runtime.emit("info", "smart_crop_cuda_sessions_limited", "Some CUDA images waited for memory or needed a device retry", "cudaSessions");
        }
#endif
    }
    if (failed == files.size())
    {
        return runtimeFailure(runtime, 1, "no images could be normalized", "input_unreadable");
    }
    runtime.artifact("normalized", "directory", pathToUtf8(output));
    return ServiceResult::success("images normalized without creating a database");
}
catch (const ImageNormalizer::WriteError &error)
{
    return runtimeFailure(runtime, 2, error.what(), "output_write_failed", "outputDir", request.outputDir);
}

ServiceResult normalizeImages(const BuildRequest &request, RuntimeContext &runtime)
{
    return normalizeImagesImpl(request, runtime, false);
}

std::optional<ServiceResult> runCliSmartCropExperiment(const BuildRequest &request, RuntimeContext &runtime)
{
    const auto *setting = std::getenv("MOSAICRAFT_SMART_CROP_EXPERIMENT");
    if (!request.normalizeOnly || (request.cropDevice && usesVulkanCropDevice(*request.cropDevice)) ||
        !setting || !*setting)
    {
        return std::nullopt;
    }
    const std::string_view experiment(setting);
    if ((experiment != "vulkan" && experiment != "dual") || request.cropMode == CropMode::Center ||
        request.cropDevice.value_or(CropDevice::Auto) != CropDevice::Auto)
    {
        return runtimeFailure(runtime, 1, "Vulkan trial requires CLI smart normalization and the default crop-device policy",
                              "invalid_argument", "cropDevice");
    }
    auto trial = request;
    trial.cropDevice = experiment == "dual" ? CropDevice::CudaVulkan : CropDevice::Vulkan;
    std::lock_guard<std::mutex> lock(pipelineMutex());
    return runtimeResult(normalizeImagesImpl(trial, runtime, true), runtime);
}
} // namespace mosaicraft
