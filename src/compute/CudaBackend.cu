#include "compute/cuda/CudaPreflight.cuh"
#include "CudaBackend.h"

#include <cuda_runtime.h>
#include "compute/cuda/DeviceBuffer.cuh"
#include "compute/cuda/scoring/FastScore.cuh"

#include <cfloat>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <limits>
#include <cstring>
#include <vector>

namespace mosaicraft {
namespace cuda {

struct ScorePipeline
{
    PinnedBuffer staging;
    int maxTiles = 0, candidates = 0;
    size_t residentBytes = 0;
    bool compactOnly = false;
    PipelineFault testFault = PipelineFault::None;
    TransferStream transfer;
};

struct ScoreWorkspace::Impl
{
    DeviceBuffer<std::uint8_t> storage;
    std::unique_ptr<ScorePipeline> pipeline;
};
ScoreWorkspace::ScoreWorkspace() : buffers(std::make_unique<Impl>())
{
}
ScoreWorkspace::~ScoreWorkspace() = default;

bool ScoreWorkspace::preparePipeline(int maxTiles, int candidates, size_t hostBudget, size_t residentBytes,
                                     size_t temporaryBudget, PipelineFault testFault, bool compactOnly)
{
    resetPipeline();
    if (maxTiles <= 0 || candidates <= 0 || maxTiles > std::numeric_limits<int>::max() / candidates)
    {
        throw std::invalid_argument("invalid CUDA score pipeline dimensions");
    }
    size_t freeBytes = 0, totalBytes = 0;
    requireCuda(cudaMemGetInfo(&freeBytes, &totalBytes));
    const size_t totalBudget = std::min<size_t>(temporaryBudget, 256ULL * 1024 * 1024);
    if (residentBytes >= totalBudget)
    {
        return false;
    }
    const size_t scalarBytes = compactOnly ? sizeof(float) : sizeof(double);
    const size_t rowBytes = 9 * sizeof(double) + static_cast<size_t>(candidates) * (sizeof(int) + scalarBytes);
    const size_t budget = std::min({hostBudget, totalBudget - residentBytes, freeBytes / 2});
    const size_t rows = std::min<size_t>(maxTiles, budget / rowBytes);
    if (rows == 0)
    {
        return false;
    }
    try
    {
        auto p = std::make_unique<ScorePipeline>();
        if (!optionalCudaAllocation(p->staging.allocate(rows * rowBytes)) ||
            testFault == PipelineFault::PinnedAllocation ||
            !optionalCudaAllocation(buffers->storage.allocate(rows * rowBytes)) ||
            testFault == PipelineFault::DeviceAllocation || !p->transfer.create())
        {
            buffers->storage.reset();
            return false;
        }
        p->maxTiles = static_cast<int>(rows);
        p->candidates = candidates;
        p->residentBytes = residentBytes;
        p->testFault = testFault;
        p->compactOnly = compactOnly;
        buffers->pipeline = std::move(p);
        return true;
    }
    catch (const std::bad_alloc &)
    {
        buffers->storage.reset();
        return false;
    }
}

void ScoreWorkspace::resetPipeline()
{
    buffers->pipeline.reset();
    buffers->storage.reset();
}

size_t ScoreWorkspace::pinnedBytes() const
{
    return buffers->pipeline ? buffers->pipeline->staging.capacityBytes() : 0;
}

namespace {


bool checkCuda(cudaError_t err, const char* file, int line)
{
    if (err == cudaSuccess)
    {
        return true;
    }
    fprintf(stderr, "CUDA error at %s:%d: %s\n", file, line, cudaGetErrorString(err));
    return false;
}

bool hasValidLibrary(const GpuLibrary& lib)
{
    return lib.count > 0 &&
        lib.d_lab && lib.d_grid && lib.d_tiny &&
        lib.d_edge && lib.d_lbp && lib.d_use;
}

void fillFailedScores(double* outScores, int count)
{
    if (!outScores || count <= 0)
    {
        return;
    }
    for (int i = 0; i < count; ++i)
    {
        outScores[i] = DBL_MAX;
    }
}

} // namespace

#define CUDA_OK(call) checkCuda((call), __FILE__, __LINE__)

// ============================================================
// GPU kernel: 每个线程计算一个候选的加权距离
// ============================================================
// 空间权重：来源于 15K tile 实测 Grid 贡献分析
// 中心 cell 匹配最稳定，底行最不可靠
// ============================================================
__device__ const double kGridWeight[64] = {
    0.85,0.92,0.96,0.99,1.00,0.99,0.94,0.89,
    0.96,1.02,1.06,1.11,1.11,1.10,1.05,0.98,
    0.97,1.03,1.07,1.10,1.11,1.09,1.05,0.98,
    0.96,1.02,1.06,1.09,1.09,1.07,1.02,0.96,
    0.97,1.03,1.08,1.13,1.13,1.10,1.05,0.98,
    0.98,1.05,1.10,1.14,1.14,1.10,1.06,0.98,
    0.97,1.02,1.06,1.10,1.11,1.06,1.02,0.94,
    0.46,0.47,0.48,0.48,0.48,0.47,0.47,0.46
};

__global__ void scoreKernel(
    // tile
    double tL, double tA, double tB, const float *__restrict__ tileGrid, const std::uint8_t *__restrict__ tileTiny,
    double tileEdge, const float *__restrict__ tileLBP,
    // candidates (device arrays)
    const double *__restrict__ d_candLAB, const float *__restrict__ d_candGrid,
    const std::uint8_t *__restrict__ d_candTiny, const double *__restrict__ d_candEdge,
    const float *__restrict__ d_candLBP, const int *__restrict__ d_candUseCount,
    const std::uint8_t *__restrict__ tinyValid, const std::uint8_t *__restrict__ lbpValid, int numCandidates,
    // weights
    double labW, double gridW, double tinyW, double edgeW, double lbpW, double usePenalty,
    // output
    double *__restrict__ d_scores)
{
    int idx = blockIdx.x * blockDim.x + threadIdx.x;
    if (idx >= numCandidates)
    {
        return;
    }

    // --- LAB distance ---
    double labDist = 0.0;
    {
        const double* lab = d_candLAB + idx * 3;
        double dl = tL - lab[0];
        double da = tA - lab[1];
        double db = tB - lab[2];
        labDist = sqrt(dl * dl + da * da + db * db) / 100.0;
    }

    // --- Grid distance (mean of 64 cell LAB distances) ---
    double gridDist = 0.0;
    {
        const float* candGrid = d_candGrid + idx * 192;
        const float* tGrid = tileGrid;

        // 检查 grid 是否可用（至少第一个值非零或全零都算合法；
        // 非法数据由 host 端保证不传入，这里直接计算）
        double sum = 0.0;
        for (int i = 0; i < 64; ++i)
        {
            int off = i * 3;
            double dl = static_cast<double>(tGrid[off])     - static_cast<double>(candGrid[off]);
            double da = static_cast<double>(tGrid[off + 1]) - static_cast<double>(candGrid[off + 1]);
            double db = static_cast<double>(tGrid[off + 2]) - static_cast<double>(candGrid[off + 2]);
            sum += sqrt(dl * dl + da * da + db * db) * kGridWeight[i];
        }
        gridDist = sum / 64.0 / 100.0;
    }

    // --- TinyImage MSE ---
    double tinyDist = 1.0;
    if (!tinyValid || tinyValid[idx])
    {
        const std::uint8_t* candTiny = d_candTiny + idx * 256;
        double sum = 0.0;
        for (int i = 0; i < 256; ++i)
        {
            double diff = static_cast<double>(tileTiny[i])
                        - static_cast<double>(candTiny[i]);
            sum += diff * diff;
        }
        // 归一化：MSE / (255^2)
        tinyDist = sum / (256.0 * 255.0 * 255.0);
    }

    // --- Edge distance ---
    double edgeDist = fabs(tileEdge - d_candEdge[idx]);

    // --- LBP distance (L1 / 2) ---
    double lbpDist = 1.0;
    if (!lbpValid || lbpValid[idx])
    {
        const float* candLBP = d_candLBP + idx * 256;
        double sum = 0.0;
        for (int i = 0; i < 256; ++i)
        {
            sum += fabs(static_cast<double>(tileLBP[i])
                      - static_cast<double>(candLBP[i]));
        }
        lbpDist = sum / 2.0;
    }

    // --- Weighted score ---
    double score = labW  * labDist
                 + gridW * gridDist
                 + tinyW * tinyDist
                 + edgeW * edgeDist
                 + lbpW  * lbpDist
                 + static_cast<double>(d_candUseCount[idx]) * usePenalty;

    d_scores[idx] = score;
}

// ============================================================
// GPU kernel: 按索引从常驻库中评分（仅 N 个候选，不评全库）
// ============================================================
__global__ void scoreIndexedKernel(
    // tile 特征
    double tL, double tA, double tB, const float *__restrict__ tileGrid, const std::uint8_t *__restrict__ tileTiny,
    double tileEdge, const float *__restrict__ tileLBP,
    // 常驻库数组（全量，按索引跳转访问）
    const double *__restrict__ libLAB, const float *__restrict__ libGrid, const std::uint8_t *__restrict__ libTiny,
    const double *__restrict__ libEdge, const float *__restrict__ libLBP, const int *__restrict__ libUseCount,
    const std::uint8_t *__restrict__ libTinyValid, const std::uint8_t *__restrict__ libLbpValid,
    // 候选索引
    const int *__restrict__ indices, int N, int libCount,
    // 权重
    double labW, double gridW, double tinyW, double edgeW, double lbpW, double usePenalty,
    // 输出：N 个评分
    double *__restrict__ d_scores)
{
    int idx = blockIdx.x * blockDim.x + threadIdx.x;
    if (idx >= N)
    {
        return;
    }

    int libIdx = indices[idx];  // 映射到库中的实际偏移
    if (libIdx < 0 || libIdx >= libCount) { d_scores[idx] = 1e30; return; }

    // --- LAB distance ---
    double labDist = 0.0;
    {
        const double* lab = libLAB + libIdx * 3;
        double dl = tL - lab[0];
        double da = tA - lab[1];
        double db = tB - lab[2];
        labDist = sqrt(dl * dl + da * da + db * db) / 100.0;
    }

    // --- Grid distance ---
    double gridDist = 0.0;
    {
        const float* candGrid = libGrid + libIdx * 192;
        double sum = 0.0;
        for (int i = 0; i < 64; ++i)
        {
            int off = i * 3;
            double dl2 = static_cast<double>(tileGrid[off])     - static_cast<double>(candGrid[off]);
            double da2 = static_cast<double>(tileGrid[off + 1]) - static_cast<double>(candGrid[off + 1]);
            double db2 = static_cast<double>(tileGrid[off + 2]) - static_cast<double>(candGrid[off + 2]);
            sum += sqrt(dl2 * dl2 + da2 * da2 + db2 * db2) * kGridWeight[i];
        }
        gridDist = sum / 64.0 / 100.0;
    }

    // --- TinyImage MSE ---
    double tinyDist = 1.0;
    if (!libTinyValid || libTinyValid[libIdx])
    {
        const std::uint8_t* candTiny = libTiny + libIdx * 256;
        double sum = 0.0;
        for (int i = 0; i < 256; ++i)
        {
            double diff = static_cast<double>(tileTiny[i])
                        - static_cast<double>(candTiny[i]);
            sum += diff * diff;
        }
        tinyDist = sum / (256.0 * 255.0 * 255.0);
    }

    // --- Edge distance ---
    double edgeDist = fabs(tileEdge - libEdge[libIdx]);

    // --- LBP distance ---
    double lbpDist = 1.0;
    if (!libLbpValid || libLbpValid[libIdx])
    {
        const float* candLBP = libLBP + libIdx * 256;
        double sum = 0.0;
        for (int i = 0; i < 256; ++i)
        {
            sum += fabs(static_cast<double>(tileLBP[i])
                      - static_cast<double>(candLBP[i]));
        }
        lbpDist = sum / 2.0;
    }

    // --- Weighted score ---
    double score = labW  * labDist
                 + gridW * gridDist
                 + tinyW * tinyDist
                 + edgeW * edgeDist
                 + lbpW  * lbpDist
                 + static_cast<double>(libUseCount[libIdx]) * usePenalty;

    d_scores[idx] = score;
}

// ============================================================
// GPU kernel: 批量评分 — 一次 kernel 处理全部 tile × N 候选
// 消除逐 tile 启动 kernel 的巨大开销（38k 次 → 1 次）
// ============================================================
__global__ void scoreBatchKernel(int totalTiles,
                                 const double *__restrict__ tileL, // [totalTiles]
                                 const double *__restrict__ tileA, const double *__restrict__ tileB,
                                 const float *__restrict__ tileGrid,        // [totalTiles * 192]
                                 const std::uint8_t *__restrict__ tileTiny, // [totalTiles * 256]
                                 const double *__restrict__ tileEdge,       // [totalTiles]
                                 const float *__restrict__ tileLBP,         // [totalTiles * 256]
                                 const int *__restrict__ indices,           // [totalTiles * N] 库索引，-1 表示无效
                                 int N,
                                 // 常驻库
                                 const double *__restrict__ libLAB, const float *__restrict__ libGrid,
                                 const std::uint8_t *__restrict__ libTiny, const double *__restrict__ libEdge,
                                 const float *__restrict__ libLBP, const int *__restrict__ libUseCount,
                                 const std::uint8_t *__restrict__ libTinyValid,
                                 const std::uint8_t *__restrict__ libLbpValid, int libCount,
                                 // 权重（每 tile 独立，支持自适应）
                                 const double *__restrict__ tileLabW, // [totalTiles]
                                 const double *__restrict__ tileGridW, const double *__restrict__ tileTinyW,
                                 const double *__restrict__ tileEdgeW, const double *__restrict__ tileLbpW,
                                 double usePenalty,
                                 // 输出：[totalTiles * N]
                                 double *__restrict__ d_scores)
{
    int idx = blockIdx.x * blockDim.x + threadIdx.x;
    int totalWork = totalTiles * N;
    if (idx >= totalWork) { return; }

    int libIdx = indices[idx];
    if (libIdx < 0 || libIdx >= libCount) { d_scores[idx] = 1e30; return; }
    int tileIdx = idx / N;

    // --- LAB distance ---
    double labDist = 0.0;
    {
        double tL = tileL[tileIdx];
        double tA = tileA[tileIdx];
        double tB = tileB[tileIdx];
        const double* lab = libLAB + libIdx * 3;
        double dl = tL - lab[0];
        double da = tA - lab[1];
        double db = tB - lab[2];
        labDist = sqrt(dl * dl + da * da + db * db) / 100.0;
    }

    // --- Grid distance ---
    double gridDist = 0.0;
    {
        const float* tGrid = tileGrid + tileIdx * 192;
        const float* cGrid = libGrid + libIdx * 192;
        double sum = 0.0;
        for (int i = 0; i < 64; ++i)
        {
            int off = i * 3;
            double dl2 = static_cast<double>(tGrid[off])     - static_cast<double>(cGrid[off]);
            double da2 = static_cast<double>(tGrid[off + 1]) - static_cast<double>(cGrid[off + 1]);
            double db2 = static_cast<double>(tGrid[off + 2]) - static_cast<double>(cGrid[off + 2]);
            sum += sqrt(dl2 * dl2 + da2 * da2 + db2 * db2) * kGridWeight[i];
        }
        gridDist = sum / 64.0 / 100.0;
    }

    // --- TinyImage MSE ---
    double tinyDist = 1.0;
    if (!libTinyValid || libTinyValid[libIdx])
    {
        const std::uint8_t* tTiny = tileTiny + tileIdx * 256;
        const std::uint8_t* cTiny = libTiny + libIdx * 256;
        double sum = 0.0;
        for (int i = 0; i < 256; ++i)
        {
            double diff = static_cast<double>(tTiny[i])
                        - static_cast<double>(cTiny[i]);
            sum += diff * diff;
        }
        tinyDist = sum / (256.0 * 255.0 * 255.0);
    }

    // --- Edge distance ---
    double edgeDist = fabs(tileEdge[tileIdx] - libEdge[libIdx]);

    // --- LBP distance ---
    double lbpDist = 1.0;
    if (!libLbpValid || libLbpValid[libIdx])
    {
        const float* tLBP = tileLBP + tileIdx * 256;
        const float* cLBP = libLBP + libIdx * 256;
        double sum = 0.0;
        for (int i = 0; i < 256; ++i)
        {
            sum += fabs(static_cast<double>(tLBP[i])
                      - static_cast<double>(cLBP[i]));
        }
        lbpDist = sum / 2.0;
    }

    // --- Weighted score（自适应权重）---
    double score = tileLabW[tileIdx]  * labDist
                 + tileGridW[tileIdx] * gridDist
                 + tileTinyW[tileIdx] * tinyDist
                 + tileEdgeW[tileIdx] * edgeDist
                 + tileLbpW[tileIdx]  * lbpDist
                 + static_cast<double>(libUseCount[libIdx]) * usePenalty;

    d_scores[idx] = score;
}

// ============================================================
// Host 接口
// ============================================================
int findBestMatch(
    double tL, double tA, double tB,
    const float* tileGrid,
    const std::uint8_t* tileTiny,
    double tileEdge,
    const float* tileLBP,
    const double* d_candLAB,
    const float* d_candGrid,
    const std::uint8_t* d_candTiny,
    const double* d_candEdge,
    const float* d_candLBP,
    const int* d_candUseCount,
    int numCandidates,
    double labW, double gridW, double tinyW, double edgeW, double lbpW,
    double usePenalty)
{
    if (numCandidates <= 0)
    {
        return -1;
    }

    DeviceBuffer<double> d_scores;
    if (!CUDA_OK(d_scores.allocate(static_cast<std::size_t>(numCandidates) * sizeof(double))))
        return -1;

    // 启动 kernel：256 线程/块
    int blockSize = 256;
    int gridSize = (numCandidates + blockSize - 1) / blockSize;

    scoreKernel<<<gridSize, blockSize>>>(tL, tA, tB, tileGrid, tileTiny, tileEdge, tileLBP, d_candLAB, d_candGrid,
                                         d_candTiny, d_candEdge, d_candLBP, d_candUseCount, nullptr, nullptr,
                                         numCandidates, labW, gridW, tinyW, edgeW, lbpW, usePenalty, d_scores.get());

    if (!CUDA_OK(cudaGetLastError())) return -1;
    if (!CUDA_OK(cudaDeviceSynchronize())) return -1;

    // CPU 侧找 argmin
    std::vector<double> scores(static_cast<std::size_t>(numCandidates));
    if (!CUDA_OK(cudaMemcpy(scores.data(), d_scores.get(),
               static_cast<std::size_t>(numCandidates) * sizeof(double),
               cudaMemcpyDeviceToHost))) return -1;

    int bestIdx = 0;
    double bestScore = scores[0];
    for (int i = 1; i < numCandidates; ++i)
    {
        if (scores[i] < bestScore)
        {
            bestScore = scores[i];
            bestIdx = i;
        }
    }

    return bestIdx;
}

// ============================================================
// 高级封装：管理 GPU 内存生命周期
// ============================================================
int matchOnGpu(
    double tL, double tA, double tB,
    const float* tileGrid,
    const std::uint8_t* tileTiny,
    double tileEdge,
    const float* tileLBP,
    const CandidateData& cd,
    double labW, double gridW, double tinyW, double edgeW, double lbpW,
    double usePenalty)
{
    int N = cd.count;
    if (N <= 0) { return -1; }

    DeviceBuffer<double> d_lab;
    DeviceBuffer<float> d_grid;
    DeviceBuffer<std::uint8_t> d_tiny;
    DeviceBuffer<double> d_edge;
    DeviceBuffer<float> d_lbp;
    DeviceBuffer<int> d_use;

    if (!CUDA_OK(d_lab.allocate(N * 3 * sizeof(double)))) return -1;
    if (!CUDA_OK(d_grid.allocate(N * 192 * sizeof(float)))) return -1;
    if (!CUDA_OK(d_tiny.allocate(N * 256))) return -1;
    if (!CUDA_OK(d_edge.allocate(N * sizeof(double)))) return -1;
    if (!CUDA_OK(d_lbp.allocate(N * 256 * sizeof(float)))) return -1;
    if (!CUDA_OK(d_use.allocate(N * sizeof(int)))) return -1;

    if (!CUDA_OK(cudaMemcpy(d_lab.get(), cd.lab, N * 3 * sizeof(double), cudaMemcpyHostToDevice))) return -1;
    if (!CUDA_OK(cudaMemcpy(d_grid.get(), cd.grid, N * 192 * sizeof(float), cudaMemcpyHostToDevice))) return -1;
    if (!CUDA_OK(cudaMemcpy(d_tiny.get(), cd.tiny, N * 256, cudaMemcpyHostToDevice))) return -1;
    if (!CUDA_OK(cudaMemcpy(d_edge.get(), cd.edge, N * sizeof(double), cudaMemcpyHostToDevice))) return -1;
    if (!CUDA_OK(cudaMemcpy(d_lbp.get(), cd.lbp, N * 256 * sizeof(float), cudaMemcpyHostToDevice))) return -1;
    if (!CUDA_OK(cudaMemcpy(d_use.get(), cd.use, N * sizeof(int), cudaMemcpyHostToDevice))) return -1;

    // 上传 tile 特征到 GPU（kernel 只能访问 device memory）
    DeviceBuffer<float> d_tileGrid;
    DeviceBuffer<std::uint8_t> d_tileTiny;
    DeviceBuffer<float> d_tileLBP;

    if (!CUDA_OK(d_tileGrid.allocate(192 * sizeof(float)))) return -1;
    if (!CUDA_OK(d_tileTiny.allocate(256))) return -1;
    if (!CUDA_OK(d_tileLBP.allocate(256 * sizeof(float)))) return -1;

    if (!CUDA_OK(cudaMemcpy(d_tileGrid.get(), tileGrid, 192 * sizeof(float), cudaMemcpyHostToDevice))) return -1;
    if (!CUDA_OK(cudaMemcpy(d_tileTiny.get(), tileTiny, 256, cudaMemcpyHostToDevice))) return -1;
    if (!CUDA_OK(cudaMemcpy(d_tileLBP.get(), tileLBP, 256 * sizeof(float), cudaMemcpyHostToDevice))) return -1;

    int bestIdx = findBestMatch(
        tL, tA, tB,
        d_tileGrid.get(), d_tileTiny.get(), tileEdge, d_tileLBP.get(),
        d_lab.get(), d_grid.get(), d_tiny.get(), d_edge.get(), d_lbp.get(), d_use.get(), N,
        labW, gridW, tinyW, edgeW, lbpW, usePenalty);

    return bestIdx;
}

// ============================================================
// GPU 常驻图库
// ============================================================
bool uploadLibrary(GpuLibrary &lib, const double *h_lab, const float *h_grid, const std::uint8_t *h_tiny,
                   const double *h_edge, const float *h_lbp, const int *h_use, int N, GpuTimings *timings,
                   const std::uint8_t *tinyValid, const std::uint8_t *lbpValid)
{
    if (N <= 0) return false;
    lib.count = 0;  // 先清零，失败时 freeLibrary 不会释放垃圾指针

    #define CUDA_ALLOC(p, size) \
        if (cudaMalloc((void**)&(p), size) != cudaSuccess) { freeLibrary(lib); return false; }
    #define CUDA_UPLOAD(p, h, size) \
        if (cudaMemcpy(p, h, size, cudaMemcpyHostToDevice) != cudaSuccess) { freeLibrary(lib); return false; }

    {
    PhaseTimer timer(timings ? &timings->allocationMs : nullptr);
    CUDA_ALLOC(lib.d_lab,  N * 3 * sizeof(double));
    CUDA_ALLOC(lib.d_grid, N * 192 * sizeof(float));
    CUDA_ALLOC(lib.d_tiny, N * 256);
    CUDA_ALLOC(lib.d_edge, N * sizeof(double));
    CUDA_ALLOC(lib.d_lbp,  N * 256 * sizeof(float));
    CUDA_ALLOC(lib.d_use,  N * sizeof(int));
    if (tinyValid)
    {
        CUDA_ALLOC(lib.d_tinyValid, static_cast<size_t>(N));
    }
    if (lbpValid)
    {
        CUDA_ALLOC(lib.d_lbpValid, static_cast<size_t>(N));
    }
    }
    {
    PhaseTimer timer(timings ? &timings->uploadMs : nullptr);
    CUDA_UPLOAD(lib.d_lab,  h_lab,  N * 3 * sizeof(double));
    CUDA_UPLOAD(lib.d_grid, h_grid, N * 192 * sizeof(float));
    CUDA_UPLOAD(lib.d_tiny, h_tiny, N * 256);
    CUDA_UPLOAD(lib.d_edge, h_edge, N * sizeof(double));
    CUDA_UPLOAD(lib.d_lbp,  h_lbp,  N * 256 * sizeof(float));
    CUDA_UPLOAD(lib.d_use,  h_use,  N * sizeof(int));
    if (tinyValid)
    {
        CUDA_UPLOAD(lib.d_tinyValid, tinyValid, static_cast<size_t>(N));
    }
    if (lbpValid)
    {
        CUDA_UPLOAD(lib.d_lbpValid, lbpValid, static_cast<size_t>(N));
    }
    }
    lib.count = N;
    if (timings)
    {
        timings->residentBytes = static_cast<size_t>(N) *
            (4 * sizeof(double) + 448 * sizeof(float) + 256 + sizeof(int) +
             (tinyValid ? 1 : 0) + (lbpValid ? 1 : 0));
        timings->uploadBytes += timings->residentBytes;
    }
    return true;
}

void freeLibrary(GpuLibrary& lib)
{
    if (lib.d_lab)  { cudaFree(lib.d_lab);  lib.d_lab  = nullptr; }
    if (lib.d_grid) { cudaFree(lib.d_grid); lib.d_grid = nullptr; }
    if (lib.d_tiny) { cudaFree(lib.d_tiny); lib.d_tiny = nullptr; }
    if (lib.d_edge) { cudaFree(lib.d_edge); lib.d_edge = nullptr; }
    if (lib.d_lbp)  { cudaFree(lib.d_lbp);  lib.d_lbp  = nullptr; }
    if (lib.d_use)  { cudaFree(lib.d_use);  lib.d_use  = nullptr; }
    if (lib.d_tinyValid)
    {
        cudaFree(lib.d_tinyValid);
        lib.d_tinyValid = nullptr;
    }
    if (lib.d_lbpValid)
    {
        cudaFree(lib.d_lbpValid);
        lib.d_lbpValid = nullptr;
    }
    lib.count = 0;
}

int matchAgainstLibrary(
    double tL, double tA, double tB,
    const float* tileGrid, const std::uint8_t* tileTiny,
    double tileEdge, const float* tileLBP,
    const GpuLibrary& lib,
    double labW, double gridW, double tinyW, double edgeW, double lbpW,
    double usePenalty)
{
    int N = lib.count;
    if (!hasValidLibrary(lib)) return -1;

    // 上传 tile 特征
    DeviceBuffer<float> d_tileGrid;
    DeviceBuffer<std::uint8_t> d_tileTiny;
    DeviceBuffer<float> d_tileLBP;
    if (!CUDA_OK(d_tileGrid.allocate(192 * sizeof(float)))) return -1;
    if (!CUDA_OK(d_tileTiny.allocate(256))) return -1;
    if (!CUDA_OK(d_tileLBP.allocate(256 * sizeof(float)))) return -1;
    if (!CUDA_OK(cudaMemcpy(d_tileGrid.get(), tileGrid, 192 * sizeof(float), cudaMemcpyHostToDevice))) return -1;
    if (!CUDA_OK(cudaMemcpy(d_tileTiny.get(), tileTiny, 256, cudaMemcpyHostToDevice))) return -1;
    if (!CUDA_OK(cudaMemcpy(d_tileLBP.get(), tileLBP, 256 * sizeof(float), cudaMemcpyHostToDevice))) return -1;

    DeviceBuffer<double> d_scores;
    if (!CUDA_OK(d_scores.allocate(static_cast<std::size_t>(N) * sizeof(double)))) return -1;

    int blockSize = 256;
    int gridSize = (N + blockSize - 1) / blockSize;
    scoreKernel<<<gridSize, blockSize>>>(tL, tA, tB, d_tileGrid.get(), d_tileTiny.get(), tileEdge, d_tileLBP.get(),
                                         lib.d_lab, lib.d_grid, lib.d_tiny, lib.d_edge, lib.d_lbp, lib.d_use,
                                         lib.d_tinyValid, lib.d_lbpValid, N, labW, gridW, tinyW, edgeW, lbpW,
                                         usePenalty, d_scores.get());

    if (!CUDA_OK(cudaGetLastError())) return -1;
    if (!CUDA_OK(cudaDeviceSynchronize())) return -1;
    std::vector<double> scores(N);
    if (!CUDA_OK(cudaMemcpy(scores.data(), d_scores.get(), static_cast<std::size_t>(N) * sizeof(double), cudaMemcpyDeviceToHost))) return -1;

    int bestIdx = 0;
    for (int i = 1; i < N; ++i)
        if (scores[i] < scores[bestIdx]) bestIdx = i;
    return bestIdx;
}

void scoreIndices(
    double tL, double tA, double tB,
    const float* tileGrid, const std::uint8_t* tileTiny,
    double tileEdge, const float* tileLBP,
    const GpuLibrary& lib,
    const int* indices, int N,
    double labW, double gridW, double tinyW, double edgeW, double lbpW,
    double usePenalty,
    double* outScores)
{
    // 仅对 N 个候选评分，而非全库
    if (N <= 0) { return; }
    if (!outScores)
    {
        return;
    }
    fillFailedScores(outScores, N);
    if (!indices)
    {
        return;
    }
    if (!hasValidLibrary(lib)) { return; }

    // 上传 tile 特征
    DeviceBuffer<float> d_tileGrid;
    DeviceBuffer<std::uint8_t> d_tileTiny;
    DeviceBuffer<float> d_tileLBP;
    if (!CUDA_OK(d_tileGrid.allocate(192 * sizeof(float)))) return;
    if (!CUDA_OK(d_tileTiny.allocate(256))) return;
    if (!CUDA_OK(d_tileLBP.allocate(256 * sizeof(float)))) return;
    if (!CUDA_OK(cudaMemcpy(d_tileGrid.get(), tileGrid, 192 * sizeof(float), cudaMemcpyHostToDevice))) return;
    if (!CUDA_OK(cudaMemcpy(d_tileTiny.get(), tileTiny, 256, cudaMemcpyHostToDevice))) return;
    if (!CUDA_OK(cudaMemcpy(d_tileLBP.get(), tileLBP, 256 * sizeof(float), cudaMemcpyHostToDevice))) return;

    // 上传候选索引
    DeviceBuffer<int> d_indices;
    if (!CUDA_OK(d_indices.allocate(static_cast<std::size_t>(N) * sizeof(int)))) return;
    if (!CUDA_OK(cudaMemcpy(d_indices.get(), indices, static_cast<std::size_t>(N) * sizeof(int), cudaMemcpyHostToDevice))) return;

    // 仅分配 N 个评分的空间（而非 lib.count）
    DeviceBuffer<double> d_scores;
    if (!CUDA_OK(d_scores.allocate(static_cast<std::size_t>(N) * sizeof(double)))) return;

    int blockSize = 256;
    int gridSize = (N + blockSize - 1) / blockSize;
    scoreIndexedKernel<<<gridSize, blockSize>>>(
        tL, tA, tB, d_tileGrid.get(), d_tileTiny.get(), tileEdge, d_tileLBP.get(), lib.d_lab, lib.d_grid, lib.d_tiny,
        lib.d_edge, lib.d_lbp, lib.d_use, lib.d_tinyValid, lib.d_lbpValid, d_indices.get(), N, lib.count, labW, gridW,
        tinyW, edgeW, lbpW, usePenalty, d_scores.get());

    if (!CUDA_OK(cudaGetLastError())) return;
    if (!CUDA_OK(cudaDeviceSynchronize())) return;
    CUDA_OK(cudaMemcpy(outScores, d_scores.get(), static_cast<std::size_t>(N) * sizeof(double), cudaMemcpyDeviceToHost));
}

int matchWithIndices(
    double tL, double tA, double tB,
    const float* tileGrid, const std::uint8_t* tileTiny,
    double tileEdge, const float* tileLBP,
    const GpuLibrary& lib,
    const int* indices, int N,
    double labW, double gridW, double tinyW, double edgeW, double lbpW,
    double usePenalty)
{
    // 仅对 N 个候选评分
    if (N <= 0 || !indices || !hasValidLibrary(lib)) { return -1; }

    DeviceBuffer<float> d_tileGrid;
    DeviceBuffer<std::uint8_t> d_tileTiny;
    DeviceBuffer<float> d_tileLBP;
    DeviceBuffer<int> d_indices;
    if (!CUDA_OK(d_tileGrid.allocate(192 * sizeof(float)))) return -1;
    if (!CUDA_OK(d_tileTiny.allocate(256))) return -1;
    if (!CUDA_OK(d_tileLBP.allocate(256 * sizeof(float)))) return -1;
    if (!CUDA_OK(d_indices.allocate(static_cast<std::size_t>(N) * sizeof(int)))) return -1;
    if (!CUDA_OK(cudaMemcpy(d_tileGrid.get(), tileGrid, 192 * sizeof(float), cudaMemcpyHostToDevice))) return -1;
    if (!CUDA_OK(cudaMemcpy(d_tileTiny.get(), tileTiny, 256, cudaMemcpyHostToDevice))) return -1;
    if (!CUDA_OK(cudaMemcpy(d_tileLBP.get(), tileLBP, 256 * sizeof(float), cudaMemcpyHostToDevice))) return -1;
    if (!CUDA_OK(cudaMemcpy(d_indices.get(), indices, static_cast<std::size_t>(N) * sizeof(int), cudaMemcpyHostToDevice))) return -1;

    DeviceBuffer<double> d_scores;
    if (!CUDA_OK(d_scores.allocate(static_cast<std::size_t>(N) * sizeof(double)))) return -1;

    int blockSize = 256;
    int gridSize = (N + blockSize - 1) / blockSize;
    // 使用索引化 kernel，仅对候选集评分，不遍历全库
    scoreIndexedKernel<<<gridSize, blockSize>>>(
        tL, tA, tB, d_tileGrid.get(), d_tileTiny.get(), tileEdge, d_tileLBP.get(), lib.d_lab, lib.d_grid, lib.d_tiny,
        lib.d_edge, lib.d_lbp, lib.d_use, lib.d_tinyValid, lib.d_lbpValid, d_indices.get(), N, lib.count, labW, gridW,
        tinyW, edgeW, lbpW, usePenalty, d_scores.get());

    if (!CUDA_OK(cudaGetLastError())) return -1;
    if (!CUDA_OK(cudaDeviceSynchronize())) return -1;
    std::vector<double> scores(N);
    if (!CUDA_OK(cudaMemcpy(scores.data(), d_scores.get(), static_cast<std::size_t>(N) * sizeof(double), cudaMemcpyDeviceToHost))) return -1;

    // 在候选子集中找最优
    int bestSub = 0;
    for (int i = 1; i < N; ++i)
    {
        if (scores[i] < scores[bestSub]) { bestSub = i; }
    }
    return indices[bestSub];
}

// ============================================================
// 批量评分：复用连续显存，按预算限制每次 kernel 的小块数量
// ============================================================
bool scoreBatch(int totalTiles, const double *h_tileL, const double *h_tileA, const double *h_tileB,
                const float *h_tileGrid,        // [totalTiles * 192]，已扁平化
                const std::uint8_t *h_tileTiny, // [totalTiles * 256]
                const double *h_tileEdge,       // [totalTiles]
                const float *h_tileLBP,         // [totalTiles * 256]
                const int *h_indices,           // [totalTiles * N]，-1 表示无效候选
                int N, const GpuLibrary &lib, const double *h_labW, const double *h_gridW, const double *h_tinyW,
                const double *h_edgeW, const double *h_lbpW, double usePenalty, double *outScores, GpuTimings *timings,
                std::size_t temporaryBudget, ScoreWorkspace *workspace, float *fastScores)
{
    if (timings)
    {
        *timings = {};
    }
    if (totalTiles <= 0 || N <= 0 || totalTiles > std::numeric_limits<int>::max() / N
        || (!outScores && !fastScores) || !h_indices || !h_tileL || !h_tileA || !h_tileB || !h_tileGrid
        || !h_tileTiny || !h_tileEdge || !h_tileLBP || !h_labW || !h_gridW
        || !h_tinyW || !h_edgeW || !h_lbpW || !hasValidLibrary(lib))
    {
        return false;
    }
    if (!fastScores)
    {
        fillFailedScores(outScores, totalTiles * N);
    }
    std::size_t freeBytes = 0, totalBytes = 0;
    if (!CUDA_OK(cudaMemGetInfo(&freeBytes, &totalBytes)))
    {
        return false;
    }
    // 为驱动和其他工作区保留余量；即使 WDDM 报告较大的可用值，也限制临时评分显存。
    const size_t scalarBytes = fastScores ? sizeof(float) : sizeof(double);
    const std::size_t bytesPerTile = 9 * sizeof(double) + 192 * sizeof(float)
        + 256 + 256 * sizeof(float) + static_cast<std::size_t>(N) * (sizeof(int) + scalarBytes);
    const std::size_t budget = std::min<std::size_t>({temporaryBudget, 256ULL * 1024 * 1024, freeBytes / 2});
    int batchSize = static_cast<int>(std::min<std::size_t>(totalTiles, budget / bytesPerTile));
    if (batchSize < 1)
    {
        fprintf(stderr, "GPU scoring: insufficient temporary memory for one tile\n");
        return false;
    }
    ScoreWorkspace local;
    auto &storage = (workspace ? workspace : &local)->buffers->storage;
    if (storage.capacityBytes() > budget)
    {
        // 可用显存减少或调用方收紧预算时，旧容量不能绕过本次检查。
        storage.reset();
    }
    {
        PhaseTimer timer(timings ? &timings->allocationMs : nullptr);
        for (;;)
        {
            auto error = storage.allocate(static_cast<std::size_t>(batchSize) * bytesPerTile);
            if (error == cudaSuccess)
            {
                break;
            }
            if (error != cudaErrorMemoryAllocation || batchSize == 1)
            {
                CUDA_OK(error);
                return false;
            }
            // 只对分配不足重试；运行或传输错误不能悄悄切换到另一套评分算法。
            cudaGetLastError();
            batchSize = std::max(1, batchSize / 2);
        }
    }
    if (timings)
    {
        timings->peakTemporaryBytes = storage.capacityBytes();
        timings->uploadBytes = static_cast<std::size_t>(totalTiles) * (bytesPerTile - N * scalarBytes);
        timings->candidateUploadBytes = static_cast<std::size_t>(totalTiles) * N * sizeof(int);
        timings->downloadBytes = static_cast<std::size_t>(totalTiles) * N * (fastScores ? sizeof(float) : sizeof(double));
    }
    for (int first = 0; first < totalTiles; first += batchSize)
    {
        const int count = std::min(batchSize, totalTiles - first);
        const std::size_t work = static_cast<std::size_t>(count) * N;
        // 同一块连续显存按类型对齐排布，所有批次复用；末批只传有效元素。
        double* d_tileL = reinterpret_cast<double*>(storage.get());
        double* d_tileA = d_tileL + count;
        double* d_tileB = d_tileA + count;
        double* d_tileEdge = d_tileB + count;
        double* d_labW = d_tileEdge + count;
        double* d_gridW = d_labW + count;
        double* d_tinyW = d_gridW + count;
        double* d_edgeW = d_tinyW + count;
        double* d_lbpW = d_edgeW + count;
        double* d_scores = d_lbpW + count;
        float* d_tileGrid = reinterpret_cast<float*>(reinterpret_cast<uint8_t *>(d_scores) + work * scalarBytes);
        float* d_tileLBP = d_tileGrid + static_cast<std::size_t>(count) * 192;
        int* d_indices = reinterpret_cast<int*>(d_tileLBP + static_cast<std::size_t>(count) * 256);
        std::uint8_t* d_tileTiny = reinterpret_cast<std::uint8_t*>(d_indices + work);
        {
            PhaseTimer timer(timings ? &timings->uploadMs : nullptr);
            if (!CUDA_OK(cudaMemcpy(d_tileL, h_tileL + static_cast<std::size_t>(first) * 1,
                static_cast<std::size_t>(count) * 1 * sizeof(*d_tileL), cudaMemcpyHostToDevice)))
            {
                return false;
            }
            if (!CUDA_OK(cudaMemcpy(d_tileA, h_tileA + static_cast<std::size_t>(first) * 1,
                static_cast<std::size_t>(count) * 1 * sizeof(*d_tileA), cudaMemcpyHostToDevice)))
            {
                return false;
            }
            if (!CUDA_OK(cudaMemcpy(d_tileB, h_tileB + static_cast<std::size_t>(first) * 1,
                static_cast<std::size_t>(count) * 1 * sizeof(*d_tileB), cudaMemcpyHostToDevice)))
            {
                return false;
            }
            if (!CUDA_OK(cudaMemcpy(d_tileEdge, h_tileEdge + static_cast<std::size_t>(first) * 1,
                static_cast<std::size_t>(count) * 1 * sizeof(*d_tileEdge), cudaMemcpyHostToDevice)))
            {
                return false;
            }
            if (!CUDA_OK(cudaMemcpy(d_labW, h_labW + static_cast<std::size_t>(first) * 1,
                static_cast<std::size_t>(count) * 1 * sizeof(*d_labW), cudaMemcpyHostToDevice)))
            {
                return false;
            }
            if (!CUDA_OK(cudaMemcpy(d_gridW, h_gridW + static_cast<std::size_t>(first) * 1,
                static_cast<std::size_t>(count) * 1 * sizeof(*d_gridW), cudaMemcpyHostToDevice)))
            {
                return false;
            }
            if (!CUDA_OK(cudaMemcpy(d_tinyW, h_tinyW + static_cast<std::size_t>(first) * 1,
                static_cast<std::size_t>(count) * 1 * sizeof(*d_tinyW), cudaMemcpyHostToDevice)))
            {
                return false;
            }
            if (!CUDA_OK(cudaMemcpy(d_edgeW, h_edgeW + static_cast<std::size_t>(first) * 1,
                static_cast<std::size_t>(count) * 1 * sizeof(*d_edgeW), cudaMemcpyHostToDevice)))
            {
                return false;
            }
            if (!CUDA_OK(cudaMemcpy(d_lbpW, h_lbpW + static_cast<std::size_t>(first) * 1,
                static_cast<std::size_t>(count) * 1 * sizeof(*d_lbpW), cudaMemcpyHostToDevice)))
            {
                return false;
            }
            if (!CUDA_OK(cudaMemcpy(d_tileGrid, h_tileGrid + static_cast<std::size_t>(first) * 192,
                static_cast<std::size_t>(count) * 192 * sizeof(*d_tileGrid), cudaMemcpyHostToDevice)))
            {
                return false;
            }
            if (!CUDA_OK(cudaMemcpy(d_tileLBP, h_tileLBP + static_cast<std::size_t>(first) * 256,
                static_cast<std::size_t>(count) * 256 * sizeof(*d_tileLBP), cudaMemcpyHostToDevice)))
            {
                return false;
            }
            if (!CUDA_OK(cudaMemcpy(d_tileTiny, h_tileTiny + static_cast<std::size_t>(first) * 256,
                static_cast<std::size_t>(count) * 256 * sizeof(*d_tileTiny), cudaMemcpyHostToDevice)))
            {
                return false;
            }
            if (!CUDA_OK(cudaMemcpy(d_indices, h_indices + static_cast<std::size_t>(first) * N,
                static_cast<std::size_t>(count) * N * sizeof(*d_indices), cudaMemcpyHostToDevice)))
            {
                return false;
            }
        }
        {
            PhaseTimer timer(timings ? &timings->computeMs : nullptr);
            const int blockSize = 256;
            const int gridSize = static_cast<int>((work + blockSize - 1) / blockSize);
            if (fastScores)
            {
                const FastTileView view{d_tileL, d_tileA, d_tileB, d_tileEdge, d_tileGrid, d_tileLBP, d_tileTiny,
                                        d_labW, d_gridW, d_tinyW, d_edgeW, d_lbpW};
                fastScoreKernel<<<gridSize, blockSize>>>(view, lib, d_indices, N, work, reinterpret_cast<float *>(d_scores));
            }
            else
            {
                scoreBatchKernel<<<gridSize, blockSize>>>(
                    count, d_tileL, d_tileA, d_tileB, d_tileGrid, d_tileTiny, d_tileEdge, d_tileLBP, d_indices, N,
                    lib.d_lab, lib.d_grid, lib.d_tiny, lib.d_edge, lib.d_lbp, lib.d_use, lib.d_tinyValid, lib.d_lbpValid,
                    lib.count, d_labW, d_gridW, d_tinyW, d_edgeW, d_lbpW, usePenalty, d_scores);
            }
            if (!CUDA_OK(cudaGetLastError()) || !CUDA_OK(cudaDeviceSynchronize()))
            {
                return false;
            }
        }
        {
            PhaseTimer timer(timings ? &timings->downloadMs : nullptr);
            const size_t offset = size_t(first) * N;
            void *dest = fastScores ? static_cast<void *>(fastScores + offset) : static_cast<void *>(outScores + offset);
            if (!CUDA_OK(cudaMemcpy(dest, d_scores, work * (fastScores ? sizeof(float) : sizeof(double)), cudaMemcpyDeviceToHost)))
            {
                return false;
            }
        }
    }
    return true;
}

// ============================================================
// 已驻留特征的评分仍调用同一个 kernel，CPU 顺序选图只能在下载完成后开始。
// ============================================================
bool scoreDeviceBatch(const DeviceFeatureView &features, const double *l, const double *a, const double *b,
                      const double *edge, const int *indices, int N, const GpuLibrary &lib, const double *labW,
                      const double *gridW, const double *tinyW, const double *edgeW, const double *lbpW,
                      double usePenalty, double *scores, ScoreWorkspace &workspace, GpuTimings *timings,
                      size_t temporaryBudget, float *fastScores)
{
    if (timings)
    {
        *timings = {};
    }
    auto state = features.state.lock();
    auto *p = workspace.buffers->pipeline.get();
    if (!state || !p || state->generation != features.generation || features.first < 0 || features.count <= 0 ||
        features.first > state->ready || features.count > state->ready - features.first ||
        (p->compactOnly && !fastScores) || N != p->candidates || features.count > std::numeric_limits<int>::max() / N ||
        !l || !a || !b || !edge || !indices || !labW || !gridW || !tinyW || !edgeW || !lbpW || (!scores && !fastScores) ||
        !hasValidLibrary(lib) || state->bytes > p->residentBytes)
    {
        return false;
    }
    auto &storage = workspace.buffers->storage;
    size_t freeBytes = 0, totalBytes = 0;
    requireCuda(cudaMemGetInfo(&freeBytes, &totalBytes));
    // 仅在工作区回归注入时模拟显存余量，避免测试占满设备而影响其他任务。
    if (p->testFault == PipelineFault::FreeMemoryAtScoreCapacity)
    {
        freeBytes = storage.capacityBytes();
    }
    else if (p->testFault == PipelineFault::FreeMemoryBelowScoreCapacity)
    {
        freeBytes = storage.capacityBytes() - 1;
    }
    const size_t budget = std::min<size_t>(temporaryBudget, 256ULL * 1024 * 1024);
    // freeBytes 已扣除 storage；按准备阶段的一半余量规则，capacity <= (free + capacity) / 2
    // 等价于 capacity <= free。直接比较既避免重复扣除，也避免容量相加溢出。
    if (p->residentBytes > budget || storage.capacityBytes() > budget - p->residentBytes ||
        storage.capacityBytes() > freeBytes)
    {
        return false;
    }
    if (timings)
    {
        timings->pinnedBytes = workspace.pinnedBytes();
        timings->peakTemporaryBytes = storage.capacityBytes() + p->residentBytes;
        timings->residentBytes = p->residentBytes;
    }
    auto &transfer = p->transfer;
    StreamDrain drain(transfer.stream);
    for (int first = 0; first < features.count; first += p->maxTiles)
    {
        const int count = std::min(p->maxTiles, features.count - first);
        const size_t work = static_cast<size_t>(count) * N;
        const size_t featureFirst = static_cast<size_t>(features.first + first);
        auto *values = reinterpret_cast<double *>(p->staging.get());
        auto *hostScores = values + count * 9;
        // 准备为 FP32 的槽不能被兼容内核复用；尾批按实际条数布置索引。
        const size_t scoreBytes = work * (fastScores ? sizeof(float) : sizeof(double));
        auto *hostIndices = reinterpret_cast<int *>(reinterpret_cast<uint8_t *>(hostScores) + scoreBytes);
        const double *columns[] = {l, a, b, edge, labW, gridW, tinyW, edgeW, lbpW};
        for (int column = 0; column < 9; ++column)
        {
            std::memcpy(values + column * count, columns[column] + first, count * sizeof(double));
        }
        std::memcpy(hostIndices, indices + static_cast<size_t>(first) * N, work * sizeof(int));
        auto *device = reinterpret_cast<double *>(storage.get());
        auto *deviceScores = device + count * 9;
        auto *deviceIndices = reinterpret_cast<int *>(reinterpret_cast<uint8_t *>(deviceScores) + scoreBytes);
        transfer.mark(0);
        requireCuda(cudaMemcpyAsync(device, values, count * 9 * sizeof(double), cudaMemcpyHostToDevice,
                                    transfer.stream));
        requireCuda(cudaMemcpyAsync(deviceIndices, hostIndices, work * sizeof(int), cudaMemcpyHostToDevice,
                                    transfer.stream));
        if (p->testFault == PipelineFault::AfterUpload)
        {
            throw std::runtime_error("injected score failure after upload");
        }
        transfer.mark(1);
        const int blockSize = 256;
        if (fastScores)
        {
            const FastTileView view{device, device + count, device + count*2, device + count*3,
                state->grid + featureFirst*192, state->lbp + featureFirst*256, state->tiny + featureFirst*256,
                device + count*4, device + count*5, device + count*6, device + count*7, device + count*8};
            fastScoreKernel<<<static_cast<int>((work + 255)/256), 256, 0, transfer.stream>>>(
                view, lib, deviceIndices, N, work, reinterpret_cast<float *>(deviceScores));
        }
        else
        {
            scoreBatchKernel<<<static_cast<int>((work + blockSize - 1) / blockSize), blockSize, 0, transfer.stream>>>(
                count, device, device + count, device + count * 2, state->grid + featureFirst * 192,
                state->tiny + featureFirst * 256, device + count * 3, state->lbp + featureFirst * 256, deviceIndices, N,
                lib.d_lab, lib.d_grid, lib.d_tiny, lib.d_edge, lib.d_lbp, lib.d_use, lib.d_tinyValid, lib.d_lbpValid,
                lib.count, device + count * 4, device + count * 5, device + count * 6, device + count * 7,
                device + count * 8, usePenalty, deviceScores);
        }
        requireCuda(cudaGetLastError());
        transfer.mark(2);
        const size_t bytes = work * (fastScores ? sizeof(float) : sizeof(double));
        requireCuda(cudaMemcpyAsync(hostScores, deviceScores, bytes, cudaMemcpyDeviceToHost,
                                    transfer.stream));
        transfer.mark(3);
        if (p->testFault == PipelineFault::BeforeWait)
        {
            throw std::runtime_error("injected score failure before completion");
        }
        transfer.finish(timings);
        const size_t offset = size_t(first) * N;
        void *dest = fastScores ? static_cast<void *>(fastScores + offset) : static_cast<void *>(scores + offset);
        std::memcpy(dest, hostScores, bytes);
        if (timings)
        {
            timings->uploadBytes += count * 9 * sizeof(double) + work * sizeof(int);
            timings->candidateUploadBytes += work * sizeof(int);
            timings->downloadBytes += bytes;
        }
    }
    drain.complete();
    return true;
}

// ============================================================
// 运行时检测 CUDA 可用性
// ============================================================
CudaAvailability queryCudaAvailability(CudaProbeFault fault)
{
    CudaAvailability status;
    status.compiled = true;
    status.reason.clear();
    cudaError_t injected = cudaSuccess;
    switch (fault)
    {
    case CudaProbeFault::NoDevice: injected = cudaErrorNoDevice; break;
    case CudaProbeFault::Driver: injected = cudaErrorInsufficientDriver; break;
    case CudaProbeFault::KernelImage: injected = cudaErrorNoKernelImageForDevice; break;
    case CudaProbeFault::Runtime: injected = cudaErrorLaunchFailure; break;
    default: break;
    }
    if (!checkPreflight(injected, "injected probe", status))
    {
        return status;
    }
    int count = 0;
    // Some Windows runtimes cannot query driver details without nvcuda.dll.
    // Enumerate first, just as the former availability check did, so a machine
    // with no NVIDIA driver reaches CPU fallback without touching that API.
    if (!checkPreflight(cudaGetDeviceCount(&count), "device enumeration", status))
    {
        return status;
    }
    if (count == 0)
    {
        status.reason = "no CUDA device";
        return status;
    }
    cudaDeviceProp device{};
    if (!checkPreflight(cudaDriverGetVersion(&status.driverVersion), "driver", status) ||
        !checkPreflight(cudaRuntimeGetVersion(&status.runtimeVersion), "runtime", status) ||
        !checkPreflight(cudaGetDevice(&status.device), "current device", status) ||
        !checkPreflight(cudaGetDeviceProperties(&device, status.device), "device properties", status))
    {
        return status;
    }
    status.deviceName = device.name;
    char bus[32]{};
    if (cudaDeviceGetPCIBusId(bus, sizeof(bus), status.device) == cudaSuccess)
    {
        status.pciBus = bus;
    }
    status.major = device.major;
    status.minor = device.minor;
    // Reference every real entry point: one dummy kernel cannot prove that all
    // modules/template instantiations can load under lazy loading or PTX JIT.
    status.available =
        checkKernel(scoreKernel, 256, device, status, "scoreKernel") &&
        checkKernel(scoreIndexedKernel, 256, device, status, "scoreIndexedKernel") &&
        checkKernel(scoreBatchKernel, 256, device, status, "scoreBatchKernel") &&
        probeTemplateFeatures(device, status) && probeCompatibleFeatures(device, status) &&
        probeCompatibleScoring(device, status);
    return status;
}

bool isCudaAvailable()
{
    return queryCudaAvailability().available;
}

// ============================================================
// 从 tile ROI 批量提取特征（CPU resize → GPU kernel）
// 委托给 FeatureExtractorCuda::extractFeaturesRaw
// ============================================================
extern int extractTileFeatures(
    const uint8_t* h_tiles, int N, int imgW, int imgH,
    double* h_avgLAB, float* h_grid, uint8_t* h_tiny,
    double* h_edge, float* h_lbp)
{
    return mosaicraft::cuda::extractFeaturesRaw(
        h_tiles, N, imgW, imgH, h_avgLAB, h_grid, h_tiny, h_edge, h_lbp);
}

extern int extractTileFeatures(
    const uint8_t* h_tiles, int N,
    double* h_avgLAB, float* h_grid, uint8_t* h_tiny,
    double* h_edge, float* h_lbp)
{
    return mosaicraft::cuda::extractFeaturesRaw(
        h_tiles, N, h_avgLAB, h_grid, h_tiny, h_edge, h_lbp);
}

} // namespace cuda
} // namespace mosaicraft
