#include "../cuda4dnn/kernels/cutlass_convolution.hpp"
#include "../cuda4dnn/csl/error.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <type_traits>
#include <utility>
#include <cutlass/conv/conv2d_problem_size.h>
#include <cutlass/conv/device/implicit_gemm_convolution.h>
#include <cutlass/conv/kernel/default_conv2d_fprop.h>
#include <cutlass/gemm/device/gemm.h>
#include <cutlass/numeric_conversion.h>

namespace cv::dnn::cuda4dnn::kernels
{
namespace
{
using NHWC = cutlass::layout::TensorNHWC;
using RowMajor = cutlass::layout::RowMajor;
using mosaicraft::crop::ConvPrecision;
constexpr std::size_t cropWorkspaceBytes = 64u * 1024u * 1024u;

void traceKernel(ConvPrecision precision, const char *kind)
{
    if (mosaicraft::crop::precisionTraceEnabled())
    {
        std::fprintf(stderr, "smart-crop-kernel %s %s\n", mosaicraft::crop::precisionName(precision).data(), kind);
    }
}
// SIMT uses full-precision FP32 multiply-adds; do not use TF32 or reduced-precision accumulators.
template <cutlass::conv::IteratorAlgorithm Iterator>
using Kernel = typename cutlass::conv::kernel::DefaultConv2dFprop<
    float, NHWC, float, NHWC, float, NHWC, float, cutlass::arch::OpClassSimt, cutlass::arch::Sm50,
    cutlass::gemm::GemmShape<64, 64, 8>, cutlass::gemm::GemmShape<32, 32, 8>,
    cutlass::gemm::GemmShape<1, 1, 1>, cutlass::epilogue::thread::LinearCombination<float, 1>,
    cutlass::gemm::threadblock::GemmIdentityThreadblockSwizzle<>, 2,
    cutlass::arch::OpMultiplyAdd, Iterator>::Kernel;

template <class Op>
void launch(Op &operation, const typename Op::Arguments &args, cudaStream_t stream)
{
    const auto status = operation(args, nullptr, stream);
    if (status != cutlass::Status::kSuccess)
    {
        // The pinned launchers peek without consuming the original error. Also check sticky faults.
        CUDA4DNN_CHECK_CUDA(cudaGetLastError());
        const auto error = cudaStreamQuery(stream);
        if (error != cudaErrorNotReady)
        {
            CUDA4DNN_CHECK_CUDA(error);
        }
        CV_Error(Error::GpuApiCallError, cutlassGetStatusString(status));
    }
}

template <class Op>
bool implicitConv(const cutlass::conv::Conv2dProblemSize &shape, const cutlass::Tensor4DCoord &in,
                  const cutlass::Tensor4DCoord &weights, const cutlass::Tensor4DCoord &out,
                  const typename Op::ElementA *input, const typename Op::ElementB *filter,
                  float *output, cudaStream_t stream)
{
    const auto layout = NHWC::packed(out);
    // CUTLASS 2.x convolution's TensorRef is not const-qualified for the read-only A/B operands.
    const typename Op::Arguments args(shape, {const_cast<typename Op::ElementA *>(input), NHWC::packed(in)},
                                      {const_cast<typename Op::ElementB *>(filter), NHWC::packed(weights)},
                                      {output, layout}, {output, layout}, {1.f, 0.f});
    Op operation;
    if (operation.can_implement(args) != cutlass::Status::kSuccess)
    {
        return false; // Unhandled shape only; a launch failure must reach the session's recovery logic.
    }
    launch(operation, args, stream);
    return true;
}

template <class Element, class Arch, int Depth, int Stages>
struct TensorConv
{
    using Instruction = cutlass::gemm::GemmShape<16, 8, 8>;
    using Threadblock = cutlass::gemm::GemmShape<64, 64, Depth>;
    using Warp = cutlass::gemm::GemmShape<32, 32, Depth>;
    using Epilogue = cutlass::epilogue::thread::LinearCombination<float, 4>;
    using Swizzle = cutlass::gemm::threadblock::GemmIdentityThreadblockSwizzle<>;
    static constexpr int alignment = 16 / sizeof(Element);
    using ConvKernel = typename cutlass::conv::kernel::DefaultConv2dFprop<
        Element, NHWC, Element, NHWC, float, NHWC, float, cutlass::arch::OpClassTensorOp, Arch,
        Threadblock, Warp, Instruction, Epilogue, Swizzle, Stages, cutlass::arch::OpMultiplyAdd,
        cutlass::conv::IteratorAlgorithm::kOptimized, cutlass::conv::StrideSupport::kStrided,
        alignment, alignment>::Kernel;
    using Implicit = cutlass::conv::device::ImplicitGemmConvolution<ConvKernel>;
    using Pointwise = cutlass::gemm::device::Gemm<Element, RowMajor, Element, RowMajor, float, RowMajor, float,
        cutlass::arch::OpClassTensorOp, Arch, Threadblock, Warp, Instruction, Epilogue, Swizzle, Stages,
        alignment, alignment, false, cutlass::arch::OpMultiplyAdd>;
};

using Fp16Conv = TensorConv<cutlass::half_t, cutlass::arch::Sm75, 32, 2>;
using Tf32Conv = TensorConv<cutlass::tfloat32_t, cutlass::arch::Sm80, 16, 3>;

void clearOptionalCudaError(cudaError_t status)
{
    const auto last = cudaGetLastError();
    if (last != status)
    {
        CUDA4DNN_CHECK_CUDA(last);
    }
}

template <class KernelType, int MinimumSm>
bool tensorKernelAvailable(int device)
{
    static thread_local int previousDevice = -1;
    static thread_local bool available = false;
    if (previousDevice != device)
    {
        cudaFuncAttributes attributes{};
        const auto status = cudaFuncGetAttributes(&attributes, cutlass::Kernel<KernelType>);
        switch (status)
        {
        case cudaSuccess:
            // A lower PTX target can JIT on this GPU while lacking the MMA instructions.
            available = attributes.ptxVersion >= MinimumSm;
            break;
        case cudaErrorMemoryAllocation:
        case cudaErrorInvalidDeviceFunction:
        case cudaErrorNoKernelImageForDevice:
        case cudaErrorInvalidPtx:
        case cudaErrorUnsupportedPtxVersion:
        case cudaErrorJitCompilerNotFound:
            clearOptionalCudaError(status);
            available = false;
            break;
        default:
            CUDA4DNN_CHECK_CUDA(status);
        }
        previousDevice = device;
    }
    return available;
}

template <class T>
__global__ void convertCropTile(const float *src, T *dst, int width, int height, int srcStride)
{
    const auto i = std::size_t(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i < std::size_t(width) * height)
    {
        dst[i] = cutlass::NumericConverter<T, float>{}(src[(i / width) * srcStride + i % width]);
    }
}

template <class T>
void convertCrop(const float *src, T *dst, int width, int height, int stride, cudaStream_t stream)
{
    constexpr int threads = 256;
    const auto blocks = (std::size_t(width) * height + threads - 1) / threads;
    convertCropTile<<<static_cast<unsigned>(blocks), threads, 0, stream>>>(src, dst, width, height, stride);
    CUDA4DNN_CHECK_CUDA(cudaGetLastError());
}

ConvPrecision currentPrecision(int device)
{
    static const auto requested = mosaicraft::crop::requestedPrecision();
    static thread_local int previousDevice = -1;
    static thread_local ConvPrecision precision = ConvPrecision::Fp32;
    if (requested != ConvPrecision::Fp32 && previousDevice != device)
    {
        cudaDeviceProp properties{};
        CUDA4DNN_CHECK_CUDA(cudaGetDeviceProperties(&properties, device));
        precision = mosaicraft::crop::devicePrecision(requested, properties.major, properties.minor, properties.name);
        previousDevice = device;
    }
    return precision;
}

template <class Conv>
CropConvWeights convertWeights(ConvPrecision precision, const CropConv2d &shape, bool pointwise,
                               int device, const float *input, cudaStream_t stream)
{
    using Element = typename Conv::Implicit::ElementA;
    constexpr int minimumSm = Conv::Implicit::ArchTag::kMinComputeCapability;
    if (pointwise ? !tensorKernelAvailable<typename Conv::Pointwise::GemmKernel, minimumSm>(device)
                  : !tensorKernelAvailable<typename Conv::Implicit::UnderlyingKernel, minimumSm>(device))
    {
        return {};
    }
    const int row = shape.inC * shape.kernel * shape.kernel;
    const auto size = std::size_t(row) * shape.outC * sizeof(Element);
    void *storage = nullptr;
    const auto status = cudaMalloc(&storage, size);
    if (status == cudaErrorMemoryAllocation)
    {
        // The original weight tensor is already available on the same device.
        clearOptionalCudaError(status);
        return {};
    }
    CUDA4DNN_CHECK_CUDA(status);
    std::shared_ptr<void> owner(storage, [](void *pointer) { cudaFree(pointer); });
    convertCrop(input, static_cast<Element *>(storage), row, shape.outC, row, stream);
    return {precision, std::move(owner)};
}

template <bool Depthwise>
__global__ void directConv(CropConv2d s, const float *input, const float *filter, float *output, int count)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= count)
    {
        return;
    }
    const int x = i % s.outW, y = i / s.outW % s.outH;
    const int k = i / (s.outW * s.outH) % s.outC;
    const int n = i / (s.outW * s.outH * s.outC);
    const int channels = Depthwise ? 1 : s.inC;
    const int firstChannel = Depthwise ? k : 0;
    const int baseY = y * s.strideY - s.top, baseX = x * s.strideX - s.left;
    float sum = 0.f;
    for (int r = 0; r < s.kernel; ++r)
    {
        const int sy = baseY + r * s.dilationY;
        if (sy < 0 || sy >= s.inH)
        {
            continue;
        }
        for (int t = 0; t < s.kernel; ++t)
        {
            const int sx = baseX + t * s.dilationX;
            if (sx < 0 || sx >= s.inW)
            {
                continue;
            }
            const auto *w = filter + ((k * s.kernel + r) * s.kernel + t) * channels;
            for (int c = 0; c < channels; ++c)
            {
                const int offset = ((n * s.inC + firstChannel + c) * s.inH + sy) * s.inW + sx;
                sum = fmaf(input[offset], w[c], sum);
            }
        }
    }
    output[i] = sum;
}

