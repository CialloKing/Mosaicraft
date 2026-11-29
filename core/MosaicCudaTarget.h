#pragma once

#include "MosaicEngine.h"
#include "compute/CudaBackend.h"

#include <chrono>
#include <cstdlib>
#include <string_view>

namespace mosaicraft::detail
{

inline std::string_view cudaTargetTrial()
{
    const auto *value = std::getenv("MOSAICRAFT_BENCH_CUDA_TARGET");
    return value ? value : "";
}

inline bool useDeviceTargetCanny(const MosaicEngine::Config &cfg, int major, int minor,
                                 int width, int height, int tiles, std::string_view trial)
{
    const bool qualifyTemplates = trial == "qualify-templates";
    if (trial == "legacy" || major != 8 || minor != 9 || cfg.outputMode != OutputMode::Image ||
        cfg.analyze || cfg.adaptiveWeights || (tiles < 14400 && !qualifyTemplates))
    {
        return false;
    }
    if (width == 180 && height == 320 && cfg.tileW == 9 && cfg.tileH == 16)
    {
        return true;
    }
    // 用同一二进制做配对，逐个尺寸确认收益后再扩大自动选择范围。
    return (qualifyTemplates || trial == "templates") &&
           ((width == 320 && height == 180 && cfg.tileW == 16 && cfg.tileH == 9) ||
            (width == 270 && height == 480 && cfg.tileW == 9 && cfg.tileH == 16));
}

inline bool prepareCudaTargetPipeline(cuda::FeatureWorkspace &features, cuda::ScoreWorkspace &scores,
                                      cuda::FeaturePipelineConfig options, bool requireDeviceCanny,
                                      int candidates, size_t scoreHostBudget, size_t scoreDeviceBudget,
                                      bool fastScore, cuda::GpuTimings &featureTimings, cuda::GpuTimings &scoreTimings,
                                      bool diagnose)
{
    auto prepare = [&]()
    {
        if (!features.preparePipeline(options, diagnose ? &featureTimings : nullptr) ||
            (requireDeviceCanny && options.target && features.needsHostPixels()))
        {
            return false;
        }
        const auto start = std::chrono::steady_clock::now();
        const bool ready = scores.preparePipeline(options.maxTiles, candidates, scoreHostBudget,
                                                  features.residentBytes(), scoreDeviceBudget,
                                                  cuda::PipelineFault::None, fastScore);
        scoreTimings.allocationMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        return ready;
    };
    bool ready = prepare();
    if (!ready && requireDeviceCanny && options.target)
    {
        // 还未传目标或启动内核，此时可恢复原同设备流水线。
        scores.resetPipeline();
        options.target = nullptr;
        options.deviceCanny = false;
        ready = prepare();
    }
    if (!ready)
    {
        // 同步路径需要回收所有已部分准备的资源。
        features.resetPipeline();
        scores.resetPipeline();
        featureTimings.pinnedBytes = featureTimings.residentBytes = featureTimings.pixelBytes = 0;
    }
    return ready;
}

}
