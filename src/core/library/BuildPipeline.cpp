#include "BuildPipeline.h"
#include "core/features/FeatureUtils.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/app/RequestValidation.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"
#include "compute/cuda/TemplateFeatureSizes.h"
#include "compute/portable/PortableCompute.h"

#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string_view>
#include <utility>

namespace mosaicraft::build_detail
{
void AppendBenchmark::report(RuntimeContext &runtime, int threads) const
{
    std::cout << "  Library append benchmark (overlapping worker times are not wall time):\n";
    const auto emit = [&](const char *key, double value)
    {
        runtime.metric(key, value);
        std::cout << "    " << key << ": " << value << '\n';
    };
    const auto timing = [&](const char *key, const BenchmarkSample &sample)
    {
        if (sample.calls)
        {
            emit(key, sample.ms);
        }
    };
    emit("threadsRequested", threads);
    if (normalizeSlots)
    {
        emit("normalizeWorkerSlots", normalizeSlots);
    }
    if (featureSlots)
    {
        emit("libraryFeatureWorkerSlots", featureSlots);
    }
    timing("normalizeWorkerMs", normalization.normalize);
    timing("assetEncodeWorkerMs", normalization.encode);
    timing("assetWriteWorkerMs", normalization.write);
    timing("pixelHashMs", hash);
    timing("sqlLookupMs", sql);
    timing("batchDedupMs", batchDedup);
    timing("batchTransactionMs", transaction);
    timing("batchBlobWriteMs", blobWrite);
    timing("batchCommitMs", commit);
    timing("normalizeQueueProducerWaitWorkerMs", producerWait);
    timing("normalizeQueueConsumerWaitMs", consumerWait);
    emit("sqlLookupCount", sql.calls);
    emit("sqlDuplicateCount", sqlHits);
    emit("batchDuplicateCount", batchDuplicates);
    emit("committedBatchCount", commit.calls);
}

bool BuildPipeline::publishBatch(const std::vector<ImageRecord *> &records)
{
    try
    {
        if (ingest)
        {
            ingest->publish(records);
        }
        return true;
    }
    catch (const std::exception &exception)
    {
        runtime.fail("library_write_failed", exception.what(), "dbPath", dbPath);
        return false;
    }
}

void BuildPipeline::completeNormalization(size_t index, bool saved)
{
    if (saved)
    {
        ++normDone;
        okFlags[index] = true;
    }
    const int processed = ++normalizationProcessed;
    runtime.advance("normalization", processed, files.size(), "images", processed == files.size());
    if (processed % 200 == 0 || processed == static_cast<int>(files.size()))
    {
        std::cout << "\r  normalize " << processed << "/" << files.size() << "                    " << std::flush;
    }
}

bool BuildPipeline::normalizeOne(size_t index, cv::Mat *pixels, ImageNormalizer::LibraryTimings *timings)
{
    std::unique_lock<std::mutex> budget(singleWorkerBudget, std::defer_lock);
    if (request.threads == 1)
    {
        budget.lock();
    }
    const auto &input = files[index];
    const auto &output = outPaths[index];
    const bool saved = normalizer.processLibraryImage(input, output, request.encoding, pixels, timings);
    completeNormalization(index, saved);
    return saved;
}

void BuildPipeline::runCropSchedule(std::function<void(size_t, cv::Mat)> consume, const std::function<void()> &checkCanceled)
{
    const auto accept = [&](size_t index, cv::Mat pixels)
    {
        completeNormalization(index, !pixels.empty());
        consume(index, std::move(pixels));
    };
    const auto paths = [&](size_t index)
    {
        return detail::NormalizePaths{files[index], outPaths[index]};
    };
    if (useDualCrop)
    {
        auto other = cropSessions.secondary->normalizer(request.normalizeWidth, request.normalizeHeight);
        const detail::DualCropLibraryOutput sink{
            request.encoding,
            [&](std::size_t index, cv::Mat pixels)
            {
                checkCanceled();
                accept(index, std::move(pixels));
            }
        };
        detail::runDualSmartCropPipeline(normalizer, other, files.size(), [&](std::size_t index)
        {
            checkCanceled();
            return paths(index);
        }, {}, cropTimings, normalizedQueueBudget, cropSessions.vulkanMaxPixels, &sink);
        return;
    }
#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
    const detail::CudaCropLibraryOutput sink{
        request.encoding, accept,
        static_cast<std::size_t>(cropSchedule.encodeWorkers()), cropSchedule.readWorkers()
    };
    cropSchedule.run(request, *smartCrop, files.size(), paths, {}, cropTimings, checkCanceled, &sink);
#endif
}

std::string BuildPipeline::pixelHash(const cv::Mat &image)
{
    BenchmarkTimer timer(profile ? &profile->hash : nullptr);
    return hashMatForBuild(image);
}

bool BuildPipeline::isDuplicate(const std::string &hash, std::set<std::string> &pendingHashes)
{
    const bool existing = [&]()
    {
        BenchmarkTimer timer(profile ? &profile->sql : nullptr);
        return db.existsByHash(hash);
    }();
    if (existing)
    {
        if (profile)
        {
            ++profile->sqlHits;
        }
        return true;
    }
    // 保持短路：图库中已有的哈希不进入本批的集合。
    BenchmarkTimer timer(profile ? &profile->batchDedup : nullptr);
    const bool duplicate = !pendingHashes.insert(hash).second;
    if (profile && duplicate)
    {
        ++profile->batchDuplicates;
    }
    return duplicate;
}

bool BuildPipeline::writeImage(const ImageRecord &record, const TextureFeatures &texture)
{
    BenchmarkTimer timer(profile ? &profile->blobWrite : nullptr);
    return db.insertImage(record, texture);
}

bool BuildPipeline::commitBatch()
{
    BenchmarkTimer timer(profile ? &profile->commit : nullptr);
    return db.advanceRevisions(true) && db.commitTransaction();
}

ServiceResult BuildPipeline::run(const std::string &outputDir, Clock::time_point commandStart,
                                 [[maybe_unused]] bool hasPreencodeOutput)
{
    runtime.stage("preparing_images");
    if (!inputIsOutput)
    {
        runtime.advance("normalization", 0, files.size(), "images");
    }
    runtime.advance("features", 0, files.size(), "images");
    runtime.advance("database_write", 0, -1, "records");
    FeatureExtractor extractor;
    compute::Device portableDevice;
    bool portableRequested = false;
    const bool autoFeatures = request.backend == BackendPolicy::Auto && request.device == "auto";
    const bool autoVulkan = compute::automaticVulkan(request.backend, request.device);
    if (autoVulkan || request.backend == BackendPolicy::Vulkan ||
        request.backend == BackendPolicy::Metal || request.device != "auto")
    {
        try
        {
            portableDevice = compute::select(request.backend, request.device);
            portableRequested = portableDevice.backend == BackendPolicy::Vulkan || portableDevice.backend == BackendPolicy::Metal;
        }
        catch (const std::exception &error)
        {
            return runtimeFailure(runtime, 4, error.what(), "gpu_required", "device");
        }
    }
    const auto preflight = autoVulkan || portableRequested || request.backend == BackendPolicy::Cpu || request.device == "cpu"
        ? cuda::CudaAvailability{} : cuda::queryCudaAvailability();
    if (request.backend == BackendPolicy::Cuda && !preflight.available)
    {
        return runtimeFailure(runtime, 4, "CUDA was explicitly requested but is unavailable: " + preflight.reason,
                              "cuda_required", "backend");
    }
    if (preflight.available)
    {
        runtime.gpuDevice(preflight.pciBus);
    }
    if (!portableRequested && request.backend != BackendPolicy::Cpu && request.device != "cpu" && !preflight.available)
    {
        const auto &reason = autoVulkan ? portableDevice.reason : preflight.reason;
        runtime.emit("warning", autoVulkan ? "vulkan_unavailable" : "cuda_unavailable", reason);
        runtime.backends("cpu", "none", reason);
        std::cout << (autoVulkan ? "Vulkan" : "CUDA") << " unavailable; using CPU before extraction: " << reason << std::endl;
    }
    runtime.computeIdentity(portableRequested ? portableDevice.id
        : preflight.available ? "cuda:" + std::to_string(preflight.device) : "cpu", scoreModeName(ScoreMode::Compatible),
        portableRequested ? "portable-v1" : preflight.available ? "cuda-v6" : "cpu-v6");
    bool gpuOk = false;
#ifdef MOSAICRAFT_CUDA
    gpuOk = preflight.available && cuda::hasTemplateFeatures(request.normalizeWidth, request.normalizeHeight);
#endif
    if (gpuOk && normThreads > 1)
    {
        // CUDA 管线的消费者也执行哈希和提交，给它保留一个 CPU 工作名额。
        --normThreads;
    }
    normThreads = int(cpuWorkers(files.size(), normThreads));
    runtime.backends(gpuOk ? "template_cuda" : "cpu", "none");

#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
    const auto *cropPipeline = std::getenv("MOSAICRAFT_SMART_CROP_PIPELINE");
    const bool cropScheduleRequested = smartCrop && !inputIsOutput && !useDualCrop &&
        smartCrop->initialDevice() == CropDevice::Cuda && (!cropPipeline || std::string_view(cropPipeline) != "0");
    cropThreadBudget = normalizationWorkerCount(request.threads) - 1;
    if (cropScheduleRequested)
    {
        // 同卡的模板上传缓冲会延后分配，给它留下实际的批次工作集。
        const uint64_t featureReserve = preflight.available && preflight.device == smartCrop->cudaDevice()
            ? (gpuOk ? gpuBatch * (pixelsPerImage + 4096) : templatePixelBudget) : 0;
        const bool allPngInputs = std::all_of(files.begin(), files.end(), detail::isPngCropInput);
        cropSchedule.configure(request, *smartCrop, files.size(), cropThreadBudget, featureReserve, hasPreencodeOutput,
                               allPngInputs);
    }
    useCropSchedule = useCropSchedule || cropSchedule.usesPipeline();
#endif

    if (request.appendMode)
    {
        visuals.before = summarizeColors(db.averageColors());
    }
    visuals.scanned = files.size();

    // In-place builds also validate their existing files here when template CUDA is disabled.
    if (auto failure = runTemplateQueue(gpuOk, autoFeatures, extractor))
    {
        return std::move(*failure);
    }
    if (!gpuOk)
    {
        if (auto failure = runOrderedBatches(portableDevice, portableRequested, autoFeatures, autoVulkan, preflight))
        {
            return std::move(*failure);
        }
    }

    runtime.checkCanceled();
    if (smartCrop)
    {
        auto *secondary = cropSessions.secondary ? &*cropSessions.secondary : nullptr;
        smartCrop->report(secondary);
        if (secondary)
        {
            secondary->finish();
            runtime.metric("smartCropDualOverlapMs", cropTimings.dualOverlapMs);
        }
        smartCrop->finish();
    }
    std::string ingestError;
    if (ingest && !ingest->finish(ingestError))
    {
        return runtimeFailure(runtime, 2, ingestError, "library_write_failed", "dbPath", dbPath);
    }
    if (inserted == 0 && db.totalCount() == 0)
    {
        return runtimeFailure(runtime, 1, "no readable images could be indexed", "input_unreadable", "inputDir",
                              request.inputDir);
    }

    runtime.advance("database_write", inserted, inserted, "records", true);
    runtime.stage("reordering_library");
    const auto tColorStart = std::chrono::steady_clock::now();
    ColorOrderResult colorResult;
    std::string colorError;
    if (!reorderLibraryByColor(db, outputDir, colorResult, colorError, &runtime))
    {
        return runtimeFailure(runtime, 1, "cannot reorder library by color: " + colorError, "library_unavailable",
                              "dbPath", dbPath);
    }
    const double colorSeconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - tColorStart).count();
    std::cout << "Color order: " << colorResult.computed << " colors computed, "
              << colorResult.renamed << " images renamed (" << std::fixed << std::setprecision(3)
              << colorSeconds << "s)" << std::endl;
    std::cout << "  Color validation (paths+keys): " << colorResult.validationMs << " ms\n"
              << "  Color sorting: " << colorResult.sortingMs << " ms\n"
              << "  Color filesystem moves: " << colorResult.fileMoves << '\n'
              << "  Color filesystem/SQL writing: " << colorResult.writingMs << " ms\n";

