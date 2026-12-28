#pragma once

#include "SmartCropDevice.h"

#if MOSAICRAFT_SMART_CROP && MOSAICRAFT_SMART_CROP_CUTLASS && defined(CV_DNN_MOSAICRAFT_CUDA_INPUT)

#include "core/CudaCropTuning.h"
#include "compute/cuda/DeviceBuffer.cuh"
#include "compute/cuda/crop/SmartCropCudaInput.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <string_view>
#if defined(MOSAICRAFT_HAS_CUDA_DNN_TIMING)
#include <opencv2/dnn/mosaicraft_cuda_timing.hpp>
#endif

namespace mosaicraft::crop_device
{
inline void requireCropInputCuda(cudaError_t status)
{
    if (status != cudaSuccess)
    {
        CV_Error(cv::Error::GpuApiCallError, cudaGetErrorString(status));
    }
}

class AnimeCudaInput
{
public:
    std::uint64_t reusableBytes() const noexcept
    {
        return m_raw.capacityBytes();
    }

    template <class Pad>
    std::optional<cv::Mat> forward(cv::dnn::Net &net, const cv::Mat &image, cv::Size size, cv::Point padding, Pad &&pad)
    {
        const auto pixels = static_cast<std::uint64_t>(size.width) * size.height;
        if (m_mode == "legacy" || m_disabled || image.type() != CV_8UC3)
        {
            return std::nullopt;
        }
        // The host buffer is reused only after synchronous forward has consumed it.
        const bool fused = m_mode == "fused";
        if (pixels > detail::kCudaCropCachedInputPixels)
        {
#ifdef _WIN32
            if (fused && image.isContinuous())
            {
                return forwardLarge(net, image, size, padding, pixels);
            }
#endif
            return std::nullopt;
        }
        const std::size_t bytes = fused ? image.total() * image.elemSize() : pixels * 3 * sizeof(float);
        if (!reserve(m_pinned.allocate(bytes)) || (fused && !reserve(m_raw.allocate(bytes))))
        {
            m_disabled = true;
            m_pinned.reset();
            m_raw.reset();
            return std::nullopt;
        }

        Transfer input{m_pinned.get(), bytes, nullptr, {}, nullptr};
        if (fused)
        {
            const auto rowBytes = static_cast<std::size_t>(image.cols) * image.elemSize();
            for (int y = 0; y < image.rows; ++y)
            {
                std::memcpy(m_pinned.get() + y * rowBytes, image.ptr(y), rowBytes);
            }
            input.rawDevice = m_raw.get();
            input.layout = {image.cols, image.rows, size.width, size.height, padding.x, padding.y};
            input.lookup = &pixelValues();
        }
        else
        {
            const int shape[] = {1, 3, size.height, size.width};
            cv::Mat blob(4, shape, CV_32F, m_pinned.get());
            cv::dnn::blobFromImage(pad(), blob, 1.0 / 255, size, cv::Scalar(), true);
            if (blob.data != m_pinned.get())
            {
                std::memcpy(m_pinned.get(), blob.data, bytes);
            }
        }
        return net.forwardMosaicraftCudaInput(size, &upload, &input, "output0");
    }

private:
    struct Transfer
    {
        const std::uint8_t *source;
        std::size_t bytes;
        std::uint8_t *rawDevice;
        cuda::SmartCropInputLayout layout;
        const cuda::SmartCropPixelValues *lookup;
    };

#ifdef _WIN32
    static std::optional<cv::Mat> forwardLarge(cv::dnn::Net &net, const cv::Mat &image, cv::Size size,
                                                cv::Point padding, std::uint64_t pixels)
    {
        const auto bytes = image.total() * image.elemSize();
        std::size_t free = 0, total = 0;
        requireCropInputCuda(cudaMemGetInfo(&free, &total));
        if (!detail::cudaCropMemoryFits({free}, 0, detail::cudaCropImageBytes(pixels) + bytes))
        {
            return std::nullopt;
        }
        // 大图用当前解码缓冲上传，避免锁页或让单张大图扩大整个会话的缓存。
        cuda::DeviceBuffer<std::uint8_t> raw;
        if (!reserve(raw.allocate(bytes)))
        {
            return std::nullopt;
        }
        Transfer input{image.ptr(), bytes, raw.get(), {image.cols, image.rows, size.width, size.height,
                                                      padding.x, padding.y}, &pixelValues()};
        return net.forwardMosaicraftCudaInput(size, &upload, &input, "output0");
    }
#endif

    static bool reserve(cudaError_t status)
    {
        if (status == cudaErrorMemoryAllocation)
        {
            cudaGetLastError();
            return false;
        }
        requireCropInputCuda(status);
        return true;
    }

    static const cuda::SmartCropPixelValues &pixelValues()
    {
        static const auto values = []()
        {
            // Use OpenCV's exact FP32 values, including the normalization of the padding byte.
            cv::Mat ramp(1, 256, CV_8UC3);
            for (int value = 0; value < ramp.cols; ++value)
            {
                const auto byte = static_cast<std::uint8_t>(value);
                ramp.at<cv::Vec3b>(0, value) = cv::Vec3b(byte, byte, byte);
            }
            const auto blob = cv::dnn::blobFromImage(ramp, 1.0 / 255, ramp.size(), cv::Scalar(), true);
            cuda::SmartCropPixelValues result;
            std::copy_n(blob.ptr<float>(), 256, result.values);
            return result;
        }();
        return values;
    }

    static void upload(void *opaque, float *destination, void *nativeStream)
    {
        const auto &input = *static_cast<const Transfer *>(opaque);
        const auto stream = static_cast<cudaStream_t>(nativeStream);
        void *uploadTarget = input.rawDevice ? static_cast<void *>(input.rawDevice) : destination;
#if defined(MOSAICRAFT_HAS_CUDA_DNN_TIMING)
        requireCropInputCuda(static_cast<cudaError_t>(cv::dnn::mosaicraftCudaUpload(uploadTarget, input.source, input.bytes, stream)));
#else
        requireCropInputCuda(cudaMemcpyAsync(uploadTarget, input.source, input.bytes, cudaMemcpyHostToDevice, stream));
#endif
        if (input.rawDevice)
        {
            requireCropInputCuda(cuda::launchSmartCropCudaInput(input.rawDevice, destination, input.layout, *input.lookup, stream));
        }
    }

    const std::string_view m_mode = detail::animeCudaInputMode();
    bool m_disabled = false;
    cuda::PinnedBuffer m_pinned;
    cuda::DeviceBuffer<std::uint8_t> m_raw;
};
} // namespace mosaicraft::crop_device

#endif
