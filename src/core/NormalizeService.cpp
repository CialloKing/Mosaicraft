#include "NormalizeService.h"
#include "CudaCropPipeline.h"
#include "HostMemory.h"
#include "LibraryPng.h"
#include "MosaicService.h"
#include "OutputPublication.h"
#include "RequestValidation.h"
#include "SmartCropSession.h"
#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
#include "SmartCropModels.h"
#include "Version.h"
#include "cmake/ports/opencv5/cutlass_crop_precision.hpp"
#include "json.hpp"
#include "third_party/picosha2/picosha2.h"
#include <cuda_runtime_api.h>
#endif
#include "UnicodeIO.h"
#include "WorkerPool.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string_view>
#include <set>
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

void detail::runSmartCropPipeline(ImageNormalizer &normalizer, std::size_t count,
                                  const std::function<NormalizePaths(std::size_t)> &paths,
                                  const std::function<void(bool)> &complete, ImageNormalizer::StandaloneTimings &timings,
                                  std::size_t queueBytes)
{
    if (!count)
    {
        return;
    }
    struct Item
    {
        NormalizePaths paths;
        ImageNormalizer::PreparedImage image;
        bool ok = false;
    };
    Item decoded, cropped;
    queueBytes = queueBytes ? queueBytes : hostBufferBudget(8);
    WorkerPool reader(1), writer(1);
    const auto readAhead = [&](std::size_t index)
    {
        reader.start(1, [&, index](std::size_t)
        {
            decoded.paths = paths(index);
            decoded.ok = normalizer.prepareStandaloneImage(decoded.paths.first, decoded.paths.second, decoded.image, timings);
        });
    };
    const auto waitForWriter = [&]()
    {
        BenchmarkTimer timer(&timings.waitOutputMs);
        writer.wait();
    };
    const auto save = [&](Item item)
    {
        complete(item.ok && normalizer.saveStandaloneImage(item.paths.first, item.paths.second, item.image, timings));
    };
    // Reserve half for each slot so external work never lets one queue starve the other.
    const auto slotLimit = queueBytes / 2;
    const bool largeOutput = normalizer.standaloneOutputPixelBytes() > slotLimit;
    readAhead(0);
    try
    {
        for (std::size_t index = 0; index < count; ++index)
        {
            {
                BenchmarkTimer timer(&timings.waitInputMs);
                BenchmarkTimer decodeWait(&timings.decodeWaitMs);
                reader.wait();
            }
            auto item = std::exchange(decoded, Item{});
            const bool exclusive = item.ok && (largeOutput || item.image.bufferBytes() > slotLimit);
            const bool more = index + 1 < count;
            if (exclusive)
            {
                // Decoding discovers the real allocation size. Keep it and drain instead of decoding twice.
                waitForWriter();
            }
            else if (more)
            {
                readAhead(index + 1);
            }
            if (item.ok)
            {
                item.ok = normalizer.cropStandaloneImage(item.paths.first, item.paths.second, item.image, timings);
            }
            if (exclusive)
            {
                save(std::move(item));
                if (more)
                {
                    readAhead(index + 1);
                }
            }
            else
            {
                waitForWriter();
                cropped = std::move(item);
                writer.start(1, [&](std::size_t)
                {
                    save(std::exchange(cropped, Item{}));
                });
            }
        }
    }
    catch (...)
    {
        // Do not lose the preceding output if the ordered inference fails. Never publish a prefetched successor.
        waitForWriter();
        throw;
    }
    waitForWriter();
}