template <class TensorOp = void, class T>
bool implicitCropConv(const CropConv2d &s, const T *input, const T *filter, float *output, cudaStream_t stream)
{
    const cutlass::Tensor4DCoord in(s.batches, s.inH, s.inW, s.inC);
    const cutlass::Tensor4DCoord weights(s.outC, s.kernel, s.kernel, s.inC);
    const cutlass::Tensor4DCoord out(s.batches, s.outH, s.outW, s.outC);
    const cutlass::conv::Conv2dProblemSize shape(in, weights, {s.top, s.bottom, s.left, s.right},
                                                {s.strideY, s.strideX}, {s.dilationY, s.dilationX}, out);
    if constexpr (!std::is_void_v<TensorOp>)
    {
        return implicitConv<TensorOp>(shape, in, weights, out, input, filter, output, stream);
    }
    else
    {
        using Optimized = cutlass::conv::device::ImplicitGemmConvolution<Kernel<cutlass::conv::IteratorAlgorithm::kOptimized>>;
        using Analytic = cutlass::conv::device::ImplicitGemmConvolution<Kernel<cutlass::conv::IteratorAlgorithm::kAnalytic>>;
        // Use the precomputed iterator for the common case and keep analytic dilation on the same stream.
        return (s.dilationY == 1 && s.dilationX == 1 &&
                implicitConv<Optimized>(shape, in, weights, out, input, filter, output, stream)) ||
               implicitConv<Analytic>(shape, in, weights, out, input, filter, output, stream);
    }
}