    std::cout << std::endl;
    std::cout << "Done: " << inserted << " images indexed, "
              << db.totalCount() << " total in database." << std::endl;

    using Ms = std::chrono::milliseconds;
    auto normMs = std::chrono::duration_cast<Ms>(tNormEnd - tNormStart + batchNormalization).count();
    // 重排和特征提取分别计时，不能把大量文件重命名算作 GPU 特征耗时。
    auto gpuMs = gpuOk && gpuDone.load() == 0 ? 0 :
        std::chrono::duration_cast<Ms>(tColorStart - tGpuStart - batchNormalization).count();
    if (!gpuOk && !inputIsOutput)
    {
        runtime.metric("normalizedPixelsReused", normDone.load());
    }

    std::cout << "  Phase timing: normalize " << std::fixed << std::setprecision(1) << normMs / 1000.0
              << "s | " << (gpuOk ? "template CUDA" : usedCompatibleFeatures ? "generic CUDA" : "CPU")
              << " features " << gpuMs / 1000.0
              << "s | color ordering " << colorSeconds << "s";
    std::cout << std::endl;

    std::cout << "Feature resolution: " << request.normalizeWidth << "x" << request.normalizeHeight << std::endl;
    const auto wallMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - commandStart).count();
    std::cout << "  Build total (wall, including scan and color order): " << wallMs << " ms\n";
    if (gpuOk)
    {
        std::cout << "  GPU normalization/features overlap; child timings are not additive.\n";
    }

    runtime.stage("finalizing");
    visuals.normalized = normDone.load();
    visuals.inserted = inserted;
    runtime.metric("totalMs", wallMs);
    runtime.metric("normalizeMs", normMs);
    runtime.metric("libraryFeaturesMs", gpuMs);
    runtime.metric("reorderMs", colorSeconds * 1000);