void detail::runDualSmartCropPipeline(ImageNormalizer &cuda, ImageNormalizer &vulkan, std::size_t count,
                                      const std::function<NormalizePaths(std::size_t)> &paths,
                                      const std::function<void(bool)> &complete, ImageNormalizer::StandaloneTimings &timings,
                                      std::size_t queueBytes, std::size_t vulkanMaxPixels,
                                      const DualCropLibraryOutput *library)
{
    if (!count)
    {
        return;
    }
    using Clock = std::chrono::steady_clock;
    enum class State
    {
        Waiting, Running, Done
    };
    struct Item
    {
        std::size_t index = 0, bytes = 0;
        NormalizePaths paths;
        ImageNormalizer::PreparedImage image;
        std::exception_ptr failure;
        State state = State::Waiting;
        bool ok = false, exclusive = false, vulkanEligible = false;
    };
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Item> queue;
    std::array<ImageNormalizer::StandaloneTimings, 2> laneTimes;
    std::array<bool, 2> active{};
    Clock::time_point overlapStart;
    std::size_t firstFailure = count, reserved = 0;
    std::exception_ptr failure;
    bool stopped = false;

    // One prefetched input gets its own reservation. The ordered queue also
    // holds running tasks and the writer's current item, not just finished results.
    queueBytes = queueBytes ? queueBytes : hostBufferBudget(8);
    const auto readLimit = queueBytes / 4;
    const auto pendingLimit = queueBytes - readLimit;
    const auto outputBytes = cuda.standaloneOutputPixelBytes();
    const auto maxPending = std::min(count, std::max(active.size(), pendingLimit / (sizeof(Item) + outputBytes)));
    const auto read = [&]()
    {
        for (std::size_t index = 0; index < count; ++index)
        {
            std::unique_lock<std::mutex> lock(mutex);
            const auto cancelled = [&]()
            {
                return stopped || index >= firstFailure;
            };
            changed.wait(lock, [&]()
            {
                return cancelled() || queue.empty() || !queue.front().exclusive;
            });
            if (cancelled())
            {
                return;
            }
            lock.unlock();

            Item item;
            item.index = index;
            item.paths = paths(index);
            {
                const CpuActivity cpu;
                item.ok = library
                    ? cuda.prepareLibraryImage(item.paths.first, item.paths.second, item.image, timings)
                    : cuda.prepareStandaloneImage(item.paths.first, item.paths.second, item.image, timings);
            }
            if (item.ok)
            {
                item.bytes = item.image.bufferBytes();
                if (!item.image.copyOriginal)
                {
                    item.bytes = std::max(item.bytes, outputBytes);
                    const auto w = (static_cast<std::uint64_t>(item.image.pixels.cols) + 31) / 32 * 32;
                    const auto h = (static_cast<std::uint64_t>(item.image.pixels.rows) + 31) / 32 * 32;
                    item.vulkanEligible = count - index >= 4 && w * h <= vulkanMaxPixels;
                }
                item.exclusive = item.bytes > readLimit;
            }
            if (!item.ok || item.image.copyOriginal)
            {
                item.state = State::Done;
            }

            lock.lock();
            {
                BenchmarkTimer timer(&timings.waitOutputMs);
                changed.wait(lock, [&]()
                {
                    return cancelled() || queue.empty() ||
                           (!item.exclusive && queue.size() < maxPending && item.bytes <= pendingLimit - reserved &&
                            queue.back().state != State::Waiting);
                });
            }
            if (cancelled())
            {
                return;
            }
            // Oversized inputs drain both lanes before running alone. Do not decode them again.
            reserved += item.bytes;
            if (!item.exclusive)
            {
                timings.dualQueuePeakBytes = std::max(timings.dualQueuePeakBytes, reserved);
            }
            queue.push_back(std::move(item));
            timings.dualPendingPeak = std::max(timings.dualPendingPeak, queue.size());
            changed.notify_all();
        }
    };
    const auto infer = [&](std::size_t lane)
    {
        auto &normalizer = lane == 0 ? cuda : vulkan;
        const auto other = 1 - lane;
        std::unique_lock<std::mutex> lock(mutex);
        for (;;)
        {
            changed.wait(lock, [&]()
            {
                return stopped || firstFailure < count ||
                       (!queue.empty() && queue.back().state == State::Waiting &&
                        (lane == 0 || (active[0] && queue.back().vulkanEligible && !queue.back().exclusive)));
            });
            if (stopped || firstFailure < count)
            {
                return; // Items already claimed before the failure still finish.
            }
            auto &item = queue.back();
            item.state = State::Running;
            active[lane] = true;
            if (active[other])
            {
                overlapStart = Clock::now();
            }
            changed.notify_all();
            lock.unlock();

            try
            {
                const CpuActivity cpu;
                item.ok = normalizer.cropStandaloneImage(item.paths.first, item.paths.second, item.image, laneTimes[lane]);
            }
            catch (...)
            {
                item.failure = std::current_exception();
                item.ok = false;
            }
            if (!item.ok)
            {
                item.image = {};
            }

            lock.lock();
            if (active[other])
            {
                timings.dualOverlapMs += std::chrono::duration<double, std::milli>(Clock::now() - overlapStart).count();
            }
            active[lane] = false;
            reserved -= item.bytes;
            item.bytes = item.image.bufferBytes();
            reserved += item.bytes;
            if (item.failure)
            {
                firstFailure = std::min(firstFailure, item.index);
            }
            item.state = State::Done;
            // The lane can claim more work immediately, even with an unfinished queue head.
            changed.notify_all();
        }
    };
    const auto write = [&]()
    {
        std::unique_lock<std::mutex> lock(mutex);
        for (std::size_t index = 0; index < count; ++index)
        {
            {
                BenchmarkTimer timer(&timings.waitInputMs);
                changed.wait(lock, [&]()
                {
                    return stopped || (!queue.empty() && queue.front().state == State::Done);
                });
            }
            if (stopped)
            {
                return;
            }
            auto &item = queue.front();
            if (item.failure)
            {
                std::rethrow_exception(item.failure);
            }
            lock.unlock();
            if (library)
            {
                cv::Mat pixels;
                if (item.ok)
                {
                    const CpuActivity cpu;
                    cuda.saveLibraryImage(item.paths.first, item.paths.second, item.image, library->encoding, pixels, timings);
                }
                // Feature extraction must see the pixels decoded from the actual encoded library copy.
                library->accept(index, std::move(pixels));
            }
            else
            {
                const bool saved = [&]()
                {
                    const CpuActivity cpu;
                    return item.ok && cuda.saveStandaloneImage(item.paths.first, item.paths.second, item.image, timings);
                }();
                complete(saved);
            }
            lock.lock();
            reserved -= item.bytes;
            queue.pop_front();
            changed.notify_all();
        }
        stopped = true;
        changed.notify_all();
    };

    const auto roles = active.size() + 2;
    WorkerPool workers(static_cast<unsigned>(roles), WorkerPool::Work::PipelineRoles);
    workers.run(roles, [&](std::size_t role)
    {
        try
        {
            if (role == 0)
            {
                read();
            }
            else if (role + 1 == roles)
            {
                write();
            }
            else
            {
                infer(role - 1);
            }
        }
        catch (...)
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!failure)
            {
                failure = std::current_exception();
            }
            stopped = true;
            changed.notify_all();
        }
    });
    timings.cropMs += laneTimes[0].cropMs + laneTimes[1].cropMs;
    if (failure)
    {
        std::rethrow_exception(failure);
    }
}

