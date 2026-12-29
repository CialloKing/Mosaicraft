#include "BuildPipeline.h"
#include "core/features/FeatureUtils.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/app/RequestValidation.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"
#include "compute/cuda/TemplateFeatureSizes.h"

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

#ifdef MOSAICRAFT_CUDA
#include "compute/cuda/features/FeatureExtractorCuda.h"
#endif

namespace mosaicraft::build_detail
{
namespace fs = std::filesystem;

std::optional<ServiceResult> BuildPipeline::runTemplateQueue(bool gpuOk, bool autoFeatures,
                                                              FeatureExtractor &extractor)
{
    const auto waitForQueueSpace = [&](std::unique_lock<std::mutex> &lock, BenchmarkSample *timing)
    {
        const auto ready = [&]()
        {
            return normQueue.size() < queueLimit || normPhaseDone.load();
        };
        // 不计已就绪的检查或取锁；这里只观察队列背压。
        BenchmarkTimer timer(timing && !ready() ? timing : nullptr);
        queueFullCV.wait(lock, ready);
    };

    std::thread gpuThread;
    std::exception_ptr gpuError;
    if (gpuOk)
    {
        if (profile)
        {
            profile->featureSlots = 1; // 主机端单消费者，不是 CUDA 执行单元数量。
        }
        std::cout << "Normalizing + Features: template CUDA (batch " << gpuBatch << ", pipelined)" << std::endl;
        gpuThread = std::thread(
            [&]()
            {
                try
                {
                    cuda::FeatureWorkspace featureWorkspace;
                    bool firstBatch = true;
                    std::set<std::string> pendingHashes;
                    std::vector<cv::Mat> imgs;
                    imgs.reserve(gpuBatch);
                    std::vector<size_t> sourceIndices;
                    sourceIndices.reserve(gpuBatch);
                    std::vector<ImageRecord> recs;
                    recs.reserve(gpuBatch);
                    auto flush = [&]()
                    {
                        runtime.checkCanceled();
                        if (imgs.empty())
                        {
                            return;
                        }
                        if (firstBatch)
                        {
                            tGpuStart = std::chrono::steady_clock::now();
                            firstBatch = false;
                        }
                        std::vector<TextureFeatures> textures(imgs.size());
#ifdef MOSAICRAFT_CUDA
                        int done = cuda::extractBatch(imgs, recs, textures, &featureWorkspace);
#else
                        int done = 0;
#endif
                        if (done != static_cast<int>(imgs.size()))
                        {
                            if (!autoFeatures)
                            {
                                throw std::runtime_error("required CUDA feature extraction did not complete");
                            }
                            runtime.emit("warning", "cuda_features_fallback",
                                         "CUDA extraction incomplete; completing features on CPU");
                            runtime.backends("cpu", "none", "CUDA extraction incomplete");
                            runtime.computeIdentity("cpu", scoreModeName(ScoreMode::Compatible), "cpu-v6");
                        }
                        for (size_t bi = static_cast<size_t>(std::max(0, done)); bi < imgs.size(); ++bi)
                        {
                            try
                            {
                                extractor.compute(imgs[bi], recs[bi], &textures[bi]);
                            }
                            catch (const std::exception &error)
                            {
                                // Both the journal and the SQL writer ignore records with no destination.
                                recs[bi].filePath.clear();
                                runtime.emit("warning", "source_skipped", error.what(), "inputDir", files[sourceIndices[bi]]);
                            }
                        }
                        // 特征进度按输入计，重复或无效素材也会在本阶段处理完。
                        runtime.advance("features", gpuDone.load() + imgs.size() + skipped, files.size(), "images");
                        std::vector<ImageRecord *> batch;
                        for (auto &record : recs)
                        {
                            if (!record.filePath.empty())
                            {
                                batch.push_back(&record);
                            }
                        }
                        if (!batch.empty())
                        {
                            BenchmarkTimer timer(profile ? &profile->transaction : nullptr);
                            if (!db.beginImmediateTransaction())
                            {
                                runtime.fail("library_write_failed", "cannot begin build transaction", "dbPath", dbPath);
                                throw std::runtime_error("cannot begin build transaction");
                            }
                            if (!publishBatch(batch))
                            {
                                db.rollbackTransaction();
                                throw std::runtime_error("cannot publish build batch");
                            }
                            for (size_t bi = 0; bi < recs.size(); ++bi)
                            {
                                if (recs[bi].filePath.empty())
                                {
                                    continue;
                                }
                                if (writeImage(recs[bi], textures[bi]))
                                {
                                    inserted++;
                                }
                                else
                                {
                                    db.rollbackTransaction();
                                    runtime.fail("library_write_failed", "cannot insert image into library", "dbPath", dbPath);
                                    throw std::runtime_error("cannot insert image into library");
                                }
                            }
                            if (!commitBatch())
                            {
                                db.rollbackTransaction();
                                runtime.fail("library_write_failed", "cannot commit build transaction", "dbPath", dbPath);
                                throw std::runtime_error("cannot commit build transaction");
                            }
                        }
                        gpuDone += static_cast<int>(imgs.size());
                        int gd = gpuDone.load();
                        runtime.advance("database_write", inserted, -1, "records");
                        if (gd % 2000 == 0 || gd == static_cast<int>(files.size()))
                        {
                            std::cout << "\r  gpu feature " << gd << "/" << files.size() << std::flush;
                        }
                        imgs.clear();
                        recs.clear();
                        sourceIndices.clear();
                        pendingHashes.clear();
                    };
                    while (true)
                    {
                        runtime.checkCanceled();
                        NormItem item;
                        {
                            std::unique_lock<std::mutex> lk(queueMtx);
                            {
                                const auto ready = [&]()
                                {
                                    return !normQueue.empty() || normPhaseDone.load();
                                };
                                BenchmarkTimer timer(profile && !ready() ? &profile->consumerWait : nullptr);
                                queueCV.wait(lk, ready);
                            }
                            if (normQueue.empty() && normPhaseDone.load())
                            {
                                std::unique_lock<std::mutex> budget(singleWorkerBudget, std::defer_lock);
                                if (request.threads == 1)
                                {
                                    budget.lock();
                                }
                                flush();
                                break;
                            }
                            if (normQueue.empty())
                            {
                                continue;
                            }
                            item = std::move(normQueue.front());
                            normQueue.pop();
                            lk.unlock();
                            queueFullCV.notify_one();
                        }
                        if (item.img.empty())
                        {
                            continue;
                        }
                        std::unique_lock<std::mutex> budget(singleWorkerBudget, std::defer_lock);
                        if (request.threads == 1)
                        {
                            budget.lock();
                        }
                        const auto &outPath = outPaths[item.index];
                        std::string hash = pixelHash(item.img);
                        if (isDuplicate(hash, pendingHashes))
                        {
                            ++visuals.duplicates;
                            if (!inputIsOutput)
                            {
                                std::error_code removeEc;
                                fs::remove(u8path(outPath), removeEc);
                            }
                            skipped++;
                            continue;
                        }
                        ImageRecord rec;
                        rec.filePath = outPath;
                        rec.fileHash = hash;
                        rec.srcWidth = item.img.cols;
                        rec.srcHeight = item.img.rows;
                        rec.aspectRatio = (rec.srcHeight > 0) ? (double)rec.srcWidth / rec.srcHeight : 0.0;
                        std::error_code sizeEc;
                        rec.fileSize = static_cast<int64_t>(fs::file_size(u8path(outPath), sizeEc));
                        if (sizeEc)
                        {
                            runtime.emit("warning", "source_skipped", "cannot stat output file: " + sizeEc.message(),
                                         "inputDir", files[item.index]);
                            skipped++;
                            continue;
                        }
                        std::string ext = pathToUtf8(u8path(outPath).extension());
                        if (!ext.empty() && ext[0] == '.')
                        {
                            ext = ext.substr(1);
                        }
                        rec.format = ext;
                        imgs.push_back(item.img);
                        recs.push_back(std::move(rec));
                        sourceIndices.push_back(item.index);
                        // 特征文件不跟随数字编号，追加重排也不会覆盖其他图片的特征。
                        if (imgs.size() >= gpuBatch)
                        {
                            flush();
                        }
                    }
                }
                catch (...)
                {
                    // 后台异常必须回传；唤醒生产者后退出，避免队列满时永远等待。
                    gpuError = std::current_exception();
                    {
                        std::lock_guard<std::mutex> lock(queueMtx);
                        normPhaseDone.store(true);
                    }
                    queueFullCV.notify_all();
                }
            });
    }

    if (!inputIsOutput && gpuOk)
    {
        std::atomic<size_t> nextFileIdx{0};
        std::vector<ImageNormalizer::LibraryTimings> timings(profile ? normThreads : 0);
        std::vector<BenchmarkSample> waits(profile ? normThreads : 0);
        const auto produce = [&](size_t slot)
        {
            while (!runtime.cancellationRequested() && !normPhaseDone.load())
            {
                const size_t index = nextFileIdx.fetch_add(1);
                if (index >= files.size())
                {
                    break;
                }
                cv::Mat result;
                if (!normalizeOne(index, &result, profile ? &timings[slot] : nullptr))
                {
                    continue;
                }
                try
                {
                    std::unique_lock<std::mutex> lock(queueMtx);
                    waitForQueueSpace(lock, profile ? &waits[slot] : nullptr);
                    if (normPhaseDone.load())
                    {
                        break;
                    }
                    normQueue.push({std::move(result), index});
                    lock.unlock();
                    queueCV.notify_one();
                }
                catch (const std::exception &error)
                {
                    runtime.emit("warning", "source_skipped", error.what(), "inputDir", files[index]);
                }
            }
        };
        try
        {
            if (useCropSchedule)
            {
                runCropSchedule([&](size_t index, cv::Mat pixels)
                {
                    if (pixels.empty())
                    {
                        return;
                    }
                    std::unique_lock lock(queueMtx);
                    waitForQueueSpace(lock, nullptr);
                    if (!normPhaseDone.load())
                    {
                        normQueue.push({std::move(pixels), index});
                        queueCV.notify_one();
                    }
                }, [&]()
                {
                    runtime.checkCanceled();
                    if (normPhaseDone.load())
                    {
                        throw std::runtime_error("feature consumer stopped");
                    }
                });
            }
            else if (smartCrop)
            {
                // 主线程持有推理会话，特征消费者仍可并行读取已落盘的像素。
                produce(0);
            }
            else
            {
                WorkerPool workers(static_cast<unsigned>(normThreads));
                workers.run(workers.size(), produce);
            }
        }
        catch (...)
        {
            // 先通知并收束特征消费者，再传播模型或设备错误。
            if (!normPhaseDone.load())
            {
                normalizationError = std::current_exception();
            }
        }
        if (profile)
        {
            profile->normalizeSlots = timings.size();
            for (size_t i = 0; i < timings.size(); ++i)
            {
                profile->normalization.merge(timings[i]);
                profile->producerWait.merge(waits[i]);
            }
        }
        tNormEnd = std::chrono::steady_clock::now();
        std::cout << std::endl;
    }
    else if (inputIsOutput)
    {
        outPaths = files;
        normDone = static_cast<int>(files.size());
        for (size_t i = 0; i < files.size(); ++i)
        {
            if (runtime.cancellationRequested())
            {
                break;
            }
            if (gpuOk)
            {
                cv::Mat image;
                {
                    std::unique_lock<std::mutex> budget(singleWorkerBudget, std::defer_lock);
                    if (request.threads == 1)
                    {
                        budget.lock();
                    }
                    image = ImageNormalizer::readLibrarySource(files[i]);
                }
                if (image.empty())
                {
                    runtime.emit("warning", "source_skipped", "cannot decode library image", "inputDir", files[i]);
                    continue;
                }
                if (image.size() != requestedSize)
                {
                    runtime.emit("warning", "source_skipped", "image dimensions changed after in-place validation",
                                 "inputDir", files[i]);
                    continue;
                }
                std::unique_lock<std::mutex> lock(queueMtx);
                waitForQueueSpace(lock, profile ? &profile->producerWait : nullptr);
                if (normPhaseDone.load())
                {
                    break;
                }
                normQueue.push({std::move(image), i});
                lock.unlock();
                queueCV.notify_one();
            }
            okFlags[i] = 1;
        }
    }

    {
        std::lock_guard<std::mutex> lock(queueMtx);
        normPhaseDone.store(true);
    }
    queueCV.notify_all();
    if (gpuOk)
    {
        gpuThread.join();
        runtime.checkCanceled();
        if (normalizationError)
        {
            std::rethrow_exception(normalizationError);
        }
        if (gpuError)
        {
            try
            {
                std::rethrow_exception(gpuError);
            }
            catch (const std::exception& error)
            {
                return runtimeFailure(runtime, 4, error.what(), "cuda_execution_failed", "");
            }
        }
        std::cout << "  GPU done: " << gpuDone.load() << std::endl;
        runtime.advance("features", files.size(), files.size(), "images", true);
    }
    return std::nullopt;
}
} // namespace mosaicraft::build_detail
