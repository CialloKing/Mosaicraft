#include "SmartCropDevice.h"

#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>

#if MOSAICRAFT_SMART_CROP_CUDA
#include <opencv2/core/cuda.hpp>
#endif

namespace mosaicraft
{
#if MOSAICRAFT_SMART_CROP
namespace crop_device
{
#if MOSAICRAFT_SMART_CROP_CUDA
SmartCropCudaFault cudaFault(const cv::Exception &error)
{
    // OpenCV wraps the NVIDIA status in a cv::Exception and does not retain the numeric code.
    const std::string_view message(error.what());
    for (const auto *fatal : {"an illegal memory access", "device-side assert", "unspecified launch failure",
                              "launch timed out", "context is destroyed", "context has been destroyed",
                              "CUDA_ERROR_ILLEGAL_ADDRESS", "CUDA_ERROR_ASSERT", "CUDA_ERROR_LAUNCH_FAILED",
                              "CUDA_ERROR_LAUNCH_TIMEOUT", "CUDA_ERROR_CONTEXT_IS_DESTROYED",
                              "misaligned address", "hardware stack error", "illegal instruction",
                              "invalid address space", "invalid program counter"})
    {
        if (message.find(fatal) != std::string_view::npos)
        {
            return SmartCropCudaFault::RestartRequired;
        }
    }
    if (message.find("out of memory") != std::string_view::npos || message.find("CUDA_ERROR_OUT_OF_MEMORY") != std::string_view::npos)
    {
        return SmartCropCudaFault::OutOfMemory;
    }
    return SmartCropCudaFault::Retryable;
}

void checkCudaError(CropDevice device, const cv::Exception &error, const char *code)
{
    // OpenCV also throws cv::Exception for invalid graphs and host allocations.
    if (device == CropDevice::Cuda && (error.code == cv::Error::GpuApiCallError || error.code == cv::Error::GpuNotSupported))
    {
        throw SmartCropError(code, error.what(), cudaFault(error));
    }
}
#endif

cv::dnn::Net modelNet(const std::vector<unsigned char> &bytes, CropDevice device)
{
    // The OpenCV 5 graph engine preserves the original ONNX input dimensions.
    auto net = cv::dnn::readNetFromONNX(bytes, cv::dnn::ENGINE_OPENCV);
#if MOSAICRAFT_SMART_CROP_CUDA
    if (device == CropDevice::Cuda)
    {
        net.setPreferableBackend(cv::dnn::DNN_BACKEND_CUDA);
        net.setPreferableTarget(cv::dnn::DNN_TARGET_CUDA);
        net.enableTF32(false);
    }
#else
    (void)device;
#endif
    return net;
}

#if MOSAICRAFT_SMART_CROP_CUDA
void requireCudaConvolutions(const cv::Ptr<const cv::dnn::Graph> &graph, const char *model)
{
    size_t convolutionCount = 0;
    size_t cudaConvolutionCount = 0;
    std::string firstUnsupported;
    if (graph)
    {
        const auto &ops = graph->prog();
        for (size_t i = 0; i < ops.size(); ++i)
        {
            if (ops[i] && ops[i]->type == "Conv2")
            {
                ++convolutionCount;
                if (graph->opBackend(static_cast<int>(i)) == cv::dnn::DNN_BACKEND_CUDA)
                {
                    ++cudaConvolutionCount;
                }
                else if (firstUnsupported.empty())
                {
                    firstUnsupported = "op=" + std::to_string(i) + ", backend=" +
                        std::to_string(graph->opBackend(static_cast<int>(i)));
                }
            }
        }
    }
    if (convolutionCount == 0 || cudaConvolutionCount != convolutionCount)
    {
        // OpenCV can execute a whole unsupported graph on the CPU even after setPreferableTarget().
        const auto detail = " (CUDA Conv2 nodes: " + std::to_string(cudaConvolutionCount) + "/" +
            std::to_string(convolutionCount) + (firstUnsupported.empty() ? "" : "; first unsupported " + firstUnsupported) + ")";
        throw SmartCropError("smart_crop_cuda_fallback", std::string(model) + " did not execute all convolutions on CUDA" + detail,
                             SmartCropCudaFault::Retryable);
    }
}
#endif
} // namespace crop_device

using namespace crop_device;
#endif

bool smartCropCudaAvailable() noexcept
{
    return MOSAICRAFT_SMART_CROP_CUDA;
}

bool smartCropCudaSessionsAvailable() noexcept
{
#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
    return true;
#else
    return false;
#endif
}

std::string_view detail::animeCudaInputMode() noexcept
{
#if MOSAICRAFT_SMART_CROP && MOSAICRAFT_SMART_CROP_CUTLASS && defined(CV_DNN_MOSAICRAFT_CUDA_INPUT)
    const auto *value = std::getenv("MOSAICRAFT_SMART_CROP_CUDA_INPUT");
    const std::string_view mode = value ? value : "fused";
    if (mode == "pinned")
    {
        return "pinned";
    }
    if (mode == "fused")
    {
        return "fused";
    }
#endif
    return "legacy";
}

void requireSmartCropDevice(CropDevice device)
{
    if (device != CropDevice::Cuda)
    {
        return;
    }
#if MOSAICRAFT_SMART_CROP_CUDA
    try
    {
        if (cv::cuda::getCudaEnabledDeviceCount() <= 0 || !cv::cuda::DeviceInfo().isCompatible())
        {
            throw SmartCropError("smart_crop_cuda_device", "no CUDA device with a compatible driver and OpenCV architecture",
                                 SmartCropCudaFault::Retryable);
        }
        const auto targets = cv::dnn::getAvailableTargets(cv::dnn::DNN_BACKEND_CUDA);
        if (std::find(targets.begin(), targets.end(), cv::dnn::DNN_TARGET_CUDA) == targets.end())
        {
            throw SmartCropError("smart_crop_cuda_device", "OpenCV CUDA DNN FP32 is unavailable", SmartCropCudaFault::Retryable);
        }
    }
    catch (const cv::Exception &error)
    {
        throw SmartCropError("smart_crop_cuda_device", std::string("CUDA smart crop device check failed: ") + error.what(),
                             cudaFault(error));
    }
#else
    throw SmartCropError("smart_crop_cuda_unavailable", "this build does not support CUDA smart crop");
#endif
}
} // namespace mosaicraft