namespace
{
#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
detail::CudaCropMemory cudaCropMemory(int device)
{
    int current = -1;
    std::size_t free = 0, total = 0;
    if (cudaGetDevice(&current) != cudaSuccess || (current != device && cudaSetDevice(device) != cudaSuccess) ||
        cudaMemGetInfo(&free, &total) != cudaSuccess)
    {
        return {};
    }
    return {free, total - std::min(total, free)};
}

std::optional<detail::CudaCropCache> cudaCropCache(const cudaDeviceProp &properties, int threads,
                                                  const BuildRequest &request, uint64_t featureReserve, bool online,
                                                  std::size_t queueBytes, int encodeWorkers, bool overlapModels,
                                                  int readWorkers)
{
    int driver = 0, runtime = 0;
    const auto size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (!size || cudaDriverGetVersion(&driver) != cudaSuccess || cudaRuntimeGetVersion(&runtime) != cudaSuccess)
    {
        return std::nullopt;
    }
    std::wstring local(size, L'\0');
    const auto written = GetEnvironmentVariableW(L"LOCALAPPDATA", local.data(), size);
    if (!written || written >= size)
    {
        return std::nullopt;
    }
    local.resize(written);
    // 用推理实际选择的输入路径分组，默认 fused 与显式 fused 共用调优档案。
    const auto mode = request.cropMode == CropMode::SmartAnime ? detail::animeCudaInputMode() : "legacy";
    static const auto backend = picosha2::hash256_hex_string(cv::getBuildInformation());
    static const auto models = picosha2::hash256_hex_string(std::string(kSmartCropModelManifest));
    const auto uuid = picosha2::bytes_to_hex_string(std::begin(properties.uuid.bytes), std::end(properties.uuid.bytes));
    // 显存余量会改变实际能跑到的并发档位，旧档案需要重新测量。
    auto key = nlohmann::json::array({uuid, properties.major, properties.minor, driver, runtime, backend, models});
    if (online)
    {
        // 只有影响 CUDA 性能证据的改动才需要更新此版本。
        key.push_back("online-per-image-1");
    }
    else
    {
        key.push_back(kVersion);
        key.push_back(kApiVersion);
        key.push_back("prefetch-across-windows");
    }
    for (const auto &field : nlohmann::json::array({threads, request.normalizeWidth, request.normalizeHeight,
                                                   mode, "per-image-memory", detail::kCudaCropSafetyBytes}))
    {
        key.push_back(field);
    }
    if (request.cropDevice == CropDevice::Cuda)
    {
        // 强制 CUDA 的主会话直接在调度线程运行，有独立的吞吐档位。
        key.push_back("strict-cuda");
    }
    key.push_back(queueBytes ? "automatic-host-queue" : "no-host-queue");
    if (mode == "fused")
    {
        key.push_back("large-fused-input");
    }
    if (const auto precision = crop::requestedPrecision(); precision != crop::ConvPrecision::Fp32)
    {
        key.push_back(crop::precisionName(precision));
    }
    if (request.cropMode == CropMode::SmartReal)
    {
        // YuNet 与 DeepGHS 的工作负载不同，已有的动漫档位只供动漫任务使用。
        key.push_back(cropModeName(request.cropMode));
    }
    if (!request.normalizeOnly)
    {
        // 建库的编码和特征提取会争抢 CPU 与显存，归一化档位不能直接套用。
        key.push_back(nlohmann::json::array({"build", static_cast<int>(request.backend), request.device,
                                            request.encoding.jpgQuality, request.encoding.pngLevel,
                                            request.encoding.webpQuality.value_or(-1), featureReserve, encodeWorkers}));
        if (overlapModels)
        {
            key.push_back("concurrent-crop-models");
        }
        if (readWorkers > 1)
        {
            key.push_back(nlohmann::json::array({"parallel-png-read", readWorkers}));
        }
    }
    return detail::CudaCropCache(std::filesystem::path(local) / L"Mosaicraft" / L"cuda-crop-tuning.sqlite3", key.dump());
}
#endif
}

