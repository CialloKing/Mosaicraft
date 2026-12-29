#include "SmartCropVulkan.h"
#include "core/runtime/platform/ExecutablePath.h"
#include "core/runtime/ProcessResources.h"
#include "SmartCrop.h"
#include "SmartCropVulkanAssets.h"
#include "third_party/picosha2/picosha2.h"

#include <command.h>
#include <gpu.h>
#include <layer.h>
#include <net.h>
#include <opencv2/dnn.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>

namespace mosaicraft
{
namespace
{
std::mutex vulkanRuntimeMutex;
std::size_t vulkanRuntimeUsers = 0;

const ncnn::GpuInfo &gpuInfo(int device)
{
    if (device < 0 || device >= ncnn::get_gpu_count())
    {
        throw SmartCropError("smart_crop_vulkan_device", "Vulkan device index was not enumerated");
    }
    return ncnn::get_gpu_info(device);
}

void require(bool ok, const std::string &message)
{
    if (!ok)
    {
        throw SmartCropError("smart_crop_vulkan_inference", message);
    }
}

std::filesystem::path verifiedAsset(const char *name, const char *hash)
{
    const auto file = executableDirectory() / "models" / "vulkan" / name;
    std::ifstream input(file, std::ios::binary);
    if (!input || picosha2::hash256_hex_string(std::istreambuf_iterator<char>(input), {}) != hash)
    {
        throw SmartCropError("smart_crop_model", std::string("missing or mismatched Vulkan model asset: ") + name);
    }
    return file;
}

void initNet(ncnn::Net &net, int device, const char *param, const char *paramHash, const char *bin, const char *binHash)
{
    net.set_vulkan_device(device);
    auto &opt = net.opt;
    opt.use_vulkan_compute = true;
    opt.use_fp16_arithmetic = opt.use_fp16_storage = opt.use_fp16_packed = opt.use_fp16_uniform = false;
    opt.use_bf16_storage = opt.use_bf16_packed = false;
    opt.use_int8_inference = opt.use_int8_arithmetic = opt.use_int8_storage = opt.use_int8_packed = opt.use_int8_uniform = false;
    opt.use_cooperative_matrix = false;
    const auto graph = verifiedAsset(param, paramHash);
    const auto weights = verifiedAsset(bin, binHash);
    if (net.load_param(graph.c_str()) != 0 || net.load_model(weights.c_str()) != 0)
    {
        throw SmartCropError("smart_crop_model", std::string("cannot load Vulkan model: ") + param);
    }
    for (const auto *layer : net.layers())
    {
        // Do not let ncnn invisibly run an unsupported neural-network layer on the CPU.
        if (!layer || (layer->type != "Input" && !layer->support_vulkan))
        {
            throw SmartCropError("smart_crop_model", "Vulkan graph would use a host layer: " +
                                 (layer ? layer->type + " " + layer->name : std::string("missing layer")));
        }
    }
}

ncnn::Mat inputTensor(const cv::Mat &blob)
{
    require(blob.dims == 4 && blob.type() == CV_32FC1 && blob.size[0] == 1 && blob.size[1] == 3 && blob.isContinuous(),
            "invalid FP32 NCHW input for Vulkan smart crop");
    const int width = blob.size[3], height = blob.size[2];
    const std::size_t plane = static_cast<std::size_t>(width) * height;
    // The caller owns the OpenCV blob through the synchronous forward. Wrap it
    // only when ncnn's aligned channel stride matches the packed NCHW storage.
    ncnn::Mat view(width, height, 3, blob.data);
    if (view.cstep == plane)
    {
        return view;
    }
    ncnn::Mat input(width, height, 3);
    require(!input.empty(), "cannot allocate Vulkan input staging tensor");
    const std::size_t bytes = plane * sizeof(float);
    for (int i = 0; i < 3; ++i)
    {
        std::memcpy(input.channel(i).data, blob.ptr(0, i), bytes);
    }
    return input;
}

void checkOutput(const ncnn::Mat &output, const char *name, int width, int height)
{
    if (output.empty() || output.elemsize != sizeof(float) || output.elempack != 1 ||
        output.w != width || output.h != height || output.c != 1 || output.d != 1)
    {
        throw SmartCropError("smart_crop_model", "unexpected Vulkan output: " + std::string(name));
    }
    const cv::Mat view(height, width, CV_32FC1, output.data);
    require(cv::checkRange(view), "non-finite Vulkan output: " + std::string(name));
}

ncnn::Mat outputTensor(ncnn::Extractor &extractor, const char *name, int width, int height)
{
    ncnn::Mat output;
    require(extractor.extract(name, output) == 0, "cannot read Vulkan output: " + std::string(name));
    checkOutput(output, name, width, height);
    return output;
}

using FaceOutputs = std::array<ncnn::Mat, 9>;

FaceOutputs batchFaceOutputs(const ncnn::Net &net, const ncnn::Mat &input)
{
    const auto *device = net.vulkan_device();
    const auto reclaimBlob = [device](ncnn::VkAllocator *allocator)
    {
        device->reclaim_blob_allocator(allocator);
    };
    const auto reclaimStaging = [device](ncnn::VkAllocator *allocator)
    {
        device->reclaim_staging_allocator(allocator);
    };
    const std::unique_ptr<ncnn::VkAllocator, decltype(reclaimBlob)> blob(device->acquire_blob_allocator(), reclaimBlob);
    const std::unique_ptr<ncnn::VkAllocator, decltype(reclaimStaging)> staging(device->acquire_staging_allocator(), reclaimStaging);
    require(blob && staging, "cannot acquire YuNet Vulkan allocators");

    auto extractor = net.create_extractor();
    extractor.set_blob_vkallocator(blob.get());
    extractor.set_workspace_vkallocator(blob.get());
    extractor.set_staging_vkallocator(staging.get());
    require(extractor.input("in0", input) == 0, "cannot set Vulkan YuNet input");

    auto download = net.opt;
    download.blob_vkallocator = download.workspace_vkallocator = blob.get();
    download.staging_vkallocator = staging.get();
    download.use_packing_layout = false; // Keep the same FP32 host layout as Extractor::extract(Mat).
    FaceOutputs outputs;
    std::array<ncnn::VkMat, 9> deviceOutputs;
    ncnn::VkCompute commands(device);
    for (int i = 0; i < 3; ++i)
    {
        for (int type = 0; type < 3; ++type)
        {
            const auto index = type * 3 + i;
            const auto name = "out" + std::to_string(index);
            auto &output = deviceOutputs[index];
            require(extractor.extract(name.c_str(), output, commands) == 0 && !output.empty(),
                    "cannot record Vulkan output: " + name);
            commands.record_download(output, outputs[index], download);
        }
    }
    // Each host extraction otherwise submits and waits separately. Preserve
    // the dependency order but let the driver execute all nine outputs at once.
    require(commands.submit_and_wait() == 0, "cannot execute Vulkan YuNet output batch");
    return outputs;
}
}

struct SmartCropVulkan::Impl
{
    ncnn::Net saliency, face;
};

SmartCropVulkanRuntime::SmartCropVulkanRuntime()
{
    const std::lock_guard lock(vulkanRuntimeMutex);
    if (vulkanRuntimeUsers == 0 && ncnn::create_gpu_instance() != 0)
    {
        throw SmartCropError("smart_crop_vulkan_device", "cannot initialize ncnn Vulkan");
    }
    ++vulkanRuntimeUsers;
}

SmartCropVulkanRuntime::~SmartCropVulkanRuntime()
{
    const std::lock_guard lock(vulkanRuntimeMutex);
    if (--vulkanRuntimeUsers == 0)
    {
        // A Windows DLL exit handler can run after the display driver has shut down.
        ncnn::destroy_gpu_instance();
    }
}

SmartCropVulkan::SmartCropVulkan(int device, CropMode mode, int threads) : m_impl(std::make_unique<Impl>())
{
    (void)gpuInfo(device);
    // 两个网络顺序推理，复用同一份宿主线程预算，不改变 GPU 图和精度。
    m_impl->saliency.opt.num_threads = m_impl->face.opt.num_threads = int(cpuLimit(threads));
    initNet(m_impl->saliency, device, "saliency.param", kVulkanSaliencyParamHash, "saliency.bin", kVulkanSaliencyBinHash);
    if (mode == CropMode::SmartAnime)
    {
        initNet(m_impl->face, device, "anime.param", kVulkanAnimeParamHash, "anime.bin", kVulkanAnimeBinHash);
    }
    else
    {
        initNet(m_impl->face, device, "real.param", kVulkanRealParamHash, "real.bin", kVulkanRealBinHash);
    }
}

SmartCropVulkan::~SmartCropVulkan() = default;

int SmartCropVulkan::selectDevice(int requested, bool separateFromCuda)
{
    const int count = ncnn::get_gpu_count();
    if (count == 0)
    {
        throw SmartCropError("smart_crop_vulkan_device", "no compatible Vulkan GPU was enumerated");
    }
    // CUDA uses NVIDIA; vendor filtering keeps the second lane off the same physical adapter.
    const auto separateAdapter = [](int index)
    {
        const auto vendor = gpuInfo(index).vendor_id();
        return vendor == 0x1002 || vendor == 0x8086;
    };
    if (requested >= 0)
    {
        (void)gpuInfo(requested);
        if (!separateFromCuda || separateAdapter(requested))
        {
            return requested;
        }
    }
    else if (!separateFromCuda)
    {
        return ncnn::get_default_gpu_index();
    }
    else
    {
        for (int index = 0; index < count; ++index)
        {
            if (separateAdapter(index))
            {
                return index;
            }
        }
    }
    throw SmartCropError("smart_crop_vulkan_device", "CUDA + Vulkan requires a separate AMD or Intel Vulkan adapter");
}

cv::Mat SmartCropVulkan::foreground(const cv::Mat &blob) const
{
    auto extractor = m_impl->saliency.create_extractor();
    require(extractor.input("in0", inputTensor(blob)) == 0, "cannot set Vulkan foreground input");
    auto out = outputTensor(extractor, "out0", blob.size[3], blob.size[2]);
    const int sizes[] = {1, 1, out.h, out.w};
    return cv::Mat(4, sizes, CV_32FC1, out.data).clone();
}

cv::Mat SmartCropVulkan::animeDistances(const cv::Mat &blob, int anchors) const
{
    auto extractor = m_impl->face.create_extractor();
    require(extractor.input("in0", inputTensor(blob)) == 0, "cannot set Vulkan anime input");
    const auto out = outputTensor(extractor, "out0", anchors, 5);
    const int sizes[] = {1, 5, anchors};
    return cv::Mat(3, sizes, CV_32FC1, out.data).clone();
}

std::vector<cv::Rect2d> SmartCropVulkan::realBoxes(const cv::Mat &image) const
{
    constexpr int alignment = 32;
    const int width = (image.cols + alignment - 1) / alignment * alignment;
    const int height = (image.rows + alignment - 1) / alignment * alignment;
    cv::Mat padded;
    cv::copyMakeBorder(image, padded, 0, height - image.rows, 0, width - image.cols, cv::BORDER_CONSTANT, cv::Scalar());
    const auto blob = cv::dnn::blobFromImage(padded);
    const auto input = inputTensor(blob);
    // Keep the original lower-memory extraction for large standalone inputs.
    const bool batch = static_cast<std::int64_t>(width) * height <= 4ll * 1024 * 1024;
    FaceOutputs outputs;
    auto extractor = m_impl->face.create_extractor();
    if (batch)
    {
        outputs = batchFaceOutputs(m_impl->face, input);
    }
    else
    {
        require(extractor.input("in0", input) == 0, "cannot set Vulkan YuNet input");
    }
    const auto readOutput = [&](int index, int columns, int rows)
    {
        const auto name = "out" + std::to_string(index);
        if (!batch)
        {
            return outputTensor(extractor, name.c_str(), columns, rows);
        }
        checkOutput(outputs[index], name.c_str(), columns, rows);
        return std::move(outputs[index]);
    };

    // Mirror the locked OpenCV FaceDetectorYN's stride traversal, float box decoding and integer NMS.
    std::vector<cv::Rect2d> boxes;
    std::vector<float> scores;
    constexpr float scoreThreshold = 0.9f;
    for (int i = 0; i < 3; ++i)
    {
        const int stride = 8 << i, cols = width / stride, rows = height / stride;
        const auto cls = readOutput(i, 1, rows * cols);
        const auto obj = readOutput(3 + i, 1, rows * cols);
        const auto reg = readOutput(6 + i, 4, rows * cols);
        const float *clsValues = cls, *objValues = obj, *regValues = reg;
        for (int r = 0; r < rows; ++r)
        {
            for (int c = 0; c < cols; ++c)
            {
                const std::size_t index = static_cast<std::size_t>(r) * cols + c;
                const float score = std::sqrt(std::clamp(clsValues[index], 0.0f, 1.0f) * std::clamp(objValues[index], 0.0f, 1.0f));
                if (score < scoreThreshold)
                {
                    continue;
                }
                const float *v = regValues + index * 4;
                const float w = static_cast<float>(std::exp(static_cast<double>(v[2])) * stride);
                const float h = static_cast<float>(std::exp(static_cast<double>(v[3])) * stride);
                const float x = (c + v[0]) * stride - w / 2.0f;
                const float y = (r + v[1]) * stride - h / 2.0f;
                require(std::isfinite(x) && std::isfinite(y) && std::isfinite(w) && std::isfinite(h), "invalid Vulkan YuNet box");
                boxes.emplace_back(x, y, w, h);
                scores.push_back(score);
            }
        }
    }
    if (boxes.size() <= 1)
    {
        return boxes;
    }
    std::vector<cv::Rect> integerBoxes;
    for (const auto &box : boxes)
    {
        integerBoxes.emplace_back(static_cast<int>(box.x), static_cast<int>(box.y),
                                  static_cast<int>(box.width), static_cast<int>(box.height));
    }
    std::vector<int> keep;
    cv::dnn::NMSBoxes(integerBoxes, scores, scoreThreshold, 0.3f, keep, 1.0f, 300);
    std::vector<cv::Rect2d> result;
    for (const int index : keep)
    {
        result.push_back(boxes[index]);
    }
    return result;
}
}
