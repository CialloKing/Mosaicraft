#pragma once

#include "CudaCropTuning.h"
#include "NormalizeService.h"
#include "SmartCrop.h"

#include <vector>

namespace mosaicraft::detail
{
struct CudaCropPipelinePolicy
{
    std::function<CudaCropMemory()> memory;
    std::function<bool()> primaryUsesCuda;
    std::function<void(std::size_t)> release;
    std::function<void(bool)> deferPrimaryFault;
    std::function<void()> retryPrimary;
    std::function<void(const SmartCropError &)> stopCuda;
    std::function<void()> checkCanceled;
};

struct CudaCropPipelineStats
{
    int peak = 0, limit = 1;
    std::size_t memoryThrottles = 0, retries = 0, deviceFaults = 0;
};

void runCudaCropPipeline(std::vector<ImageNormalizer> &normalizers, std::size_t count,
                         const std::function<NormalizePaths(std::size_t)> &paths, const std::function<void(bool)> &complete,
                         ImageNormalizer::StandaloneTimings &timings, const CudaCropPipelinePolicy &policy,
                         CudaCropPipelineStats &stats, CudaCropTuner *tuner = nullptr,
                         std::size_t queueBytes = 256ull * 1024 * 1024);
}