#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
void detail::CudaCropSchedule::configure(const BuildRequest &request, SmartCropSession &session, std::size_t count,
                                        int threads, uint64_t featureReserve, bool hasPreencodeOutput, bool allPngInputs)
{
    const auto *value = std::getenv("MOSAICRAFT_SMART_CROP_CUDA_LANES");
    const int requested = request.cudaSessions.value_or(request.cudaRetune ? 0 :
                          parseCudaCropSessions(value ? value : "").value_or(0));
    m_requested = requested;
    const auto *single = std::getenv("MOSAICRAFT_BENCH_CROP_PIPELINE_SINGLE");
    const std::string_view singleOverride = requested == 1 && single ? single : "";
    // 单会话建库仍可把解码、推理和写出重叠，应用线程不足时继续使用原路径。
    m_singlePipeline = threads >= 3 && (singleOverride == "1" ||
        (singleOverride != "0" && !request.normalizeOnly && count >= 8));
    const auto *mode = std::getenv("MOSAICRAFT_BENCH_CROP_TUNER");
    const bool online = !requested && mode && std::string_view(mode) == "online" &&
                        crop::requestedPrecision() == crop::ConvPrecision::Fp32;
    const auto device = session.cudaDevice();
    cudaDeviceProp properties{};
    const bool canQueryDevice = device >= 0 && cudaGetDeviceProperties(&properties, device) == cudaSuccess;
    m_featureReserve = featureReserve;
    if (requested != 1 && count >= (requested ? 32u : 128u) && canQueryDevice)
    {
        const auto precision = crop::devicePrecision(crop::requestedPrecision(), properties.major, properties.minor,
                                                     properties.name);
        if (precision != crop::ConvPrecision::Fp32)
        {
            // The locked ONNX byte counts bound the converted convolution weight payload per session.
            static const auto manifest = nlohmann::json::parse(kSmartCropModelManifest);
            for (const auto &model : manifest.at("models"))
            {
                const auto &id = model.at("id");
                if (id == "saliency" || id == (request.cropMode == CropMode::SmartReal ? "real" : "anime"))
                {
                    m_precisionWeightReserve += model.at("size").get<std::uint64_t>();
                }
            }
        }
        auto memory = cudaCropMemory(device);
        memory.free -= std::min(memory.free, m_featureReserve);
        m_sessions = online ? cudaCropHardwareSessionLimit(count, 0, threads, properties.multiProcessorCount,
                                                         properties.concurrentKernels != 0) :
            cudaCropSessionLimit(count, requested, threads, properties.multiProcessorCount,
                                 properties.concurrentKernels != 0, memory, m_precisionWeightReserve);
    }
    if (usesPipeline())
    {
        m_queueBytes = hostBufferBudget(8);
        const auto outputBytes = uint64_t(request.normalizeHeight) * request.normalizeWidth * 3;
        if (hasPreencodeOutput && outputBytes)
        {
            // 推理、读取和有序写出各自需要执行位。编码任务数还受在途像素预算限制。
            const auto available = std::max(0, threads - m_sessions - 2);
            m_encodeWorkers = int(std::min<uint64_t>({count, unsigned(available), m_queueBytes / outputBytes}));
        }
        // 编码积压时优先给编解码器留 CPU 资源。Ada 的推理密集型建库受益于双模型并行。
        m_overlapModels = !request.normalizeOnly && request.cropMode == CropMode::SmartAnime &&
            canQueryDevice && properties.major == 8 && properties.minor == 9 && properties.concurrentKernels &&
            crop::requestedPrecision() == crop::ConvPrecision::Fp32 && m_encodeWorkers == 0 &&
            threads >= 2 * m_sessions + 2;
        if (!request.normalizeOnly && request.cropMode == CropMode::SmartAnime && allPngInputs && count >= 32)
        {
            // 读队列只占主机缓冲的四分之一，实际超出单槽的 PNG 仍独占解码。
            const int available = threads - m_sessions - modelWorkers() - m_encodeWorkers - 1;
            const auto capacity = m_queueBytes / 4 / (pngCoverBudget + outputBytes);
            m_readWorkers = int(cpuWorkers(std::min<uint64_t>(count, capacity), std::max(1, available)));
        }
    }
    if (!requested && m_sessions > 1)
    {
        try
        {
            m_cache = cudaCropCache(properties, threads, request, featureReserve, online, m_queueBytes,
                                    m_encodeWorkers, m_overlapModels, m_readWorkers);
        }
        catch (...)
        {
            // 本地档位不可用时，在线调优仍可正常运行。
        }
        // 动漫只在已经验收的中批次上启用。独立归一化沿用自己的选档策略。
        const bool adaAnimeBatch = request.cropMode == CropMode::SmartAnime && count < 1024 &&
                                   properties.major == 8 && properties.minor == 9;
        const bool progressiveDefault = !request.normalizeOnly && (request.cropMode == CropMode::SmartReal || adaAnimeBatch);
        CudaCropTuner::ProfileLookup profiles;
        if (online || (mode ? std::string_view(mode) == "progressive" : progressiveDefault))
        {
            profiles = [this, retune = request.cudaRetune](const CudaCropWorkload &workload)
            {
                return m_cache && !retune ? m_cache->trusted(workload, m_sessions) : std::nullopt;
            };
        }
        m_tuner.emplace(count, m_sessions, [this, retune = request.cudaRetune](const CudaCropWorkload &workload)
        {
            return m_cache && !retune ? m_cache->hint(workload, m_sessions) : 0;
        }, std::move(profiles), online);
    }
}

