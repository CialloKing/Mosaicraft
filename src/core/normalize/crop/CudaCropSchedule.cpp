#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)

#include "core/normalize/NormalizeService.h"
#include "CudaCropPipeline.h"
#include "core/runtime/HostMemory.h"
#include "core/library/LibraryPng.h"
#include "SmartCropSession.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"
#include "SmartCropModels.h"
#include "core/runtime/Version.h"
#include "cmake/ports/opencv5/cutlass_crop_precision.hpp"
#include "json.hpp"
#include "third_party/picosha2/picosha2.h"

#include <cuda_runtime_api.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string_view>

namespace mosaicraft
{
namespace
{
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
} // namespace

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
} // namespace mosaicraft

#endif
