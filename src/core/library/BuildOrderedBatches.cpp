#include "BuildPipeline.h"
#include "core/features/FeatureUtils.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/app/RequestValidation.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"
#include "compute/cuda/TemplateFeatureSizes.h"
#include "compute/portable/PortableCompute.h"
#include "compute/cuda/features/CompatibleFeatures.h"

#include <algorithm>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

namespace mosaicraft::build_detail
{
namespace fs = std::filesystem;

namespace
{
// 下一批只写已保留的临时素材名。若当前批提交失败，先收束线程再撤销尚未交接的文件。
struct PendingNormalized
{
    WorkerPool *pool;
    const std::vector<std::string> &paths;
    const std::vector<uint8_t> &saved;
    std::vector<cv::Mat> images;
    std::vector<ImageRecord> records;
    size_t first = 0;
    ~PendingNormalized()
    {
        if (!images.empty())
        {
            try
            {
                pool->wait();
            }
            catch (...)
            {
                // 主批已失败；仍须清理其他工作线程成功写出的暂存。
            }
            for (size_t i = 0; i < images.size(); ++i)
            {
                if (saved[first + i])
                {
                    std::error_code ec;
                    fs::remove(u8path(paths[first + i]), ec);
                }
            }
        }
    }
};
} // namespace

std::optional<ServiceResult> BuildPipeline::runOrderedBatches(const compute::Device &portableDevice,
                                                               bool &portableRequested, bool autoFeatures,
                                                               bool autoVulkan, const cuda::CudaAvailability &preflight)
{
    tGpuStart = std::chrono::steady_clock::now();
    const auto pixelBudget = hostBufferBudget(8);
    // 同目录输入的尺寸可能不同，单张处理保证超预算图片独占批次。
    size_t batchLimit =
        inputIsOutput ? 1 : std::min(files.size(), std::max<size_t>(1, pixelBudget / pixelsPerImage));
    const int slots = normThreads;
    const bool overlap = MOSAICRAFT_TRIAL_BUILD_AHEAD && !inputIsOutput && !smartCrop && !portableRequested &&
                         slots >= 4 && pixelsPerImage <= pixelBudget / 2 && files.size() > batchLimit;
    if (overlap)
    {
        // 扩容后仍保留下一批，让解码能与特征提取重叠。
        batchLimit = std::min({batchLimit, pixelBudget / 2 / pixelsPerImage, files.size() / 2});
    }
    const int producers = overlap ? slots / 2 : normThreads;
    int featureThreads = overlap ? slots - producers - 1 : request.threads;
#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
    if (cropSchedule.usesPipeline())
    {
        const auto occupied = cropSchedule.sessions() + cropSchedule.readWorkers() +
                              cropSchedule.encodeWorkers() + cropSchedule.modelWorkers();
        featureThreads = std::min(slots, std::max(1, cropThreadBudget - occupied));
    }
#endif
    WorkerPool workers(cpuWorkers(batchLimit, featureThreads));
    std::unique_ptr<WorkerPool> normalizers;
    if (!inputIsOutput && !smartCrop)
    {
        normalizers = std::make_unique<WorkerPool>(static_cast<unsigned>(producers));
    }
    compute::FeatureWorkspace portableFeatures(portableDevice);
    cuda::CompatibleFeatureWorkspace compatible;
    cuda::CompatibleTimings compatibleTimings;
    const bool compatibleRequested = !files.empty() && preflight.available &&
        !cuda::hasTemplateFeatures(request.normalizeWidth, request.normalizeHeight);
    const bool portableReady = !files.empty() && portableRequested && portableFeatures.prepare(request.normalizeWidth,
        request.normalizeHeight, static_cast<int>(batchLimit), pixelBudget,
        static_cast<size_t>(std::min<uint64_t>(portableDevice.maxBufferBytes, pixelBudget)));
    if (!files.empty() && portableRequested && !portableReady)
    {
        if (!autoVulkan)
        {
            return runtimeFailure(runtime, 4, "required GPU feature resources unavailable", "gpu_required", "backend");
        }
        // 此时尚未提取特征或提交批次，继续原有有序 CPU 流水线。
        const char *reason = "Vulkan feature resources unavailable; using CPU before extraction";
        runtime.emit("warning", "vulkan_resource_fallback", reason);
        runtime.backends("cpu", "none", reason);
        runtime.computeIdentity("cpu", scoreModeName(ScoreMode::Compatible), "cpu-v6");
        portableRequested = false;
    }
    // 正式对照只证明新建 CPU 图库获益；追加及其他后端保持原先的哈希位置。
    const bool producerHash = MOSAICRAFT_TRIAL_BUILD_HASH && !request.appendMode &&
                              !inputIsOutput && !compatibleRequested && !portableRequested;
    bool compatibleReady = portableReady || (compatibleRequested &&
        compatible.prepare(request.normalizeWidth, request.normalizeHeight, static_cast<int>(batchLimit),
                           pixelBudget, true));
    if (compatibleReady)
    {
        batchLimit = static_cast<size_t>(portableReady ? portableFeatures.capacity() : compatible.capacity());
    }
    std::cout << "Features: " << (portableReady ? backendName(portableDevice.backend) : compatibleReady ? "generic CUDA (CPU compatible)" : "CPU")
              << " (ordered batches, max " << batchLimit << " images, " << pixelBudget / hostMiB
              << " MiB buffer budget)" << std::endl;
    if (compatibleRequested && !compatibleReady)
    {
        if (!autoFeatures)
        {
            return runtimeFailure(runtime, 4, "required CUDA feature resources unavailable", "cuda_required");
        }
        runtime.emit("warning", "cuda_resource_fallback",
                     "Generic CUDA resources unavailable; using CPU before extraction.");
        runtime.computeIdentity("cpu", scoreModeName(ScoreMode::Compatible), "cpu-v6");
        std::cout << "  Generic CUDA resources unavailable; using CPU before extraction." << std::endl;
    }
    runtime.backends(portableReady ? backendName(portableDevice.backend) : compatibleReady ? "compatible_cuda" : "cpu", "none");
    struct CropStream
    {
        std::mutex mutex;
        std::condition_variable changed;
        std::queue<cv::Mat> pixels;
        std::thread producer;
        std::atomic<bool> stopped{false};
        bool done = false;

        ~CropStream()
        {
            if (producer.joinable())
            {
                {
                    std::lock_guard lock(mutex);
                    stopped = true;
                }
                changed.notify_all();
                producer.join();
            }
        }
    } crop;
    if (useCropSchedule)
    {
        crop.producer = std::thread([&]()
        {
            const auto checkCanceled = [&]()
            {
                runtime.checkCanceled();
                if (crop.stopped)
                {
                    throw std::runtime_error("feature consumer stopped");
                }
            };
            try
            {
                runCropSchedule([&](size_t, cv::Mat pixels)
                {
                    std::unique_lock lock(crop.mutex);
                    crop.changed.wait(lock, [&]()
                    {
                        return crop.stopped || crop.pixels.size() < batchLimit;
                    });
                    checkCanceled();
                    crop.pixels.push(std::move(pixels));
                    crop.changed.notify_one();
                }, checkCanceled);
            }
            catch (...)
            {
                normalizationError = std::current_exception();
            }
            std::lock_guard lock(crop.mutex);
            crop.done = true;
            crop.changed.notify_all();
        });
    }
    std::vector<ImageNormalizer::LibraryTimings> timings;
    PendingNormalized pending{normalizers.get(), outPaths, okFlags};
    // 归一化最多保留一批独占写槽；wait/run 完成后才汇总或复用。
    const auto mergeTimings = [&]()
    {
        if (profile)
        {
            for (const auto &item : timings)
            {
                profile->normalization.merge(item);
            }
        }
    };
    if (profile)
    {
        profile->featureSlots = workers.size();
        if (normalizers)
        {
            profile->normalizeSlots = normalizers->size();
        }
    }
    const auto startNext = [&](size_t first)
    {
        pending.first = first;
        const auto count = std::min(batchLimit, files.size() - first);
        pending.images.resize(count);
        pending.records.resize(count);
        if (profile)
        {
            timings.assign(count, {});
        }
        normalizers->start(count, [&, first](size_t i)
        {
            runtime.checkCanceled();
            if (normalizeOne(first + i, &pending.images[i], profile ? &timings[i] : nullptr) && producerHash)
            {
                pending.records[i].fileHash = hashMatForBuild(pending.images[i]);
            }
        });
    };
    if (overlap)
    {
        startNext(0);
    }
    for (size_t first = 0; first < files.size(); first += batchLimit)
    {
        runtime.checkCanceled();
        const size_t count = std::min(batchLimit, files.size() - first);
        std::vector<cv::Mat> images(count);
        std::vector<ImageRecord> records(count);
        std::vector<TextureFeatures> textures(count);
        std::vector<uint8_t> ready(count, 0);
        std::vector<std::string> errors(count);
        // 生产者只写自己的槽，查重和提交仍由单写者按扫描顺序执行。
        const auto hashReady = [&](size_t i)
        {
            if (producerHash && !images[i].empty())
            {
                records[i].fileHash = hashMatForBuild(images[i]);
            }
        };
        if (overlap)
        {
            const auto waiting = std::chrono::steady_clock::now();
            normalizers->wait();
            // 仅统计未被本批其他工作掩盖的等待，避免墙钟重复计入。
            batchNormalization += std::chrono::steady_clock::now() - waiting;
            mergeTimings();
            images.swap(pending.images);
            records.swap(pending.records);
            pending.images.clear();
            pending.records.clear();
            if (first + count < files.size())
            {
                startNext(first + count);
            }
        }
        else if (!inputIsOutput)
        {
            // 只保留当前有界批次的落盘像素，让顺序去重和提交继续使用原路径。
            const auto started = std::chrono::steady_clock::now();
            if (profile)
            {
                timings.assign(count, {});
            }
            const auto prepare = [&](size_t i)
            {
                runtime.checkCanceled();
                normalizeOne(first + i, &images[i], profile ? &timings[i] : nullptr);
                hashReady(i);
            };
            if (useCropSchedule)
            {
                for (size_t i = 0; i < count; ++i)
                {
                    std::unique_lock lock(crop.mutex);
                    crop.changed.wait(lock, [&]()
                    {
                        return crop.done || !crop.pixels.empty();
                    });
                    if (crop.done && normalizationError)
                    {
                        std::rethrow_exception(normalizationError);
                    }
                    if (crop.pixels.empty())
                    {
                        throw std::logic_error("smart crop ended before delivering the entire build batch");
                    }
                    images[i] = std::move(crop.pixels.front());
                    crop.pixels.pop();
                    lock.unlock();
                    crop.changed.notify_one();
                    hashReady(i);
                }
            }
            else if (smartCrop)
            {
                // 同一会话逐张推理，避免为每个归一化线程复制模型和大图缓冲。
                for (size_t i = 0; i < count; ++i)
                {
                    prepare(i);
                }
            }
            else
            {
                normalizers->run(count, prepare);
            }
            batchNormalization += std::chrono::steady_clock::now() - started;
            mergeTimings();
        }
        else
        {
            workers.run(count, [&](size_t i)
            {
                runtime.checkCanceled();
                if (!okFlags[first + i])
                {
                    return;
                }
                try
                {
                    images[i] = ImageNormalizer::readLibrarySource(outPaths[first + i]);
                    if (images[i].empty())
                    {
                        throw std::runtime_error("cannot decode saved image");
                    }
                    if (inputIsOutput && images[i].size() != requestedSize)
                    {
                        throw std::runtime_error("image dimensions changed after in-place validation");
                    }
                    hashReady(i);
                }
                catch (const std::exception &error)
                {
                    errors[i] = error.what();
                    okFlags[first + i] = 0;
                    images[i].release();
                }
            });
        }
        std::set<std::string> pendingHashes;
        for (size_t i = 0; i < count; ++i)
        {
            if (images[i].empty())
            {
                ++skipped;
                continue;
            }
            const auto &outPath = outPaths[first + i];
            auto &record = records[i];
            if (!producerHash)
            {
                record.fileHash = pixelHash(images[i]);
            }
            const auto &hash = record.fileHash;
            if (isDuplicate(hash, pendingHashes))
            {
                ++visuals.duplicates;
                if (!inputIsOutput)
                {
                    std::error_code removeError;
                    fs::remove(u8path(outPath), removeError);
                    if (removeError)
                    {
                        {
                            std::ostringstream detail;
                            detail << "cannot remove duplicate output file: " << outPath;
                            runtime.emit("warning", "duplicate_cleanup_failed", detail.str(), "inputDir", files[first + i]);
                        }
                    }
                }
                images[i].release();
                ++skipped;
                continue;
            }
            record.filePath = outPath;
            record.srcWidth = images[i].cols;
            record.srcHeight = images[i].rows;
            record.aspectRatio = static_cast<double>(record.srcWidth) / record.srcHeight;
            std::error_code sizeError;
            record.fileSize = static_cast<int64_t>(fs::file_size(u8path(outPath), sizeError));
            if (sizeError)
            {
                errors[i] = "cannot stat output file: " + sizeError.message();
                images[i].release();
                record.filePath.clear();
                ++skipped;
                continue;
            }
            record.format = pathToUtf8(u8path(outPath).extension());
            if (!record.format.empty())
            {
                record.format.erase(0, 1);
            }
            ready[i] = 1;
        }
        // 自定义尺寸保留 CPU 的去重和提交顺序；只把已准备好的像素统计交给 GPU。
        std::vector<cv::Mat> compatibleImages;
        std::vector<ImageRecord *> statistics;
        std::vector<int> featureRows(count, -1);
        std::vector<cuda::CompatibleFeature> features;
        bool useCompatible = compatibleReady;
        for (size_t i = 0; i < count && useCompatible; ++i)
        {
            if (ready[i])
            {
                // 同目录建库允许混合原始尺寸，沿用原 CPU 行为，不能冒用归一化元数据。
                useCompatible = images[i].cols == request.normalizeWidth &&
                                images[i].rows == request.normalizeHeight;
                featureRows[i] = static_cast<int>(compatibleImages.size());
                compatibleImages.push_back(images[i]);
                statistics.push_back(&records[i]);
            }
        }
        if (useCompatible && !compatibleImages.empty())
        {
            try
            {
                if (portableReady)
                {
                    portableFeatures.extract(compatibleImages, features, workers, statistics);
                }
                else
                {
                    compatible.extract(compatibleImages, features, workers, statistics, &compatibleTimings);
                }
                usedCompatibleFeatures = true;
            }
            catch (const std::exception &error)
            {
                if (!autoFeatures)
                {
                    return runtimeFailure(runtime, 4, error.what(), portableReady ? "gpu_execution_failed" : "cuda_execution_failed", "");
                }
                // GPU work has drained and no transaction has begun. Recompute the whole batch,
                // including any partially filled statistics, and stay on CPU for later batches.
                useCompatible = compatibleReady = false;
                runtime.emit("warning", portableReady ? "vulkan_features_fallback" : "cuda_features_fallback",
                             std::string(error.what()) + "; recomputing features on CPU", "backend");
                runtime.backends("cpu", "none", error.what());
                runtime.computeIdentity("cpu", scoreModeName(ScoreMode::Compatible), "cpu-v6");
            }
        }
        workers.run(count,
                    [&](size_t i)
                    {
                        if (!ready[i])
                        {
                            return;
                        }
                        try
                        {
                            if (useCompatible)
                            {
                                const auto &feature = features.at(static_cast<size_t>(featureRows[i]));
                                auto &record = records[i];
                                record.avgL = feature.lab[0];
                                record.avgA = feature.lab[1];
                                record.avgB = feature.lab[2];
                                record.gridLab.assign(feature.grid.begin(), feature.grid.end());
                                std::copy_n(feature.tiny.begin(), textures[i].tiny.size(), textures[i].tiny.begin());
                                std::copy_n(feature.lbp.begin(), textures[i].lbp.size(), textures[i].lbp.begin());
                                record.featureVersion = FeatureExtractor::featureVersion();
                            }
                            else
                            {
                                FeatureExtractor featureExtractor;
                                featureExtractor.compute(images[i], records[i], &textures[i]);
                            }
                        }
                        catch (const std::exception &error)
                        {
                            errors[i] = error.what();
                            ready[i] = 0;
                        }
                        images[i].release();
                    });
        const int batchCount = static_cast<int>(std::count(ready.begin(), ready.end(), uint8_t{1}));
        for (size_t i = 0; i < count; ++i)
        {
            if (!errors[i].empty())
            {
                runtime.emit("warning", "source_skipped", errors[i], "inputDir", files[first + i]);
            }
            if (!records[i].filePath.empty() && !ready[i])
            {
                ++skipped;
            }
        }
        runtime.advance("features", first + count, files.size(), "images", first + count == files.size());
        if (batchCount > 0)
        {
            // SQL 只在调用线程执行；失败回滚整批，提交后才增加已入库数量。
            BenchmarkTimer timer(profile ? &profile->transaction : nullptr);
            if (!db.beginImmediateTransaction())
            {
                return runtimeFailure(runtime, 2, "cannot begin CPU build transaction", "library_write_failed",
                                      "dbPath", dbPath);
            }
            std::vector<ImageRecord *> batch;
            for (size_t i = 0; i < count; ++i)
            {
                if (ready[i])
                {
                    batch.push_back(&records[i]);
                }
            }
            bool written = publishBatch(batch);
            for (size_t i = 0; written && i < count; ++i)
            {
                if (ready[i] && !writeImage(records[i], textures[i]))
                {
                    written = false;
                    break;
                }
            }
            if (!written || !commitBatch())
            {
                db.rollbackTransaction();
                return runtimeFailure(runtime, 2, "cannot commit CPU build batch; transaction rolled back",
                                      "library_write_failed", "dbPath", dbPath);
            }
            inserted += batchCount;
            runtime.advance("database_write", inserted, -1, "records");
        }
        std::cout << "\r  features " << first + count << "/" << files.size() << " (ok:" << inserted
                  << " skip:" << skipped << ")   " << std::flush;
    }
    if (crop.producer.joinable())
    {
        crop.producer.join();
        if (normalizationError)
        {
            std::rethrow_exception(normalizationError);
        }
    }
    std::cout << std::endl;
    if (portableReady)
    {
        const auto timings = portableFeatures.timings();
        runtime.metric("gpuAllocationMs", timings.allocationMs);
        runtime.metric("gpuUploadMs", timings.uploadMs);
        runtime.metric("gpuComputeWaitMs", timings.computeMs);
        runtime.metric("gpuDownloadMs", timings.downloadMs);
        runtime.metric("gpuResidentBytes", double(timings.residentBytes));
        runtime.metric("gpuPeakBufferBytes", double(timings.peakResidentBytes));
        runtime.metric("gpuSharedMemoryBytes", portableDevice.integrated ? double(timings.residentBytes) : 0);
        runtime.metric("gpuUploadBytes", double(timings.uploadBytes));
        runtime.metric("gpuDownloadBytes", double(timings.downloadBytes));
    }
    if (compatibleReady && !portableReady)
    {
        std::cout << "  Generic CUDA: " << compatibleTimings.images << " images, "
                  << compatibleTimings.batches << " batches; host/device buffers "
                  << compatible.hostBytes() << "/" << compatible.deviceBytes() << " bytes; preprocess "
                  << compatibleTimings.prepareMs << " ms, CPU completion " << compatibleTimings.cpuMs
                  << " ms, device upload/compute/download " << compatibleTimings.gpu.eventUploadMs << "/"
                  << compatibleTimings.gpu.eventComputeMs << "/" << compatibleTimings.gpu.eventDownloadMs
                  << " ms" << std::endl;
    }
    return std::nullopt;
}
} // namespace mosaicraft::build_detail
