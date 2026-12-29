#pragma once

#include "compute/cuda/CudaBackend.h"
#include "compute/ComputeFeatures.h"
#include "core/library/storage/Database.h"
#include "core/runtime/WorkerPool.h"
#include <opencv2/core.hpp>
#include <array>

namespace mosaicraft
{
namespace cuda
{
using CompatibleFeature = compute::Feature;

struct CompatibleTimings
{
    GpuTimings gpu;
    double prepareMs = 0, cpuMs = 0;
    size_t images = 0, batches = 0;
};

// 通用核只替换整数统计；颜色转换及舍入继续使用 CPU 的 v6 语义，评分独立选择后端。
class CompatibleFeatureWorkspace
{
  public:
    CompatibleFeatureWorkspace();
    ~CompatibleFeatureWorkspace();
    CompatibleFeatureWorkspace(const CompatibleFeatureWorkspace &) = delete;
    CompatibleFeatureWorkspace &operator=(const CompatibleFeatureWorkspace &) = delete;

    // 预算包含调用方的 BGR 和输出数组，以及可见的 OpenCV 临时图；超预算时缩小批次。
    // false 只表示计算前资源不足。运行中 CUDA 错误必须抛出，不能静默重算。
    bool prepare(int width, int height, int maxImages, size_t hostBudget, bool statistics = false,
                 size_t deviceBudget = 256ULL * 1024 * 1024, PipelineFault fault = PipelineFault::None);
    // Optional fast-create path; leave the preallocated CUDA workspace intact if it cannot fit.
    bool prepareTarget(const cv::Mat &target, int tileW, int tileH, size_t extraHost, size_t extraDevice,
                       CompatibleTimings *timings = nullptr);
    int targetBatchRows(int first, int limit) const;
    int capacity() const;
    size_t hostBytes() const;
    size_t deviceBytes() const;
    void extract(const std::vector<cv::Mat> &images, std::vector<CompatibleFeature> &features,
                 WorkerPool &workers, const std::vector<ImageRecord *> &statistics = {},
                 CompatibleTimings *timings = nullptr, int firstTile = 0);

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace cuda
} // namespace mosaicraft