constexpr int transposeWidth = 32, transposeWarpRows = 8;

// Both passes coalesce global reads and writes; the extra column avoids shared-memory bank conflicts.
template <class T>
__global__ void transposeCropTile(const float *src, T *dst, int width, int height, int srcStride, int dstStride)
{
    __shared__ float values[transposeWidth][transposeWidth + 1];
    const int x = blockIdx.x * transposeWidth + threadIdx.x;
    const int y = blockIdx.y * transposeWidth + threadIdx.y;
    for (int row = 0; row < transposeWidth; row += transposeWarpRows)
    {
        if (x < width && y + row < height)
        {
            values[threadIdx.y + row][threadIdx.x] = src[(y + row) * srcStride + x];
        }
    }
    __syncthreads();
    const int outX = blockIdx.y * transposeWidth + threadIdx.x;
    const int outY = blockIdx.x * transposeWidth + threadIdx.y;
    for (int row = 0; row < transposeWidth; row += transposeWarpRows)
    {
        if (outX < height && outY + row < width)
        {
            dst[(outY + row) * dstStride + outX] = cutlass::NumericConverter<T, float>{}(values[threadIdx.x][threadIdx.y + row]);
        }
    }
}

template <class T>
void transposeCrop(const float *src, T *dst, int width, int height, int srcStride, int dstStride,
                   cudaStream_t stream)
{
    // A wide image after transposition can exceed grid.y's limit.
    const int xTiles = (width - 1) / transposeWidth + 1;
    const int yTiles = (height - 1) / transposeWidth + 1;
    const auto block = dim3(transposeWidth, transposeWarpRows);
    for (int y = 0; y < yTiles;)
    {
        const int rows = std::min(yTiles - y, 65535);
        const int offset = y * transposeWidth;
        const int tileHeight = yTiles - y == rows ? height - offset : rows * transposeWidth;
        transposeCropTile<<<dim3(xTiles, rows), block, 0, stream>>>(
            src + std::size_t(offset) * srcStride, dst + offset, width, tileHeight, srcStride, dstStride);
        CUDA4DNN_CHECK_CUDA(cudaGetLastError());
        y += rows;
    }
}
template <class TensorOp = void, class T>
bool tiledCropConv(const CropConv2d &s, const CropConvScratch &scratch, const float *input,
                   const T *filter, float *output, T *inputTile, float *outputTile, cudaStream_t stream)
{
    const int inPlane = s.inH * s.inW, outPlane = s.outH * s.outW;
    const std::int64_t receptive = 1 + std::int64_t(s.kernel - 1) * s.dilationY;
    for (int n = 0; n < s.batches; ++n)
    {
        const auto *src = input + n * s.inC * inPlane;
        auto *dst = output + n * s.outC * outPlane;
        for (int y = 0; y < s.outH;)
        {
            auto tile = s;
            tile.batches = 1;
            tile.outH = std::min(scratch.outputRows, s.outH - y);
            const std::int64_t first = std::int64_t(y) * s.strideY - s.top;
            const std::int64_t end = first + std::int64_t(tile.outH - 1) * s.strideY + receptive;
            const auto begin = std::max<std::int64_t>(0, first);
            const auto limit = std::min<std::int64_t>(s.inH, end);
            if (begin >= limit)
            {
                return false;
            }
            // Keep the original receptive fields, including dilation and only the padding beyond the image.
            tile.inH = static_cast<int>(limit - begin);
            tile.top = static_cast<int>(begin - first);
            tile.bottom = static_cast<int>(end - limit);
            const int inPixels = tile.inH * s.inW, outPixels = tile.outH * s.outW;
            transposeCrop(src + begin * s.inW, inputTile, inPixels, s.inC, inPlane, s.inC, stream);
            if (!implicitCropConv<TensorOp>(tile, inputTile, filter, outputTile, stream))
            {
                return false;
            }
            transposeCrop(outputTile, dst + y * s.outW, s.outC, outPixels, s.outC, outPlane, stream);
            y += tile.outH;
        }
    }
    return true;
}

