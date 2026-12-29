#pragma once

#include <cstdint>
#include <memory>
#include <opencv2/core.hpp>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace mosaicraft
{
enum class CropMode
{
    Center,
    SmartReal,
    SmartAnime
};

inline std::optional<CropMode> parseCropMode(std::string_view name)
{
    if (name == "center")
    {
        return CropMode::Center;
    }
    if (name == "smart-real")
    {
        return CropMode::SmartReal;
    }
    if (name == "smart-anime")
    {
        return CropMode::SmartAnime;
    }
    return std::nullopt;
}

inline const char *cropModeName(CropMode mode)
{
    switch (mode)
    {
    case CropMode::SmartReal:
        return "smart-real";
    case CropMode::SmartAnime:
        return "smart-anime";
    default:
        return "center";
    }
}

enum class CropDevice
{
    Auto,
    Cpu,
    Cuda,
    Vulkan,
    CudaVulkan
};

inline constexpr bool usesVulkanCropDevice(CropDevice device)
{
    return device == CropDevice::Vulkan || device == CropDevice::CudaVulkan;
}

inline std::optional<CropDevice> parseCropDevice(std::string_view name)
{
    if (name == "auto")
    {
        return CropDevice::Auto;
    }
    if (name == "cpu")
    {
        return CropDevice::Cpu;
    }
    if (name == "cuda")
    {
        return CropDevice::Cuda;
    }
    if (name == "vulkan")
    {
        return CropDevice::Vulkan;
    }
    if (name == "cuda+vulkan")
    {
        return CropDevice::CudaVulkan;
    }
    return std::nullopt;
}

inline const char *cropDeviceName(CropDevice device)
{
    switch (device)
    {
    case CropDevice::Auto: return "auto";
    case CropDevice::Cuda: return "cuda";
    case CropDevice::Vulkan: return "vulkan";
    case CropDevice::CudaVulkan: return "cuda+vulkan";
    default: return "cpu";
    }
}

enum class SmartCropCudaFault
{
    None,
    Retryable,
    OutOfMemory,
    RestartRequired
};

class SmartCropError : public std::runtime_error
{
public:
    SmartCropError(const char *code, const std::string &message, SmartCropCudaFault fault = SmartCropCudaFault::None)
        : std::runtime_error(message), m_code(code), m_fault(fault)
    {
    }
    const char *code() const noexcept
    {
        return m_code;
    }

    bool canRetryImage() const noexcept
    {
        const std::string_view code(m_code);
        return m_fault != SmartCropCudaFault::RestartRequired && (code == "smart_crop_inference" ||
               code == "smart_crop_cuda_inference" || code == "smart_crop_vulkan_inference");
    }

    SmartCropCudaFault cudaFault() const noexcept
    {
        return m_fault;
    }

private:
    const char *m_code;
    SmartCropCudaFault m_fault;
};

struct SmartCropCudaTiming
{
    double uploadSubmitMs = 0, uploadDeviceMs = 0, syncWaitMs = 0, downloadMs = 0;
    std::uint64_t uploadBytes = 0;
    std::size_t uploads = 0, timedUploads = 0, syncs = 0, images = 0;

    void merge(const SmartCropCudaTiming &other)
    {
        uploadSubmitMs += other.uploadSubmitMs;
        uploadDeviceMs += other.uploadDeviceMs;
        syncWaitMs += other.syncWaitMs;
        downloadMs += other.downloadMs;
        uploadBytes += other.uploadBytes;
        uploads += other.uploads;
        timedUploads += other.timedUploads;
        syncs += other.syncs;
        images += other.images;
    }
};

struct SmartCropAnalysis
{
    cv::Mat foreground;
    // Coordinates are fractions of the uncropped image, independent of either model's input size.
    std::vector<cv::Rect2d> faces;
    double saliencyMs = 0, faceMs = 0;
    CropMode mode = CropMode::Center;
    size_t optimizedCudaInputs = 0;
    SmartCropCudaTiming cudaTiming;
};

struct SmartCropModelPair
{
    CropMode mode;
    std::vector<unsigned char> saliency;
    std::vector<unsigned char> face;
};

struct SmartCropDecision
{
    cv::Rect roi;
    bool faceFound;
    bool mainFaceClipped;
};

struct SmartCropStats
{
    size_t facesFound = 0, moved = 0, centered = 0, mainFaceClipped = 0;
    size_t optimizedCudaInputs = 0;
    double inferenceMs = 0, saliencyMs = 0, faceMs = 0;
    SmartCropCudaTiming cudaTiming;
};

SmartCropDecision chooseSmartCrop(cv::Size covered, cv::Size target, const SmartCropAnalysis &analysis);
bool smartCropAvailable() noexcept;
bool smartCropModelsInstalled() noexcept;
bool smartCropCudaAvailable() noexcept;
struct SmartCropVulkanCapabilities
{
    bool vulkan = false;
    bool cudaVulkan = false;
};
SmartCropVulkanCapabilities smartCropVulkanCapabilities() noexcept;
bool smartCropCudaSessionsAvailable() noexcept;
void requireSmartCropDevice(CropDevice device);
SmartCropModelPair loadSmartCropModelPair(CropMode mode);

namespace detail
{
std::string_view animeCudaInputMode() noexcept;
}

// Each worker owns an instance: DNN inputs and detector state are mutable.
class SmartCropInference
{
public:
    SmartCropInference(const SmartCropModelPair &models, CropDevice device, std::optional<int> vulkan = {},
                       int threads = 0);
    ~SmartCropInference();
    void probe();
    std::uint64_t reusableCudaInputBytes() const noexcept;
    SmartCropAnalysis analyze(const cv::Mat &image, bool overlapModels = false);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
}