void detail::CudaCropSchedule::run(const BuildRequest &request, SmartCropSession &session, std::size_t count,
                                   const std::function<NormalizePaths(std::size_t)> &paths,
                                   const std::function<void(bool)> &complete, ImageNormalizer::StandaloneTimings &timings,
                                   const std::function<void()> &checkCanceled, const CudaCropLibraryOutput *library)
{
    auto normalizers = session.cudaNormalizers(m_sessions, request.normalizeWidth, request.normalizeHeight, m_overlapModels);
    std::function<void()> serializePrimaryModels;
    if (m_overlapModels)
    {
        serializePrimaryModels = [&]()
        {
            session.serializePrimaryModels();
        };
    }
    const CudaCropPipelinePolicy limits{
        [device = session.cudaDevice(), reserve = m_featureReserve]()
        {
            auto memory = cudaCropMemory(device);
            // 特征提取可在下一批扩大 CUDA 缓冲，即使当前采样仍有空间也需要预留。
            memory.free -= std::min(memory.free, reserve);
            return memory;
        },
        [&]()
        {
            return session.primaryUsesCuda();
        },
        [&](std::size_t lane)
        {
            session.releaseCuda(lane);
        },
        [&](bool defer, bool retry)
        {
            session.primaryAttempt(defer, retry);
        },
        [&]()
        {
            session.retryPrimaryCuda();
        },
        [&](const SmartCropError &error)
        {
            session.stopCudaForDeviceFault(error);
        }, checkCanceled, m_precisionWeightReserve,
        [&](std::size_t lane)
        {
            return session.reusableCudaInputBytes(lane);
        }, m_featureReserve == 0,
        request.cropMode == CropMode::SmartAnime && detail::animeCudaInputMode() == "fused",
        std::move(serializePrimaryModels)};
    runCudaCropPipeline(normalizers, count, paths, complete, timings, limits, m_stats,
                        m_tuner ? &*m_tuner : nullptr, m_queueBytes, library);
}

