#include "SmartCropSession.h"
#include "core/normalize/NormalizeService.h"
#include "core/runtime/RuntimeContext.h"
#if MOSAICRAFT_SMART_CROP_VULKAN
#include "core/runtime/platform/ExecutablePath.h"
#include "core/runtime/WorkerPool.h"
#include <charconv>
#include <cstdlib>
#endif
#if MOSAICRAFT_SMART_CROP_CUDA
#include "SmartCropCudaRecovery.h"
#include <opencv2/core/cuda.hpp>
#endif

namespace mosaicraft
{
#if MOSAICRAFT_SMART_CROP_VULKAN
namespace
{
int selectCropVulkanDevice(bool dual, bool legacyTrial = false)
{
    const auto *value = std::getenv("MOSAICRAFT_SMART_CROP_VULKAN_DEVICE");
    int device = -1;
    if (value || legacyTrial)
    {
        const std::string_view index = value ? value : "";
        const auto parsed = std::from_chars(index.data(), index.data() + index.size(), device);
        if (parsed.ec != std::errc{} || parsed.ptr != index.data() + index.size() || device < 0)
        {
            throw SmartCropError("smart_crop_vulkan_device",
                                 "set MOSAICRAFT_SMART_CROP_VULKAN_DEVICE to an enumerated index");
        }
    }
    return SmartCropVulkan::selectDevice(device, dual);
}
}
#endif

SmartCropVulkanCapabilities smartCropVulkanCapabilities() noexcept
{
    SmartCropVulkanCapabilities result;
#if MOSAICRAFT_SMART_CROP_VULKAN
    try
    {
        const auto directory = executableDirectory() / "models" / "vulkan";
        for (const char *asset : {"saliency.param", "saliency.bin", "real.param", "real.bin", "anime.param", "anime.bin"})
        {
            // Keep the dialog probe cheap. The inference session verifies the contents before building.
            if (!std::filesystem::is_regular_file(directory / asset))
            {
                return result;
            }
        }
        const SmartCropVulkanRuntime vulkan;
        (void)selectCropVulkanDevice(false);
        result.vulkan = true;
        if (smartCropCudaAvailable())
        {
            (void)selectCropVulkanDevice(true);
            requireSmartCropDevice(CropDevice::Cuda);
            result.cudaVulkan = true;
        }
    }
    catch (const std::exception &)
    {
        // An unavailable adapter or inaccessible model leaves the corresponding choice hidden.
    }
#endif
    return result;
}

SmartCropSessions::SmartCropSessions(const BuildRequest &request, RuntimeContext &runtime,
                                     [[maybe_unused]] std::size_t count, bool standalone,
                                     [[maybe_unused]] bool legacyTrial)
{
    if (request.cropMode == CropMode::Center)
    {
        return;
    }
    const auto policy = request.cropDevice.value_or(CropDevice::Auto);
    if (!usesVulkanCropDevice(policy))
    {
        primary.emplace(request.cropMode, policy, runtime, standalone, std::nullopt, request.threads);
        return;
    }
#if MOSAICRAFT_SMART_CROP_VULKAN
    const bool dual = policy == CropDevice::CudaVulkan;
    if (dual)
    {
        if (!smartCropCudaAvailable())
        {
            throw SmartCropError("smart_crop_cuda_unavailable", "CUDA + Vulkan requires a CUDA smart crop build");
        }
        if (count < 8 || normalizationWorkerCount(request.threads) < 4)
        {
            throw SmartCropError("smart_crop_dual_budget", "CUDA + Vulkan requires at least eight files and four threads");
        }
        // The mobile Vulkan lane can fall behind on medium anime inputs. Limit assignment without resizing inputs.
        vulkanMaxPixels = request.cropMode == CropMode::SmartAnime ? 768ull * 1024 : detail::kDualVulkanMaxPixels;
        if (const auto *value = legacyTrial ? std::getenv("MOSAICRAFT_SMART_CROP_DUAL_MAX_PIXELS") : nullptr)
        {
            const std::string_view limit(value);
            const auto parsed = std::from_chars(limit.data(), limit.data() + limit.size(), vulkanMaxPixels);
            if (parsed.ec != std::errc{} || parsed.ptr != limit.data() + limit.size() ||
                vulkanMaxPixels < 1024 || vulkanMaxPixels > detail::kDualVulkanMaxPixels)
            {
                throw SmartCropError("smart_crop_dual_budget", "dual GPU pixel limit must be in [1024, 4194304]");
            }
        }
    }
    m_vulkanRuntime.emplace();
    const int device = selectCropVulkanDevice(dual, legacyTrial);
    if (dual)
    {
        // Probe the two adapters in parallel and join before publishing any output.
        WorkerPool probe(1);
        probe.start(1, [&](std::size_t)
        {
            // 双设备流水线还需给 CUDA、读取和有序写出各留一个执行位。
            const int available = normalizationWorkerCount(request.threads) - 3;
            secondary.emplace(request.cropMode, CropDevice::Cpu, runtime, false, device, available);
        });
        primary.emplace(request.cropMode, CropDevice::Cuda, runtime, false, std::nullopt, request.threads);
        probe.wait();
        if (standalone)
        {
            runtime.computeIdentity("dual", "fp32", "opencv-dnn+ncnn-vulkan");
        }
    }
    else
    {
        primary.emplace(request.cropMode, CropDevice::Cpu, runtime, standalone, device, request.threads);
    }
#else
    throw SmartCropError("smart_crop_vulkan_unavailable", "this build does not support Vulkan smart crop");
#endif
}

SmartCropSession::SmartCropSession(CropMode mode, CropDevice policy, RuntimeContext &runtime, bool standalone,
                                   std::optional<int> vulkan, int threads)
    : m_runtime(runtime), m_policy(policy), m_standalone(standalone), m_vulkan(vulkan), m_threads(threads),
      m_initial(policy == CropDevice::Cuda ? CropDevice::Cuda : CropDevice::Cpu)
{
    m_runtime.metric("smartCropCudaFallbacks", 0);
    m_runtime.metric("smartCropCudaRecoveries", 0);
    m_runtime.stage("loading_crop_models");
    if (m_policy == CropDevice::Cuda)
    {
        requireSmartCropDevice(CropDevice::Cuda);
#if MOSAICRAFT_SMART_CROP_CUDA
        m_cudaDevice = cv::cuda::getDevice();
#endif
    }
    m_models = loadSmartCropModelPair(mode);
#if MOSAICRAFT_SMART_CROP_CUDA
    if (!m_vulkan && m_policy == CropDevice::Auto)
    {
        m_autoCuda = std::make_unique<SmartCropCudaRecovery>(m_models, m_runtime, standalone, m_cudaDevice);
        m_initial = m_autoCuda->initialize() ? CropDevice::Cuda : CropDevice::Cpu;
    }
    if (!m_autoCuda || m_initial == CropDevice::Cpu)
#endif
    {
        useSession(m_initial);
    }
    m_primaryCuda = m_initial == CropDevice::Cuda;
    reportDevice(m_vulkan ? "vulkan" : cropDeviceName(m_initial));
}

SmartCropSession::~SmartCropSession() = default;

void SmartCropSession::useSession(CropDevice device)
{
    auto next = std::make_unique<SmartCropInference>(m_models, device, m_vulkan, m_threads);
    next->probe();
    m_session = std::move(next);
}

void SmartCropSession::reportDevice(const char *device) const
{
    if (m_standalone)
    {
        m_runtime.computeIdentity(device, "fp32", m_vulkan ? "ncnn-vulkan" : "opencv-dnn");
    }
}

SmartCropAnalysis SmartCropSession::analyze(const cv::Mat &image, bool overlapModels)
{
#if MOSAICRAFT_SMART_CROP_CUDA
    if (m_autoCuda)
    {
        if (auto result = m_autoCuda->tryAnalyze(image, m_deferPrimaryFault, overlapModels && !m_serializePrimaryModels))
        {
            m_recovery.succeeded();
            m_primaryCuda = true;
            m_runtime.metric("smartCropCudaImages", static_cast<double>(++m_cudaImages));
            m_session.reset(); // 释放回退时 CPU 会话留下的输入缓冲区。
            reportDevice("cuda");
            return std::move(*result);
        }
        m_primaryCuda = false;
        reportDevice("cpu");
    }
#endif
    if (!m_session)
    {
        useSession(CropDevice::Cpu);
    }
    const auto infer = [&](bool retry)
    {
        return m_session->analyze(image, !retry && overlapModels && !m_serializePrimaryModels);
    };
    const auto resetAndProbe = [&]()
    {
        m_session.reset();
        useSession(m_policy == CropDevice::Cuda ? CropDevice::Cuda : CropDevice::Cpu);
    };
    // The CUDA scheduler must drain other lanes before an isolated retry. Its retry
    // already counts as the second attempt, not the start of another recovery loop.
    auto result = m_recovery.run(infer, resetAndProbe, m_retry, m_deferPrimaryFault && m_policy == CropDevice::Cuda);
    if (m_vulkan)
    {
        m_runtime.metric("smartCropVulkanImages", static_cast<double>(++m_vulkanImages));
    }
    else if (m_policy == CropDevice::Cuda)
    {
        m_runtime.metric("smartCropCudaImages", static_cast<double>(++m_cudaImages));
    }
    else
    {
        m_runtime.metric("smartCropCpuImages", static_cast<double>(++m_cpuImages));
    }
    return result;
}

ImageNormalizer SmartCropSession::normalizer(int width, int height)
{
    return ImageNormalizer(width, height, [this](const cv::Mat &image)
    {
        return analyze(image);
    }, &m_stats, &m_runtime, m_threads);
}

std::vector<ImageNormalizer> SmartCropSession::cudaNormalizers(int count, int width, int height, bool overlapModels)
{
    std::vector<ImageNormalizer> result;
    result.reserve(count);
    result.emplace_back(width, height, [this, overlapModels](const cv::Mat &image)
    {
        return analyze(image, overlapModels);
    }, &m_stats, &m_runtime, m_threads);
    m_cudaLanes.resize(count - 1);
    for (auto &lane : m_cudaLanes)
    {
        result.emplace_back(width, height, [this, &lane, overlapModels](const cv::Mat &image)
        {
            if (!lane.session)
            {
                // The pool's memory admission binds this worker to the primary CUDA device.
                auto session = std::make_unique<SmartCropInference>(m_models, CropDevice::Cuda);
                session->probe();
                lane.session = std::move(session);
            }
            auto analysis = lane.session->analyze(image, overlapModels);
            ++lane.images;
            return analysis;
        }, &lane.stats, &m_runtime, m_threads);
    }
    return result;
}

bool SmartCropSession::primaryUsesCuda() const noexcept
{
    return m_primaryCuda;
}

void SmartCropSession::releaseCuda(std::size_t lane) noexcept
{
    m_cudaLanes[lane - 1].session.reset();
}

std::uint64_t SmartCropSession::reusableCudaInputBytes(std::size_t lane) const noexcept
{
    const auto *session = lane ? m_cudaLanes[lane - 1].session.get() : m_session.get();
    return session ? session->reusableCudaInputBytes() : 0;
}

void SmartCropSession::retryPrimaryCuda()
{
#if MOSAICRAFT_SMART_CROP_CUDA
    if (m_autoCuda)
    {
        m_primaryCuda = m_autoCuda->initialize();
    }
    else
    {
        // 强制 CUDA 也能在释放其他会话后重试，先释放本会话的工作区。
        m_session.reset();
        useSession(CropDevice::Cuda);
    }
#endif
}

void SmartCropSession::stopCudaForDeviceFault([[maybe_unused]] const SmartCropError &error)
{
#if MOSAICRAFT_SMART_CROP_CUDA
    if (m_autoCuda)
    {
        m_primaryCuda = false;
        m_autoCuda->stopForDeviceFault(error);
    }
    else
    {
        throw error;
    }
#endif
}

CropDevice SmartCropSession::initialDevice() const
{
    return m_initial;
}

void SmartCropSession::finish()
{
#if MOSAICRAFT_SMART_CROP_CUDA
    if (m_autoCuda)
    {
        m_autoCuda->finish();
    }
#endif
}

void SmartCropSession::report(const SmartCropSession *secondary) const
{
    m_runtime.metric("smartCropCpuImages", static_cast<double>(m_cpuImages));
    auto cudaImages = m_cudaImages;
    SmartCropStats other = secondary ? secondary->m_stats : SmartCropStats{};
    for (const auto &lane : m_cudaLanes)
    {
        cudaImages += lane.images;
        other.facesFound += lane.stats.facesFound;
        other.moved += lane.stats.moved;
        other.centered += lane.stats.centered;
        other.mainFaceClipped += lane.stats.mainFaceClipped;
        other.inferenceMs += lane.stats.inferenceMs;
        other.saliencyMs += lane.stats.saliencyMs;
        other.faceMs += lane.stats.faceMs;
        other.optimizedCudaInputs += lane.stats.optimizedCudaInputs;
        other.cudaTiming.merge(lane.stats.cudaTiming);
    }
    m_runtime.metric("smartCropCudaImages", static_cast<double>(cudaImages));
    m_runtime.metric("smartCropCudaLanes", cudaImages ? 1 : 0);
    m_runtime.metric("smartCropCudaPeakActiveSessions", cudaImages ? 1 : 0);
    m_runtime.metric("smartCropCudaSecondLaneImages", m_cudaLanes.empty() ? 0 : static_cast<double>(m_cudaLanes.front().images));
    if (m_cpuImages && cudaImages)
    {
        reportDevice("mixed");
    }
    if (m_vulkan || secondary)
    {
        m_runtime.metric("smartCropVulkanImages", static_cast<double>(secondary ? secondary->m_vulkanImages : m_vulkanImages));
    }
    if (secondary)
    {
        m_runtime.metric("smartCropCudaSaliencyMs", m_stats.saliencyMs);
        m_runtime.metric("smartCropCudaFaceMs", m_stats.faceMs);
        m_runtime.metric("smartCropVulkanSaliencyMs", other.saliencyMs);
        m_runtime.metric("smartCropVulkanFaceMs", other.faceMs);
    }
    m_runtime.metric("smartCropFacesFound", static_cast<double>(m_stats.facesFound + other.facesFound));
    m_runtime.metric("smartCropMoved", static_cast<double>(m_stats.moved + other.moved));
    m_runtime.metric("smartCropCentered", static_cast<double>(m_stats.centered + other.centered));
    m_runtime.metric("smartCropMainFaceClipped", static_cast<double>(m_stats.mainFaceClipped + other.mainFaceClipped));
    m_runtime.metric("smartCropInferenceWorkerMs", m_stats.inferenceMs + other.inferenceMs);
    m_runtime.metric("smartCropSaliencyMs", m_stats.saliencyMs + other.saliencyMs);
    m_runtime.metric("smartCropFaceMs", m_stats.faceMs + other.faceMs);
    m_runtime.metric("smartCropOptimizedCudaInputs", static_cast<double>(m_stats.optimizedCudaInputs + other.optimizedCudaInputs));
    auto cudaTiming = m_stats.cudaTiming;
    cudaTiming.merge(other.cudaTiming);
    if (cudaTiming.images)
    {
        m_runtime.metric("smartCropCudaTimedImages", static_cast<double>(cudaTiming.images));
        m_runtime.metric("smartCropCudaUploadSubmitMs", cudaTiming.uploadSubmitMs);
        m_runtime.metric("smartCropCudaUploadDeviceMs", cudaTiming.uploadDeviceMs);
        m_runtime.metric("smartCropCudaUploadBytes", static_cast<double>(cudaTiming.uploadBytes));
        m_runtime.metric("smartCropCudaUploadCopies", static_cast<double>(cudaTiming.uploads));
        m_runtime.metric("smartCropCudaTimedUploadCopies", static_cast<double>(cudaTiming.timedUploads));
        m_runtime.metric("smartCropCudaSyncWaitMs", cudaTiming.syncWaitMs);
        m_runtime.metric("smartCropCudaSyncCalls", static_cast<double>(cudaTiming.syncs));
        m_runtime.metric("smartCropCudaDownloadMs", cudaTiming.downloadMs);
    }
}
}