#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
    if (cropScheduleRequested)
    {
        runtime.metric("smartCropLibraryProcessedImages", normalizationProcessed.load());
        runtime.metric("smartCropLibrarySavedImages", normDone.load());
        cropSchedule.report(runtime, cropTimings);
        if (useCropSchedule)
        {
            runtime.metric("smartCropReadDecodeMs", cropTimings.readDecodeMs);
            runtime.metric("smartCropCropMs", cropTimings.cropMs);
            runtime.metric("smartCropEncodeWriteMs", cropTimings.encodeWriteMs);
            if (static_cast<size_t>(normDone.load()) == files.size())
            {
                cropSchedule.save();
            }
        }
    }
#endif
    try
    {
        visuals.after = summarizeColors(db.averageColors());
        visuals.hasColors = true;
    }
    catch (const std::exception &error)
    {
        runtime.emit("warning", "analysis_write_failed", error.what());
    }
    runtime.buildVisuals(std::move(visuals));
    runtime.artifact("library", "database", resolveDbPathForService(dbPath), "application/vnd.sqlite3");
    runtime.artifact("library-directory", "directory", outputDir);
    if (profile)
    {
        profile->report(runtime, request.threads);
    }
    return ServiceResult::success("build completed");
}
} // namespace mosaicraft::build_detail