// Identity swizzle maps N tiles to grid.y. DFL packs four distances per anchor.
template <class Gemm>
constexpr int maxPointwiseColumns = 65535 * Gemm::ThreadblockShape::kN;

template <class Gemm>
bool tiledPointwiseConv(const CropConv2d &s, const float *input, const void *filter,
                        float *output, void *workspace, std::size_t workspaceBytes, cudaStream_t stream)
{
    using Element = typename Gemm::ElementA;
    const int hw = s.outH * s.outW;
    const auto columns = std::min<std::size_t>(std::min(hw, maxPointwiseColumns<Gemm>),
                                               workspaceBytes / (sizeof(Element) * s.inC));
    const auto batch = static_cast<int>(columns / 8 * 8);
    // Keep the packed input and FP32 output row strides aligned for every strip.
    if (!batch || hw % 8)
    {
        return false;
    }
    auto *converted = static_cast<Element *>(workspace);
    for (int n = 0; n < s.batches; ++n)
    {
        for (int x = 0; x < hw;)
        {
            const int width = std::min(batch, hw - x);
            const auto *source = input + std::size_t(n) * s.inC * hw + x;
            auto *dest = output + std::size_t(n) * s.outC * hw + x;
            const typename Gemm::Arguments args({s.outC, width, s.inC},
                {static_cast<const Element *>(filter), s.inC}, {converted, width}, {dest, hw}, {dest, hw}, {1.f, 0.f});
            Gemm operation;
            if (operation.can_implement(args) != cutlass::Status::kSuccess)
            {
                return false;
            }
            convertCrop(source, converted, width, s.inC, hw, stream);
            launch(operation, args, stream);
            x += width;
        }
    }
    return true;
}
}

