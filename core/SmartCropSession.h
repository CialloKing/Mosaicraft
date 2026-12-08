#pragma once

#include "ImageNormalizer.h"
#include "SmartCrop.h"
#if MOSAICRAFT_SMART_CROP_VULKAN
#include "SmartCropVulkan.h"
#endif
#include <atomic>
#include <vector>

namespace mosaicraft
{
struct BuildRequest;
class RuntimeContext;
class SmartCropCudaRecovery;

// 同一批次串行推理，复用模型和检测器缓冲区。
class SmartCropSession
{
public:
    SmartCropSession(CropMode mode, CropDevice policy, RuntimeContext &runtime, bool standalone, std::optional<int> vulkan = {});
    ~SmartCropSession();
    ImageNormalizer normalizer(int width, int height);
    std::vector<ImageNormalizer> cudaNormalizers(int count, int width, int height, bool overlapModels);
    bool primaryUsesCuda() const noexcept;
    int cudaDevice() const noexcept
    {
        return m_cudaDevice;
    }
    void releaseCuda(std::size_t lane) noexcept;
    std::uint64_t reusableCudaInputBytes(std::size_t lane) const noexcept;
    void deferPrimaryFault(bool defer) noexcept
    {
        m_deferPrimaryFault = defer;
    }
    void retryPrimaryCuda();
    void serializePrimaryModels() noexcept
    {
        m_serializePrimaryModels = true;
    }
    void stopCudaForDeviceFault(const SmartCropError &error);
    CropDevice initialDevice() const;
    void finish();
    void report(const SmartCropSession *secondary = nullptr) const;

private:
    SmartCropAnalysis analyze(const cv::Mat &image, bool overlapModels = false);
    void useSession(CropDevice device);
    void reportDevice(const char *device) const;

    RuntimeContext &m_runtime;
    CropDevice m_policy;
    bool m_standalone;
    std::optional<int> m_vulkan;
    SmartCropModelPair m_models{};
    std::unique_ptr<SmartCropInference> m_session;
    int m_cudaDevice = -1;
#if MOSAICRAFT_SMART_CROP_CUDA
    std::unique_ptr<SmartCropCudaRecovery> m_autoCuda;
#endif
    CropDevice m_initial;
    SmartCropStats m_stats;
    struct CudaLane
    {
        SmartCropStats stats;
        std::unique_ptr<SmartCropInference> session;
        std::size_t images = 0;
    };
    std::vector<CudaLane> m_cudaLanes;
    std::atomic<bool> m_primaryCuda{false};
    bool m_deferPrimaryFault = false;
    bool m_serializePrimaryModels = false;
    size_t m_cpuImages = 0, m_cudaImages = 0, m_vulkanImages = 0;
};

struct SmartCropSessions
{
    SmartCropSessions(const BuildRequest &request, RuntimeContext &runtime, std::size_t count,
                      bool standalone, bool legacyTrial = false);

#if MOSAICRAFT_SMART_CROP_VULKAN
private:
    // Release inference networks before shutting down the ncnn instance.
    std::optional<SmartCropVulkanRuntime> m_vulkanRuntime;
public:
#endif
    std::optional<SmartCropSession> primary, secondary;
    std::size_t vulkanMaxPixels = 0;
};
}
