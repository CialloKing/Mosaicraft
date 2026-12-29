#include "compute/cuda/CudaPreflight.cuh"
#include "FeatureExtractorCuda.h"

#include "compute/cuda/DeviceBuffer.cuh"
#include "compute/cuda/TemplateFeatureSizes.h"
#include "core/features/FeatureExtractor.h"
#include "core/features/FeatureUtils.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"
#include <cuda_runtime.h>
#include <opencv2/imgproc.hpp>

#include "TileCanny.cuh"
#include "TileResize.cuh"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>
#include <type_traits>

namespace mosaicraft
{
namespace cuda
{

namespace
{
bool probeTargetKernels(int width, int height, bool canny);
} // namespace

struct FeaturePipeline
{
    FeaturePipelineConfig config;
    PinnedBuffer input, download;
    DeviceBuffer<uint8_t> target, images, tiny;
    DeviceBuffer<int> canny;
    int cannyRows = 0;
    int stripeRows = 0, loadedStripe = -1, firstTile = 0;
    DeviceBuffer<float> grid, lbp;
    DeviceBuffer<double> lab, bright, contrast, edge;
    std::shared_ptr<DeviceFeatureState> state = std::make_shared<DeviceFeatureState>();
    std::unique_ptr<WorkerPool> workers;
    TransferStream transfer;
};

struct FeatureWorkspace::Impl
{
    DeviceBuffer<uint8_t> images, tiny;
    DeviceBuffer<float> grid, lbp;
    DeviceBuffer<double> lab, bright, contrast, edge;
    std::vector<uint8_t> h_images, h_tiny;
    std::vector<float> h_grid, h_lbp;
    std::vector<double> h_lab, h_bright, h_contrast, h_edge;
    WorkerPool *fallbackWorkers = nullptr;
    std::unique_ptr<WorkerPool> cpuWorkers;
    std::unique_ptr<FeaturePipeline> pipeline;
};
FeatureWorkspace::FeatureWorkspace(WorkerPool *fallbackWorkers) : buffers(std::make_unique<Impl>())
{
    buffers->fallbackWorkers = fallbackWorkers;
}
FeatureWorkspace::~FeatureWorkspace() = default;

bool FeatureWorkspace::preparePipeline(const FeaturePipelineConfig &config, GpuTimings *timings)
{
    resetPipeline();
    if (!hasTemplateFeatures(config.width, config.height) || config.maxTiles <= 0 || config.maxTiles > 1024)
    {
        throw std::invalid_argument("invalid CUDA feature pipeline dimensions");
    }
    PhaseTimer timer(timings ? &timings->allocationMs : nullptr);
    const size_t rows = config.maxTiles, chunk = std::min<size_t>(rows, 256);
    const size_t pixels = chunk * config.width * config.height * 3;
    const size_t download = chunk * (3 * sizeof(double) + 192 * sizeof(float) +
                                     (config.downloadTiny ? 256 : 0) +
                                     (config.downloadLbp ? 256 * sizeof(float) : 0));
    const size_t resident = rows * (448 * sizeof(float) + 256);
    size_t freeBytes = 0, totalBytes = 0;
    requireCuda(cudaMemGetInfo(&freeBytes, &totalBytes));
    if (pixels + download > config.hostBudget || resident > config.deviceBudget ||
        pixels + resident + chunk * 6 * sizeof(double) > freeBytes / 2)
    {
        return false;
    }
    try
    {
        auto p = std::make_unique<FeaturePipeline>();
        p->config = config;
        if (!optionalCudaAllocation(p->input.allocate(pixels)) ||
            config.testFault == PipelineFault::PinnedAllocation ||
            !optionalCudaAllocation(p->download.allocate(download)) ||
            !optionalCudaAllocation(p->images.allocate(pixels)) ||
            config.testFault == PipelineFault::DeviceAllocation ||
            !optionalCudaAllocation(p->grid.allocate(rows * 192 * sizeof(float))) ||
            !optionalCudaAllocation(p->tiny.allocate(rows * 256)) ||
            !optionalCudaAllocation(p->lbp.allocate(rows * 256 * sizeof(float))) ||
            !optionalCudaAllocation(p->lab.allocate(chunk * 3 * sizeof(double))) ||
            !optionalCudaAllocation(p->bright.allocate(chunk * sizeof(double))) ||
            !optionalCudaAllocation(p->contrast.allocate(chunk * sizeof(double))) ||
            !optionalCudaAllocation(p->edge.allocate(chunk * sizeof(double))) || !p->transfer.create())
        {
            return false;
        }
        if (config.target && config.tileW > 0 && config.tileH > 0 && config.cols > 0 && config.rows > 0 &&
            config.cols % config.tileW == 0 && config.rows % config.tileH == 0 &&
            config.targetStep >= size_t(config.cols) * 3 && probeTargetKernels(config.width, config.height, config.deviceCanny))
        {
            const size_t used = pixels + resident + chunk * 6 * sizeof(double);
            const size_t ceiling = std::min(config.deviceBudget, freeBytes / 2);
            const size_t row = size_t(config.cols) * 3 * config.tileH;
            const auto stripes = std::min(size_t(config.rows / config.tileH), (ceiling > used ? ceiling - used : 0) / row);
            if (stripes && optionalCudaAllocation(p->target.allocate(stripes * row)))
            {
                p->stripeRows = static_cast<int>(stripes);
                const size_t plane = size_t(config.width) * config.height * 4 * sizeof(int);
                const auto slots = std::min<size_t>({chunk, 16, (ceiling - used - stripes * row) / plane});
                if (config.deviceCanny && slots && optionalCudaAllocation(p->canny.allocate(slots * plane)))
                {
                    p->cannyRows = static_cast<int>(slots);
                    p->input.reset();
                }
            }
        }
        if (!p->cannyRows && !config.sharedWorkers)
        {
            p->workers = std::make_unique<WorkerPool>(config.workers);
        }
        p->state->grid = p->grid.get();
        p->state->lbp = p->lbp.get();
        p->state->tiny = p->tiny.get();
        p->state->bytes = resident;
        buffers->pipeline = std::move(p);
        if (timings)
        {
            timings->pinnedBytes = pinnedBytes();
            timings->residentBytes = residentBytes();
            timings->pixelBytes = pixels;
        }
        return true;
    }
    catch (const std::bad_alloc &)
    {
        return false;
    }
}

void FeatureWorkspace::resetPipeline()
{
    buffers->pipeline.reset();
}

uint8_t *FeatureWorkspace::pipelineInput()
{
    return buffers->pipeline ? buffers->pipeline->input.get() : nullptr;
}

size_t FeatureWorkspace::pinnedBytes() const
{
    const auto *p = buffers->pipeline.get();
    return p ? p->input.capacityBytes() + p->download.capacityBytes() : 0;
}

size_t FeatureWorkspace::residentBytes() const
{
    const auto *p = buffers->pipeline.get();
    if (!p)
    {
        return 0;
    }
    // 原图路径的评分工作区和像素、Canny 暂存同时存活，必须从同一显存上限扣除。
    const size_t scratch = p->stripeRows ? p->images.capacityBytes() + p->lab.capacityBytes() +
        p->bright.capacityBytes() + p->contrast.capacityBytes() + p->edge.capacityBytes() : 0;
    return p->state->bytes + p->target.capacityBytes() + p->canny.capacityBytes() + scratch;
}

bool FeatureWorkspace::needsHostPixels() const
{
    return !buffers->pipeline || !buffers->pipeline->cannyRows;
}

int FeatureWorkspace::pieceSize(int tile, int requested) const
{
    const auto *p = buffers->pipeline.get();
    if (!p || !p->stripeRows)
    {
        return requested;
    }
    const int64_t span = int64_t(p->stripeRows) * (p->config.cols / p->config.tileW);
    return static_cast<int>(std::min<int64_t>(requested, span - tile % span));
}

void FeatureWorkspace::beginBatch(int count, int firstTile)
{
    auto *p = buffers->pipeline.get();
    if (!p || firstTile < 0 || count <= 0 || count > p->config.maxTiles || (p->stripeRows &&
        int64_t(firstTile) + count > int64_t(p->config.cols / p->config.tileW) * (p->config.rows / p->config.tileH)))
    {
        throw std::invalid_argument("invalid CUDA feature batch");
    }
    p->firstTile = firstTile;
    ++p->state->generation;
    p->state->count = count;
    p->state->ready = 0;
}

DeviceFeatureView FeatureWorkspace::deviceView(int first, int count) const
{
    const auto *p = buffers->pipeline.get();
    if (!p || first < 0 || count <= 0 || first > p->state->ready || count > p->state->ready - first)
    {
        throw std::invalid_argument("CUDA device features are not ready");
    }
    return {p->state, p->state->generation, first, count};
}

// ============================================================
// GPU 常量：归一化图尺寸 — 模板化以支持常见分辨率
// ============================================================
template <int W, int H> struct GpuParams
{
    static constexpr int IMG_W = W;
    static constexpr int IMG_H = H;
    static constexpr int IMG_PIX = W * H;
    static constexpr int GRID_CW = (W + 7) / 8;
    static constexpr int GRID_CH = (H + 7) / 8;
    static constexpr int GRID_CELLS = 64;
    static constexpr int TINY_SX = W / 16; // TinyImage 采样步长 X
    static constexpr int TINY_SY = H / 16; // TinyImage 采样步长 Y
};
static constexpr int LBP_BINS = 256;

// ============================================================
// 工具：RGB→LAB（GPU device function）
// ============================================================
__device__ void rgb2lab(float r, float g, float b, float &l, float &a, float &bb)
{
    // sRGB → XYZ
    float varR = r / 255.0f, varG = g / 255.0f, varB = b / 255.0f;
    varR = (varR > 0.04045f) ? powf((varR + 0.055f) / 1.055f, 2.4f) : varR / 12.92f;
    varG = (varG > 0.04045f) ? powf((varG + 0.055f) / 1.055f, 2.4f) : varG / 12.92f;
    varB = (varB > 0.04045f) ? powf((varB + 0.055f) / 1.055f, 2.4f) : varB / 12.92f;
    varR *= 100.0f;
    varG *= 100.0f;
    varB *= 100.0f;

    float x = varR * 0.4124f + varG * 0.3576f + varB * 0.1805f;
    float y = varR * 0.2126f + varG * 0.7152f + varB * 0.0722f;
    float z = varR * 0.0193f + varG * 0.1192f + varB * 0.9505f;

    float refX = 95.047f, refY = 100.0f, refZ = 108.883f;
    float vx = x / refX, vy = y / refY, vz = z / refZ;
    vx = (vx > 0.008856f) ? powf(vx, 1.0f / 3.0f) : (7.787f * vx + 16.0f / 116.0f);
    vy = (vy > 0.008856f) ? powf(vy, 1.0f / 3.0f) : (7.787f * vy + 16.0f / 116.0f);
    vz = (vz > 0.008856f) ? powf(vz, 1.0f / 3.0f) : (7.787f * vz + 16.0f / 116.0f);

    l = (116.0f * vy - 16.0f) * 2.55f; // OpenCV scale
    a = 500.0f * (vx - vy) + 128.0f;
    bb = 200.0f * (vy - vz) + 128.0f;
}

__device__ float rgb2gray(float r, float g, float b)
{
    return 0.299f * r + 0.587f * g + 0.114f * b;
}

// ============================================================
// 主 kernel：模板化，每个 block 处理一张图片
// 模板参数 W, H = 图像宽高
// ============================================================
// 保留旧尺寸的启动形状；宽图让每个线程处理多列，不顶到单块线程上限。
template <int W>
static constexpr int featureBlockThreads = W <= 960 ? W : 256;

template <int W, int H, bool Ordered = false>
__global__ void featureKernel(const uint8_t *__restrict__ d_images, float *__restrict__ d_grid,
                              uint8_t *__restrict__ d_tiny, float *__restrict__ d_lbp, double *__restrict__ d_avgLAB,
                              double *__restrict__ d_brightness, double *__restrict__ d_contrast,
                              double *__restrict__ d_edgeDensity, int batchSize)
{
    constexpr int IMG_W = W;
    constexpr int IMG_H = H;
    constexpr int IMG_PIX = W * H;
    constexpr int GRID_CW = (W + 7) / 8;
    constexpr int GRID_CH = (H + 7) / 8;
    constexpr int GRID_CELLS = 64;
    constexpr int TINY_SX = W / 16;
    constexpr int TINY_SY = H / 16;
    constexpr int blockThreads = featureBlockThreads<W>;
    static_assert(W % blockThreads == 0, "feature blocks must cover whole column groups");
    static_assert(!Ordered || blockThreads == W, "ordered grid requires one thread per column");

    int imgIdx = blockIdx.x;
    if (imgIdx >= batchSize)
    {
        return;
    }

    int tx = threadIdx.x;
    // 大尺寸的原始批次可能跨越 2 GiB，偏移需在指针宽度下计算。
    const uint8_t *img = d_images + static_cast<size_t>(imgIdx) * IMG_PIX * 3;

    __shared__ float s_gridLab[GRID_CELLS * 3];
    __shared__ float s_grayAcc;
    __shared__ float s_graySqAcc;
    __shared__ int s_edgeCount;
    __shared__ uint32_t s_lbpHist[LBP_BINS];

    // 跨步清零全部 192 个 Grid cell LAB 累加器（block 可能少于 192 线程）
    for (int i = tx; i < GRID_CELLS * 3; i += blockDim.x)
    {
        s_gridLab[i] = 0.0f;
    }
    if (tx == 0)
    {
        s_grayAcc = 0;
        s_graySqAcc = 0;
        s_edgeCount = 0;
    }
    // 跨步清零全部256个LBP bin（block可能少于256线程）
    for (int i = tx; i < LBP_BINS; i += blockDim.x)
    {
        s_lbpHist[i] = 0;
    }
    __syncthreads();

    __shared__ float3 columns[Ordered ? W : 1];
    float localGrayAcc = 0, localGraySq = 0;
    int localEdge = 0;

    for (int first = 0; first < IMG_W; first += blockThreads)
    {
        const int x = first + tx;
        float colL = 0, colA = 0, colB = 0;
        for (int y = 0; y < IMG_H; ++y)
        {
            int idx = (y * IMG_W + x) * 3;
            float b = img[idx];
            float g = img[idx + 1];
            float r = img[idx + 2];

            float lv, av, bv;
            rgb2lab(r, g, b, lv, av, bv);

            if constexpr (Ordered)
            {
                // One writer per column, then one per cell: the sum cannot depend on warp arrival order.
                colL += lv;
                colA += av;
                colB += bv;
                if ((y + 1) % GRID_CH == 0 || y + 1 == H)
                {
                    columns[x] = make_float3(colL, colA, colB);
                    __syncthreads();
                    if (tx < 8)
                    {
                        float3 sum = make_float3(0, 0, 0);
                        for (int i = tx * GRID_CW; i < min((tx + 1) * GRID_CW, W); ++i)
                        {
                            sum.x += columns[i].x;
                            sum.y += columns[i].y;
                            sum.z += columns[i].z;
                        }
                        const int c = (y / GRID_CH * 8 + tx) * 3;
                        s_gridLab[c] = sum.x;
                        s_gridLab[c + 1] = sum.y;
                        s_gridLab[c + 2] = sum.z;
                    }
                    __syncthreads();
                    colL = colA = colB = 0;
                }
            }
            else
            {
                int cellX = x / GRID_CW;
                int cellY = y / GRID_CH;
                if (cellX >= 8)
                {
                    cellX = 7;
                }
                if (cellY >= 8)
                {
                    cellY = 7;
                }
                int cellIdx = cellY * 8 + cellX;
                atomicAdd(&s_gridLab[cellIdx * 3 + 0], lv);
                atomicAdd(&s_gridLab[cellIdx * 3 + 1], av);
                atomicAdd(&s_gridLab[cellIdx * 3 + 2], bv);
            }

            float gray = rgb2gray(r, g, b);
            localGrayAcc += gray;
            localGraySq += gray * gray;

            if (x > 0 && y > 0)
            {
                float center = gray;
                float right = rgb2gray(img[(y * IMG_W + x - 1) * 3 + 2], img[(y * IMG_W + x - 1) * 3 + 1],
                                       img[(y * IMG_W + x - 1) * 3]);
                float down = rgb2gray(img[((y - 1) * IMG_W + x) * 3 + 2], img[((y - 1) * IMG_W + x) * 3 + 1],
                                      img[((y - 1) * IMG_W + x) * 3]);
                float grad = fabsf(center - right) + fabsf(center - down);
                if (grad > 30.0f)
                {
                    localEdge++;
                }
            }

            if (x > 0 && x < IMG_W - 1 && y > 0 && y < IMG_H - 1)
            {
                uint8_t code = 0;
                float c = rgb2gray(img[((y)*IMG_W + x) * 3 + 2], img[((y)*IMG_W + x) * 3 + 1], img[((y)*IMG_W + x) * 3]);
                auto gv = [&](int dy, int dx)
                {
                    float v = rgb2gray(img[((y + dy) * IMG_W + (x + dx)) * 3 + 2],
                                       img[((y + dy) * IMG_W + (x + dx)) * 3 + 1], img[((y + dy) * IMG_W + (x + dx)) * 3]);
                    return v >= c ? 1.0f : 0.0f;
                };
                if (gv(-1, -1))
                {
                    code |= 1;
                }
                if (gv(-1, 0))
                {
                    code |= 2;
                }
                if (gv(-1, 1))
                {
                    code |= 4;
                }
                if (gv(0, 1))
                {
                    code |= 8;
                }
                if (gv(1, 1))
                {
                    code |= 16;
                }
                if (gv(1, 0))
                {
                    code |= 32;
                }
                if (gv(1, -1))
                {
                    code |= 64;
                }
                if (gv(0, -1))
                {
                    code |= 128;
                }
                atomicAdd(&s_lbpHist[code], 1u);
            }
        }
    }

    atomicAdd(&s_grayAcc, localGrayAcc);
    atomicAdd(&s_graySqAcc, localGraySq);
    atomicAdd(&s_edgeCount, localEdge);
    __syncthreads();

    if (tx == 0)
    {
        float nPix = IMG_PIX;
        float grayMean = s_grayAcc / nPix;
        float grayVar = s_graySqAcc / nPix - grayMean * grayMean;

        d_brightness[imgIdx] = grayMean;
        d_contrast[imgIdx] = (grayVar > 0 ? sqrtf(grayVar) : 0.0f) / 255.0f;
        d_edgeDensity[imgIdx] = static_cast<double>(s_edgeCount) / nPix;

        int outOff = imgIdx * 192;
        for (int c = 0; c < GRID_CELLS; ++c)
        {
            int cellCol = c % 8;
            int cellRow = c / 8;
            int cw = (cellCol == 7) ? (W - 7 * GRID_CW) : GRID_CW;
            int ch = (cellRow == 7) ? (H - 7 * GRID_CH) : GRID_CH;
            float cnt = cw * ch;
            d_grid[outOff + c * 3 + 0] = s_gridLab[c * 3 + 0] / cnt;
            d_grid[outOff + c * 3 + 1] = s_gridLab[c * 3 + 1] / cnt;
            d_grid[outOff + c * 3 + 2] = s_gridLab[c * 3 + 2] / cnt;
        }

        float totalL = 0, totalA = 0, totalB = 0;
        for (int c = 0; c < GRID_CELLS; ++c)
        {
            totalL += s_gridLab[c * 3 + 0];
            totalA += s_gridLab[c * 3 + 1];
            totalB += s_gridLab[c * 3 + 2];
        }
        d_avgLAB[imgIdx * 3 + 0] = totalL / nPix;
        d_avgLAB[imgIdx * 3 + 1] = totalA / nPix;
        d_avgLAB[imgIdx * 3 + 2] = totalB / nPix;

        int lbpOff = imgIdx * LBP_BINS;
        float lbpSum = 0;
        for (int i = 0; i < LBP_BINS; ++i)
        {
            lbpSum += s_lbpHist[i];
        }
        if (lbpSum > 0)
        {
            for (int i = 0; i < LBP_BINS; ++i)
            {
                d_lbp[lbpOff + i] = s_lbpHist[i] / lbpSum;
            }
        }
        else
        {
            for (int i = 0; i < LBP_BINS; ++i)
            {
                d_lbp[lbpOff + i] = 0;
            }
        }
    }

    // TinyImage: loop over all 256 pixels, works with any blockDim
    for (int ti = tx; ti < 256; ti += blockDim.x)
    {
        int ty = ti / 16;
        int ttx = ti % 16;
        int srcX0 = ttx * TINY_SX;
        int srcY0 = ty * TINY_SY;
        float sum = 0;
        int cnt = 0;
        for (int dy = 0; dy < TINY_SY && (srcY0 + dy) < IMG_H; ++dy)
        {
            for (int dx = 0; dx < TINY_SX && (srcX0 + dx) < IMG_W; ++dx)
            {
                int idx2 = ((srcY0 + dy) * IMG_W + (srcX0 + dx)) * 3;
                sum += rgb2gray(img[idx2 + 2], img[idx2 + 1], img[idx2]);
                cnt++;
            }
        }
        d_tiny[imgIdx * 256 + ti] = static_cast<uint8_t>(sum / cnt);
    }
}

// ============================================================
// 主机接口
// ============================================================
int extractBatch(const std::vector<cv::Mat> &images, std::vector<ImageRecord> &records, std::vector<TextureFeatures> &textures, FeatureWorkspace *workspace)
{
    int N = static_cast<int>(images.size());
    if (N <= 0)
    {
        return 0;
    }
    if (images[0].empty())
    {
        return 0;
    }

    // 从实际图像读取尺寸
    int imgW = images[0].cols;
    int imgH = images[0].rows;
    if (!hasTemplateFeatures(imgW, imgH))
    {
        return 0;
    }
    size_t imgBytes = static_cast<size_t>(imgW) * imgH * 3;

    // 上传图像到 GPU
    FeatureWorkspace local;
    auto &buffers = *(workspace ? workspace : &local)->buffers;
    auto &h_images = buffers.h_images;
    h_images.resize(N * imgBytes);
    for (int i = 0; i < N; ++i)
    {
        cv::Mat bgr;
        if (images[i].channels() == 4)
        {
            cv::cvtColor(images[i], bgr, cv::COLOR_BGRA2BGR);
        }
        else if (images[i].channels() == 1)
        {
            cv::cvtColor(images[i], bgr, cv::COLOR_GRAY2BGR);
        }
        else
        {
            bgr = images[i];
        }
        if (bgr.empty() || bgr.cols != imgW || bgr.rows != imgH || bgr.channels() != 3)
        {
            fprintf(stderr, "GPU build: image mismatch at index %d (%dx%d ch=%d vs %dx%d ch=3)\n", i, bgr.cols,
                    bgr.rows, bgr.channels(), imgW, imgH);
            return 0;
        }
        std::memcpy(&h_images[i * imgBytes], bgr.data, imgBytes);
    }

    auto &d_images = buffers.images;
    auto &d_grid = buffers.grid;
    auto &d_tiny = buffers.tiny;
    auto &d_lbp = buffers.lbp;
    auto &d_avgLAB = buffers.lab;
    auto &d_bright = buffers.bright;
    auto &d_contrast = buffers.contrast;
    auto &d_edge = buffers.edge;

    auto allocOrFail = [&](auto &buf, size_t bytes, const char *label)
    {
        if (buf.allocate(bytes) == cudaSuccess)
        {
            return true;
        }
        fprintf(stderr, "GPU OOM (%dx%d): %s\n", imgW, imgH, label);
        return false;
    };
    if (!allocOrFail(d_images, N * imgBytes, "image"))
    {
        return 0;
    }
    if (!allocOrFail(d_grid, N * 192 * sizeof(float), "grid"))
    {
        return 0;
    }
    if (!allocOrFail(d_tiny, N * 256, "tiny"))
    {
        return 0;
    }
    if (!allocOrFail(d_lbp, N * 256 * sizeof(float), "lbp"))
    {
        return 0;
    }
    if (!allocOrFail(d_avgLAB, N * 3 * sizeof(double), "lab"))
    {
        return 0;
    }
    if (!allocOrFail(d_bright, N * sizeof(double), "bright"))
    {
        return 0;
    }
    if (!allocOrFail(d_contrast, N * sizeof(double), "contrast"))
    {
        return 0;
    }
    if (!allocOrFail(d_edge, N * sizeof(double), "edge"))
    {
        return 0;
    }

    if (cudaMemcpy(d_images.get(), h_images.data(), N * imgBytes, cudaMemcpyHostToDevice) != cudaSuccess)
    {
        return 0;
    }
#define LAUNCH_BUILD_FEATURE(W, H)                                                                         \
    if (imgW == W && imgH == H)                                                                           \
    {                                                                                                    \
        featureKernel<W, H><<<N, featureBlockThreads<W> >>>(                                                \
            d_images.get(), d_grid.get(), d_tiny.get(), d_lbp.get(), d_avgLAB.get(),                      \
            d_bright.get(), d_contrast.get(), d_edge.get(), N);                                           \
    }                                                                                                    \
    else
    MOSAICRAFT_CUDA_TEMPLATE_SIZES(LAUNCH_BUILD_FEATURE)
    {
        fprintf(stderr, "GPU build: unsupported size %dx%d\n", imgW, imgH);
        return 0;
    }
#undef LAUNCH_BUILD_FEATURE
    if (cudaGetLastError() != cudaSuccess || cudaDeviceSynchronize() != cudaSuccess)
    {
        fprintf(stderr, "GPU feature error: kernel launch failed\n");
        return 0;
    }
    auto &h_grid = buffers.h_grid;
    h_grid.resize(N * 192);
    auto &h_tiny = buffers.h_tiny;
    h_tiny.resize(N * 256);
    auto &h_lbp = buffers.h_lbp;
    h_lbp.resize(N * 256);
    auto &h_avgLAB = buffers.h_lab;
    h_avgLAB.resize(N * 3);
    auto &h_bright = buffers.h_bright;
    h_bright.resize(N);
    auto &h_contrast = buffers.h_contrast;
    h_contrast.resize(N);
    auto &h_edge = buffers.h_edge;
    h_edge.resize(N);

    if (cudaMemcpy(h_grid.data(), d_grid.get(), N * 192 * sizeof(float), cudaMemcpyDeviceToHost) != cudaSuccess)
    {
        return 0;
    }
    if (cudaMemcpy(h_tiny.data(), d_tiny.get(), N * 256, cudaMemcpyDeviceToHost) != cudaSuccess)
    {
        return 0;
    }
    if (cudaMemcpy(h_lbp.data(), d_lbp.get(), N * 256 * sizeof(float), cudaMemcpyDeviceToHost) != cudaSuccess)
    {
        return 0;
    }
    if (cudaMemcpy(h_avgLAB.data(), d_avgLAB.get(), N * 3 * sizeof(double), cudaMemcpyDeviceToHost) != cudaSuccess)
    {
        return 0;
    }
    if (cudaMemcpy(h_bright.data(), d_bright.get(), N * sizeof(double), cudaMemcpyDeviceToHost) != cudaSuccess)
    {
        return 0;
    }
    if (cudaMemcpy(h_contrast.data(), d_contrast.get(), N * sizeof(double), cudaMemcpyDeviceToHost) != cudaSuccess)
    {
        return 0;
    }
    if (cudaMemcpy(h_edge.data(), d_edge.get(), N * sizeof(double), cudaMemcpyDeviceToHost) != cudaSuccess)
    {
        return 0;
    }

    // 填充 ImageRecord
    for (int i = 0; i < N; ++i)
    {
        auto &rec = records[i];
        rec.gridLab.assign(&h_grid[i * 192], &h_grid[i * 192] + 192);
        rec.avgL = h_avgLAB[i * 3 + 0];
        rec.avgA = h_avgLAB[i * 3 + 1];
        rec.avgB = h_avgLAB[i * 3 + 2];
        rec.meanBrightness = h_bright[i];
        rec.contrast = h_contrast[i];
        rec.edgeDensity = h_edge[i];

        FeatureExtractor::computeStatistics(images[i], rec);

        // Save TinyImage
        std::copy_n(&h_tiny[i * 256], textures[i].tiny.size(), textures[i].tiny.begin());
        std::copy_n(&h_lbp[i * 256], textures[i].lbp.size(), textures[i].lbp.begin());

        rec.featureVersion = FeatureExtractor::featureVersion();
    }

    return N;
}

namespace
{
template <int W, int H>
int launchKernel(const uint8_t *h_images, int N, double *h_avgLAB, float *h_grid, uint8_t *h_tiny, double *h_edge,
                 float *h_lbp, FeatureWorkspace *workspace, GpuTimings *timings)
{
    constexpr int PIX = W * H;
    size_t imgBytes = PIX * 3;
    FeatureWorkspace local;
    auto &buffers = *(workspace ? workspace : &local)->buffers;
    auto &d_img = buffers.images;
    auto &d_grid = buffers.grid;
    auto &d_tiny = buffers.tiny;
    auto &d_lbp = buffers.lbp;
    auto &d_lab = buffers.lab;
    auto &d_bright = buffers.bright;
    auto &d_contrast = buffers.contrast;
    auto &d_edge = buffers.edge;

    auto cudaCheck = [](cudaError_t e, const char *name, int width, int height)
    {
        if (e != cudaSuccess)
        {
            fprintf(stderr, "GPU OOM (%dx%d): %s for %s\n", width, height, cudaGetErrorString(e), name);
            return false;
        }
        return true;
    };
    {
        PhaseTimer timer(timings ? &timings->allocationMs : nullptr);
        if (!cudaCheck(d_img.allocate(N * imgBytes), "image", W, H))
        {
            return -1;
        }
        if (!cudaCheck(d_grid.allocate(N * 192 * sizeof(float)), "grid", W, H))
        {
            return -1;
        }
        if (!cudaCheck(d_tiny.allocate(N * 256), "tiny", W, H))
        {
            return -1;
        }
        if (!cudaCheck(d_lbp.allocate(N * 256 * sizeof(float)), "lbp", W, H))
        {
            return -1;
        }
        if (!cudaCheck(d_lab.allocate(N * 3 * sizeof(double)), "lab", W, H))
        {
            return -1;
        }
        if (!cudaCheck(d_bright.allocate(N * sizeof(double)), "bright", W, H))
        {
            return -1;
        }
        if (!cudaCheck(d_contrast.allocate(N * sizeof(double)), "contrast", W, H))
        {
            return -1;
        }
        if (!cudaCheck(d_edge.allocate(N * sizeof(double)), "edge", W, H))
        {
            return -1;
        }
    }
    {
        PhaseTimer timer(timings ? &timings->uploadMs : nullptr);
        if (cudaMemcpy(d_img.get(), h_images, N * imgBytes, cudaMemcpyHostToDevice) != cudaSuccess)
        {
            return -1;
        }
    }
    {
        PhaseTimer timer(timings ? &timings->computeMs : nullptr);
        featureKernel<W, H><<<N, featureBlockThreads<W> >>>(
            d_img.get(), d_grid.get(), d_tiny.get(), d_lbp.get(), d_lab.get(), d_bright.get(),
            d_contrast.get(), d_edge.get(), N);
        if (cudaGetLastError() != cudaSuccess || cudaDeviceSynchronize() != cudaSuccess)
        {
            fprintf(stderr, "GPU kernel error (%dx%d)\n", W, H);
            return -1;
        }
    }
    {
        PhaseTimer timer(timings ? &timings->downloadMs : nullptr);
        if (cudaMemcpy(h_avgLAB, d_lab.get(), N * 3 * sizeof(double), cudaMemcpyDeviceToHost) != cudaSuccess)
        {
            return -1;
        }
        if (cudaMemcpy(h_grid, d_grid.get(), N * 192 * sizeof(float), cudaMemcpyDeviceToHost) != cudaSuccess)
        {
            return -1;
        }
        if (cudaMemcpy(h_tiny, d_tiny.get(), N * 256, cudaMemcpyDeviceToHost) != cudaSuccess)
        {
            return -1;
        }
        if (cudaMemcpy(h_lbp, d_lbp.get(), N * 256 * sizeof(float), cudaMemcpyDeviceToHost) != cudaSuccess)
        {
            return -1;
        }
        if (cudaMemcpy(h_edge, d_edge.get(), N * sizeof(double), cudaMemcpyDeviceToHost) != cudaSuccess)
        {
            return -1;
        }
    }
    if (timings)
    {
        timings->uploadBytes += static_cast<size_t>(N) * imgBytes;
        timings->downloadBytes += static_cast<size_t>(N) * (4 * sizeof(double) + 448 * sizeof(float) + 256);
        timings->pixelBytes = std::max(timings->pixelBytes, d_img.capacityBytes());
    }
    // 查询特征必须与建库使用相同的 Canny 双阈值，不能把近似梯度计数混入同一列。
    PhaseTimer cannyTimer(timings ? &timings->cannyMs : nullptr);
    if (!buffers.fallbackWorkers && !buffers.cpuWorkers)
    {
        buffers.cpuWorkers = std::make_unique<WorkerPool>();
    }
    auto &cannyWorkers = buffers.fallbackWorkers ? *buffers.fallbackWorkers : *buffers.cpuWorkers;
    cannyWorkers.run(N,
                            [&](size_t i)
                            {
                                cv::Mat bgr(H, W, CV_8UC3,
                                            const_cast<uint8_t *>(h_images) + static_cast<size_t>(i) * imgBytes);
                                cv::Mat gray;
                                cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
                                h_edge[i] = computeEdgeDensityFromGray(gray);
                            });
    return 0;
}
} // anonymous namespace

namespace
{
// 与 8 位线性缩放一样先做水平定点插值，坐标局限于本格，不能采样邻格。
template <int w, int h>
__global__ void resizeTileInput(const uint8_t *src, uint8_t *dst, int stride, int tilesX, int tileW, int tileH,
                                double scaleX, double scaleY, int first, int stripeY)
{
    const int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= w * h)
    {
        return;
    }
    const int tile = first + blockIdx.y;
    src += size_t(tile / tilesX * tileH - stripeY) * stride + tile % tilesX * tileW * 3;
    dst += (size_t(blockIdx.y) * w * h + i) * 3;
    resizeTilePixel(src, stride, tileW, tileH, i % w, i / w, scaleX, scaleY, dst);
}

template <int W, int H>
void extractPipelined(FeaturePipeline &p, int first, int count, double *lab, float *grid, uint8_t *tiny,
                      double *edge, float *lbp, GpuTimings *timings)
{
    const size_t rows = static_cast<size_t>(count), imgBytes = W * H * 3;
    auto &transfer = p.transfer;
    StreamDrain drain(transfer.stream);
    // ready 仅在 CPU 和 GPU 均成功完成后推进；失败批次不能生成可评分的视图。
    transfer.mark(0);
    size_t uploaded = 0;
    const auto &cfg = p.config;
    int stripeY = 0;
    if (p.stripeRows)
    {
        const int tilesX = cfg.cols / cfg.tileW;
        const int stripe = (p.firstTile + first) / tilesX / p.stripeRows;
        stripeY = stripe * p.stripeRows * cfg.tileH;
        if (p.loadedStripe != stripe)
        {
            const size_t pitch = size_t(cfg.cols) * 3;
            const int lines = std::min(cfg.rows - stripeY, p.stripeRows * cfg.tileH);
            requireCuda(cudaMemcpy2DAsync(p.target.get(), pitch, cfg.target + size_t(stripeY) * cfg.targetStep,
                                          cfg.targetStep, pitch, lines, cudaMemcpyHostToDevice, transfer.stream));
            uploaded = pitch * lines;
            p.loadedStripe = stripe;
        }
    }
    else
    {
        uploaded = rows * imgBytes;
        requireCuda(cudaMemcpyAsync(p.images.get(), p.input.get(), uploaded, cudaMemcpyHostToDevice, transfer.stream));
    }
    if (p.config.testFault == PipelineFault::AfterUpload)
    {
        throw std::runtime_error("injected CUDA failure after upload");
    }
    transfer.mark(1);
    if (p.stripeRows)
    {
        // 模板行宽可化简像素下标；双精度比例每次启动只算一次。
        resizeTileInput<W, H><<<dim3((W * H + 255) / 256, count), 256, 0, transfer.stream>>>(
            p.target.get(), p.images.get(), cfg.cols * 3, cfg.cols / cfg.tileW, cfg.tileW, cfg.tileH,
            double(cfg.tileW) / W, double(cfg.tileH) / H, p.firstTile + first, stripeY);
        requireCuda(cudaGetLastError());
    }
    auto launch = [&](auto ordered)
    {
        featureKernel<W, H, decltype(ordered)::value><<<count, featureBlockThreads<W>, 0, transfer.stream>>>(
            p.images.get(), p.grid.get() + first * 192, p.tiny.get() + first * 256,
            p.lbp.get() + first * 256, p.lab.get(), p.bright.get(), p.contrast.get(), p.edge.get(), count);
    };
    // Limit this diagnostic to the size with observed same-seed divergence.
    if constexpr (W == 180 && H == 320)
    {
        if (p.config.orderedGrid)
        {
            launch(std::true_type{});
        }
        else
        {
            launch(std::false_type{});
        }
    }
    else
    {
        launch(std::false_type{});
    }
    requireCuda(cudaGetLastError());
    if (p.cannyRows)
    {
        const int n = W * H, stride = p.cannyRows * n;
        int *gray = p.canny.get(), *grad = gray + stride, *map = grad + stride, *queue = map + stride;
        for (int k = 0; k < count; k += p.cannyRows)
        {
            const int part = std::min(p.cannyRows, count - k);
            const dim3 blocks((n + 255) / 256, part);
            tileGray<<<blocks, 256, 0, transfer.stream>>>(p.images.get() + size_t(k) * imgBytes, gray, n);
            requireCuda(cudaGetLastError());
            tileGradient<<<blocks, 256, 0, transfer.stream>>>(gray, grad, W, H);
            requireCuda(cudaGetLastError());
            tileMaxima<<<blocks, 256, 0, transfer.stream>>>(grad, map, W, H);
            requireCuda(cudaGetLastError());
            tileHysteresis<<<part, 256, 0, transfer.stream>>>(map, queue, p.edge.get() + k, W, H);
            requireCuda(cudaGetLastError());
        }
    }
    transfer.mark(2);
    auto *hostLab = reinterpret_cast<double *>(p.download.get());
    auto *hostGrid = reinterpret_cast<float *>(hostLab + rows * 3);
    auto *hostLbp = hostGrid + rows * 192;
    auto *hostTiny = reinterpret_cast<uint8_t *>(hostLbp + (p.config.downloadLbp ? rows * 256 : 0));
    requireCuda(cudaMemcpyAsync(hostLab, p.lab.get(), rows * 3 * sizeof(double), cudaMemcpyDeviceToHost,
                                transfer.stream));
    requireCuda(cudaMemcpyAsync(hostGrid, p.grid.get() + first * 192, rows * 192 * sizeof(float),
                                cudaMemcpyDeviceToHost, transfer.stream));
    if (p.config.downloadLbp)
    {
        requireCuda(cudaMemcpyAsync(hostLbp, p.lbp.get() + first * 256, rows * 256 * sizeof(float),
                                    cudaMemcpyDeviceToHost, transfer.stream));
    }
    if (p.config.downloadTiny)
    {
        requireCuda(cudaMemcpyAsync(hostTiny, p.tiny.get() + first * 256, rows * 256,
                                    cudaMemcpyDeviceToHost, transfer.stream));
    }
    if (p.cannyRows)
    {
        requireCuda(cudaMemcpyAsync(edge, p.edge.get(), rows * sizeof(double), cudaMemcpyDeviceToHost, transfer.stream));
    }
    transfer.mark(3);
    if (!p.cannyRows)
    {
        PhaseTimer timer(timings ? &timings->cannyMs : nullptr);
        // CPU 与 DMA 只读同一份锁页 BGR。run 收束所有任务（包括异常），随后再等待 GPU。
        auto &workers = p.config.sharedWorkers ? *p.config.sharedWorkers : *p.workers;
        workers.run(rows,
                       [&](size_t i)
                       {
                           if (p.config.testFault == PipelineFault::CpuTask && i == 0)
                           {
                               throw std::runtime_error("injected Canny worker failure");
                           }
                           cv::Mat bgr(H, W, CV_8UC3, p.input.get() + i * imgBytes), gray;
                           cv::cvtColor(bgr, gray, cv::COLOR_BGR2GRAY);
                           edge[i] = computeEdgeDensityFromGray(gray);
                       });
    }
    if (p.config.testFault == PipelineFault::BeforeWait)
    {
        throw std::runtime_error("injected CUDA failure before completion");
    }
    transfer.finish(timings);
    drain.complete();
    std::memcpy(lab, hostLab, rows * 3 * sizeof(double));
    std::memcpy(grid, hostGrid, rows * 192 * sizeof(float));
    if (p.config.downloadLbp)
    {
        std::memcpy(lbp, hostLbp, rows * 256 * sizeof(float));
    }
    if (p.config.downloadTiny)
    {
        std::memcpy(tiny, hostTiny, rows * 256);
    }
    p.state->ready += count;
    if (timings)
    {
        timings->deviceCannyTiles += p.cannyRows ? rows : 0;
        timings->uploadBytes += uploaded;
        timings->downloadBytes += rows * ((p.cannyRows ? 4 : 3) * sizeof(double) + 192 * sizeof(float) +
                                          (p.config.downloadLbp ? 256 * sizeof(float) : 0) +
                                          (p.config.downloadTiny ? 256 : 0));
    }
}
} // namespace

void FeatureWorkspace::extract(int first, int count, double *lab, float *grid, uint8_t *tiny, double *edge,
                               float *lbp, GpuTimings *timings)
{
    auto *p = buffers->pipeline.get();
    if (!p || count <= 0 || count > 256 || first != p->state->ready ||
        count > p->state->count - first || count != pieceSize(p->firstTile + first, count) || !lab || !grid || !edge ||
        (p->config.downloadTiny && !tiny) || (p->config.downloadLbp && !lbp))
    {
        throw std::invalid_argument("invalid CUDA feature extraction range");
    }
#define EXTRACT_PIPELINE(W, H)                                                                                  \
    if (p->config.width == W && p->config.height == H)                                                           \
    {                                                                                                          \
        extractPipelined<W, H>(*p, first, count, lab, grid, tiny, edge, lbp, timings);                            \
        return;                                                                                                \
    }
    try
    {
        MOSAICRAFT_CUDA_TEMPLATE_SIZES(EXTRACT_PIPELINE)
    }
    catch (...)
    {
        ++p->state->generation;
        p->state->count = p->state->ready = 0;
        throw;
    }
#undef EXTRACT_PIPELINE
}

// 带尺寸参数的版本
int extractFeaturesRaw(const uint8_t *h_images, int N, int imgW, int imgH, double *h_avgLAB, float *h_grid,
                       uint8_t *h_tiny, double *h_edge, float *h_lbp, FeatureWorkspace *workspace, GpuTimings *timings)
{
    if (N <= 0)
    {
        return 0;
    }
#define LAUNCH_FEATURE(W, H)                                                                                 \
    if (imgW == W && imgH == H)                                                                             \
    {                                                                                                      \
        return launchKernel<W, H>(h_images, N, h_avgLAB, h_grid, h_tiny, h_edge, h_lbp, workspace, timings); \
    }
    MOSAICRAFT_CUDA_TEMPLATE_SIZES(LAUNCH_FEATURE)
#undef LAUNCH_FEATURE
    fprintf(stderr, "GPU: unsupported feature size %dx%d, use CPU fallback\n", imgW, imgH);
    return -1;
}

// 向后兼容：默认 180×320
int extractFeaturesRaw(const uint8_t *h_images, int N, double *h_avgLAB, float *h_grid, uint8_t *h_tiny, double *h_edge,
                       float *h_lbp)
{
    return extractFeaturesRaw(h_images, N, 180, 320, h_avgLAB, h_grid, h_tiny, h_edge, h_lbp);
}

bool probeTemplateFeatures(const cudaDeviceProp &device, CudaAvailability &status)
{
#define CHECK_FEATURE_KERNEL(W, H)                                                                       \
    if (!checkKernel(featureKernel<W, H>, featureBlockThreads<W>, device, status,                       \
                     "featureKernel<" #W "," #H ">"))                                                   \
    {                                                                                                    \
        return false;                                                                                    \
    }
    MOSAICRAFT_CUDA_TEMPLATE_SIZES(CHECK_FEATURE_KERNEL)
#undef CHECK_FEATURE_KERNEL
    return true;
}

namespace
{
bool probeTargetKernels(int width, int height, bool canny)
{
    // 这些内核是可选的。推迟探测可让同一设备在加载失败时继续使用主机准备像素。
    CudaAvailability status;
    cudaDeviceProp device{};
    int index = 0;
    if (!checkPreflight(cudaGetDevice(&index), "target device", status) ||
        !checkPreflight(cudaGetDeviceProperties(&device, index), "target device properties", status))
    {
        return false;
    }
    bool resize = false;
#define CHECK_TARGET_RESIZE(W, H)                                                               \
    if (width == W && height == H)                                                              \
    {                                                                                         \
        resize = checkKernel(resizeTileInput<W, H>, 256, device, status, "resizeTileInput");      \
    }
    MOSAICRAFT_CUDA_TEMPLATE_SIZES(CHECK_TARGET_RESIZE)
#undef CHECK_TARGET_RESIZE
    const bool ready = resize && (!canny || (checkKernel(tileGray, 256, device, status, "tileGray") &&
           checkKernel(tileGradient, 256, device, status, "tileGradient") &&
           checkKernel(tileMaxima, 256, device, status, "tileMaxima") &&
           checkKernel(tileHysteresis, 256, device, status, "tileHysteresis")));
    if (!ready)
    {
        // 可选内核的加载错误不能留给旧流水线的第一次启动检查。
        checkPreflight(cudaGetLastError(), "optional target kernel", status);
    }
    return ready;
}
} // namespace

} // namespace cuda
} // namespace mosaicraft