void detail::CudaCropSchedule::report(RuntimeContext &runtime, const ImageNormalizer::StandaloneTimings &timings) const
{
    runtime.metric("smartCropCudaRequestedSessions", m_requested);
    runtime.metric("smartCropCudaMaxSessions", m_stats.limit);
    runtime.metric("smartCropCudaOptimalSessions", m_tuner ? m_tuner->selected() : m_stats.limit);
    if (usesPipeline())
    {
        runtime.metric("smartCropCudaLanes", m_stats.peak);
        runtime.metric("smartCropCudaLaneOverlapMs", timings.dualOverlapMs);
        runtime.metric("smartCropCudaPeakActiveSessions", m_stats.peak);
        runtime.metric("smartCropCudaPeakResidentSessions", m_stats.peakResident);
        runtime.metric("smartCropCudaMemoryAdmissions", static_cast<double>(m_stats.memoryAdmitted));
        runtime.metric("smartCropCudaMemoryDenials", static_cast<double>(m_stats.memoryDenied));
        runtime.metric("smartCropCudaWriterBackpressureMs", m_stats.writerBackpressureMs);
        runtime.metric("smartCropEncodeWorkers", m_encodeWorkers);
        runtime.metric("smartCropReadWorkers", m_readWorkers);
        runtime.metric("smartCropModelWorkers", modelWorkers());
        runtime.metric("smartCropPreencodedImages", static_cast<double>(m_stats.preencodedImages));
        runtime.metric("smartCropPreencodeMs", m_stats.preencodeMs);
        runtime.metric("smartCropCudaMemoryBypasses", static_cast<double>(m_stats.memoryBypasses));
        runtime.metric("smartCropCudaColdAdmissions", static_cast<double>(m_stats.coldAdmissions));
        runtime.metric("smartCropCudaShapeChanges", static_cast<double>(m_stats.shapeChanges));
        runtime.metric("smartCropCudaIsolatedMemorySamples", static_cast<double>(m_stats.isolatedMemorySamples));
        runtime.metric("smartCropCudaLargestIsolatedGrowth", static_cast<double>(m_stats.largestIsolatedGrowth));
        runtime.metric("smartCropCudaLargestColdGrowth", static_cast<double>(m_stats.largestColdGrowth));
        runtime.metric("smartCropCudaPeakReusedInputBytes", static_cast<double>(m_stats.peakReusedInputBytes));
        double busy = 0, laneSeconds = 0;
        for (int lane = 0; lane < m_sessions; ++lane)
        {
            const auto seconds = m_stats.activeSeconds[lane + 1];
            busy += seconds;
            laneSeconds += (lane + 1) * seconds;
            runtime.metric("smartCropCudaActive" + std::to_string(lane + 1) + "Ms", seconds * 1000);
            runtime.metric("smartCropCudaLane" + std::to_string(lane + 1) + "Images",
                           static_cast<double>(m_stats.laneImages[lane]));
        }
        runtime.metric("smartCropCudaAverageBusySessions", busy > 0 ? laneSeconds / busy : 0);
        runtime.metric("smartCropCudaMemoryThrottles", static_cast<double>(m_stats.memoryThrottles));
        runtime.metric("smartCropCudaMemoryWaitMs", m_stats.memoryWaitMs);
        runtime.metric("smartCropCudaMemoryExclusiveImages", static_cast<double>(m_stats.memoryExclusiveImages));
        runtime.metric("smartCropWaitDecodeMs", timings.decodeWaitMs);
        runtime.metric("smartCropHostQueueBytes", static_cast<double>(m_queueBytes));
        runtime.metric("smartCropHostExclusiveImages", static_cast<double>(m_stats.hostExclusiveImages));
        runtime.metric("smartCropCudaLaneRetries", static_cast<double>(m_stats.retries));
        runtime.metric("smartCropCudaDeviceFaults", static_cast<double>(m_stats.deviceFaults));
        runtime.metric("smartCropCudaPeakReservedBytes", static_cast<double>(m_stats.peakReservedBytes));
        runtime.metric("smartCropCudaFeatureReserveBytes", static_cast<double>(m_featureReserve));
        if (m_tuner)
        {
            runtime.metric("smartCropCudaOnlineTuning", m_tuner->online());
            runtime.metric("smartCropCudaTuningImages", static_cast<double>(m_tuner->positions()));
            runtime.metric("smartCropCudaTuningTrials", static_cast<double>(m_tuner->validTrials()));
            runtime.metric("smartCropCudaTuningDownshifts", static_cast<double>(m_tuner->slowdowns()));
            runtime.metric("smartCropCudaTuningCacheHit", m_tuner->cacheHit());
            runtime.metric("smartCropCudaTuningProfileHit", m_tuner->profileHit());
            const auto &rejected = m_tuner->diagnostics();
            runtime.metric("smartCropCudaTuningRejectedWorkload", static_cast<double>(rejected.workload));
            runtime.metric("smartCropCudaTuningRejectedConcurrency", static_cast<double>(rejected.concurrency));
            runtime.metric("smartCropCudaTuningRejectedDecode", static_cast<double>(rejected.decode));
            runtime.metric("smartCropCudaTuningRejectedWrite", static_cast<double>(rejected.write));
            runtime.metric("smartCropCudaTuningRejectedMemory", static_cast<double>(rejected.memory));
            runtime.metric("smartCropCudaTuningRejectedOutput", static_cast<double>(rejected.output));
        }
    }
}

void detail::CudaCropSchedule::save() const
{
    if (!m_tuner || !m_cache)
    {
        return;
    }
    if (m_tuner->online())
    {
        if (const auto &workload = m_tuner->profileWorkload())
        {
            m_cache->save(*workload, m_tuner->performance(), !m_stats.deviceFaults, true);
        }
        return;
    }
    const auto result = m_tuner->result();
    const bool healthy = result && !limited() && !m_stats.deviceFaults;
    if (m_tuner->usesProfiles())
    {
        if (const auto &workload = m_tuner->profileWorkload())
        {
            m_cache->save(*workload, m_tuner->performance(), healthy);
        }
    }
    else if (healthy)
    {
        m_cache->save(*result);
    }
}
#endif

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