CropConvWeights prepare_crop_conv_weights(const CropConv2d &s, bool pointwise, const float *weights,
                                          cudaStream_t stream)
{
    if (mosaicraft::crop::requestedPrecision() == ConvPrecision::Fp32 || s.groups != 1 || s.inC % 8 || s.outC % 8 ||
        (!pointwise && (s.kernel != 3 || s.dilationY != 1 || s.dilationX != 1)))
    {
        return {};
    }
    int device = -1;
    CUDA4DNN_CHECK_CUDA(cudaGetDevice(&device));
    const auto precision = currentPrecision(device);
    switch (precision)
    {
    case ConvPrecision::Fp16:
        return convertWeights<Fp16Conv>(precision, s, pointwise, device, weights, stream);
    case ConvPrecision::Tf32:
        return convertWeights<Tf32Conv>(precision, s, pointwise, device, weights, stream);
    case ConvPrecision::Fp32:
        return {};
    }
    return {};
}

CropConvScratch crop_conv_scratch(const CropConv2d &s)
{
    // Bound each graph's layout workspace independently of the source image resolution.
    constexpr auto maxElements = (cropWorkspaceBytes - 2 * 256) / sizeof(float);
    const std::size_t inRow = std::size_t(s.inW) * s.inC;
    const std::size_t outRow = std::size_t(s.outW) * s.outC;
    const std::size_t receptive = 1u + std::size_t(s.kernel - 1) * s.dilationY;
    const auto forRows = [&](int rows)
    {
        const auto needed = std::size_t(rows - 1) * s.strideY + receptive;
        return CropConvScratch{rows, std::min(std::size_t(s.inH), needed) * inRow, rows * outRow};
    };
    if (const auto full = forRows(s.outH); full.inputElements + full.outputElements <= maxElements)
    {
        return full;
    }
    const auto first = forRows(1);
    const auto firstSize = first.inputElements + first.outputElements;
    if (firstSize > maxElements)
    {
        return {}; // One full-width receptive field exceeds the budget; use the direct kernel.
    }
    const auto extraRows = (maxElements - firstSize) / (inRow * s.strideY + outRow);
    return forRows(1 + static_cast<int>(extraRows));
}

bool cutlass_crop_conv(const CropConv2d &s, const CropConvScratch &scratch, const float *input,
                       const float *filter, float *output, float *inputTile, float *outputTile,
                       const CropConvWeights &weights, cudaStream_t stream)
{
    if (weights.precision == ConvPrecision::Fp16 &&
        tiledCropConv<Fp16Conv::Implicit>(s, scratch, input, static_cast<const cutlass::half_t *>(weights.converted.get()),
                                         output, reinterpret_cast<cutlass::half_t *>(inputTile), outputTile, stream))
    {
        traceKernel(ConvPrecision::Fp16, "3x3");
        return true;
    }
    if (weights.precision == ConvPrecision::Tf32 &&
        tiledCropConv<Tf32Conv::Implicit>(s, scratch, input, static_cast<const cutlass::tfloat32_t *>(weights.converted.get()),
                                         output, reinterpret_cast<cutlass::tfloat32_t *>(inputTile), outputTile, stream))
    {
        traceKernel(ConvPrecision::Tf32, "3x3");
        return true;
    }
    if (!tiledCropConv(s, scratch, input, filter, output, inputTile, outputTile, stream))
    {
        return false;
    }
    traceKernel(ConvPrecision::Fp32, "3x3");
    return true;
}

bool pointwise_crop_conv(const CropConv2d &s, const float *input, const float *filter, float *output,
                         void *workspace, std::size_t workspaceBytes, const CropConvWeights &weights, cudaStream_t stream)
{
    // Reuse the graph's existing workspace so this optional path cannot trigger a larger graph allocation.
    if (weights.precision == ConvPrecision::Fp16 &&
        tiledPointwiseConv<Fp16Conv::Pointwise>(s, input, weights.converted.get(), output, workspace,
                                               std::min(workspaceBytes, cropWorkspaceBytes), stream))
    {
        traceKernel(ConvPrecision::Fp16, "1x1");
        return true;
    }
    if (weights.precision == ConvPrecision::Tf32 &&
        tiledPointwiseConv<Tf32Conv::Pointwise>(s, input, weights.converted.get(), output, workspace,
                                               std::min(workspaceBytes, cropWorkspaceBytes), stream))
    {
        traceKernel(ConvPrecision::Tf32, "1x1");
        return true;
    }
    // Stride-one, unpadded 1x1 implicit GEMM needs no gather or layout conversions.
    using Gemm = cutlass::gemm::device::Gemm<float, RowMajor, float, RowMajor, float, RowMajor, float,
        cutlass::arch::OpClassSimt, cutlass::arch::Sm50,
        cutlass::gemm::GemmShape<32, 128, 8>, cutlass::gemm::GemmShape<16, 64, 8>>;
    const int hw = s.outH * s.outW;
    for (int n = 0; n < s.batches; ++n)
    {
        for (int x = 0; x < hw;)
        {
            // Narrow the problem, not the NCHW channel stride. No extra scratch or precision change.
            const int width = std::min(hw - x, maxPointwiseColumns<Gemm>);
            const auto *source = input + std::size_t(n) * s.inC * hw + x;
            auto *dest = output + std::size_t(n) * s.outC * hw + x;
            const Gemm::Arguments args({s.outC, width, s.inC}, {filter, s.inC},
                                       {source, hw}, {dest, hw}, {dest, hw}, {1.f, 0.f});
            Gemm operation;
            if (operation.can_implement(args) != cutlass::Status::kSuccess)
            {
                return false;
            }
            launch(operation, args, stream);
            x += width;
        }
    }
    traceKernel(ConvPrecision::Fp32, "1x1");
    return true;
}

void direct_crop_conv(const CropConv2d &s, const float *input, const float *filter, float *output,
                      cudaStream_t stream)
{
    const int count = s.batches * s.outC * s.outH * s.outW;
    constexpr int threads = 256;
    const int blocks = (count - 1) / threads + 1;
    if (s.groups != 1)
    {
        directConv<true><<<blocks, threads, 0, stream>>>(s, input, filter, output, count);
    }
    else
    {
        directConv<false><<<blocks, threads, 0, stream>>>(s, input, filter, output, count);
    }
    CUDA4DNN_CHECK_CUDA(cudaGetLastError());
    traceKernel(ConvPrecision::Fp32, "direct");
}
}
