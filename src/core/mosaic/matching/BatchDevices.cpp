#include "BatchWork.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/features/FeatureUtils.h"
#include "core/mosaic/matching/MosaicCudaTarget.h"
#include "core/preview/PreviewEvaluation.h"
#include "core/runtime/RuntimeContext.h"
#include "compute/cuda/TemplateFeatureSizes.h"
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <sstream>
#include <string_view>

namespace mosaicraft
{
bool MosaicEngine::Generation::prepareBatchDevices(Database &db, const BatchIndex &index, const BatchLimits &budget,
                                                   BatchWork &work)
{
    const size_t deviceBudget = std::min(limits.deviceBytes, size_t(256ULL * 1024 * 1024));
    if (compatibleFeatures)
    {
        const size_t requestedRows = std::min<size_t>(batchRows, 256);
        const size_t hostRows = cpuMatchingBufferBytes(requestedRows, N);
        compatibleFeatures =
            hostRows < hostBudget && budget.scratch < hostBudget - hostRows &&
            work.compatible.prepare(featW, featH, static_cast<int>(requestedRows),
                                    hostBudget - hostRows - budget.scratch, false, deviceBudget, limits.featureFault);
        backends.features = compatibleFeatures ? FeatureBackend::CompatibleCuda : FeatureBackend::Cpu;
        if (compatibleFeatures)
        {
            batchRows = static_cast<size_t>(work.compatible.capacity());
            metrics.maximumBatchTiles = batchRows;
        }
        if (!compatibleFeatures)
        {
            if (cfg.backend == BackendPolicy::Cuda)
            {
                return runtime.fail("cuda_required", "required CUDA feature resources unavailable");
            }
            runtime.emit("warning", "cuda_resource_fallback",
                         "Generic CUDA resources unavailable; using CPU before extraction.");
            std::cout << "  Generic CUDA resources unavailable; using CPU before extraction." << std::endl;
        }
    }

    const auto prepareTileCache = [&]()
    {
        featureKey = tileFeatureKey(backends.features);
        reuseTileFeatures =
            engine.m_previewWorkspace->tileFeatures && engine.m_previewWorkspace->tileFeatureKey == featureKey;
        if (!reuseTileFeatures)
        {
            workspaceDrops += bool(engine.m_previewWorkspace->tileFeatures);
            engine.m_previewWorkspace->tileFeatures.reset();
            engine.m_previewWorkspace->tileFeatureKey.clear();
            newTileFeatures = PreviewCacheRows<PreviewTileFeatures>::create(totalTiles, PreviewCacheKind::Features,
                                                                            previewCache, featureMiss);
        }
    };
    if (engine.m_previewWorkspace && templateCuda)
    {
        // 先预约完整特征，再决定 GPU 流水线是否额外下载 Tiny/LBP。
        prepareTileCache();
    }
    const bool templateFeatureHit = templateCuda && reuseTileFeatures;
    if (templateCuda)
    {
        work.gpu.workspace = std::make_unique<cuda::FeatureWorkspace>(cfg.threads ? &work.featureWorkers : nullptr);
        work.gpu.scoreWorkspace = std::make_unique<cuda::ScoreWorkspace>();
        // 先预算并准备全部可选资源；计算开始后不能用同步重算掩盖异步错误。
        const size_t scoreRowBytes = 9 * sizeof(double) + checkedMatchProduct(N, sizeof(int) + budget.scalarBytes);
        while (batchRows > 1 && gpuMatchingBufferBytes(batchRows, featBytes, N, cfg.analyze) +
                                        std::min<size_t>(batchRows, 256) * 2072 + batchRows * scoreRowBytes +
                                        budget.scratch >
                                    hostBudget)
        {
            batchRows /= 2;
        }
        metrics.maximumBatchTiles = batchRows;
        if (gpuMatchingBufferBytes(batchRows, featBytes, N, cfg.analyze) + budget.scratch > hostBudget)
        {
            {
                std::ostringstream detail;
                detail << "Matching host budget cannot hold one CUDA tile.";
                runtime.fail("cuda_execution_failed", detail.str(), "");
            }
            return false;
        }
        const size_t hostRows = gpuMatchingBufferBytes(batchRows, featBytes, N, cfg.analyze, true);
        const size_t scoreHost = batchRows * scoreRowBytes;
        if (!templateFeatureHit && limits.cudaPipeline && hostRows + budget.scratch + scoreHost < hostBudget &&
            scoreRowBytes + budget.expansionDeviceReserve < deviceBudget)
        {
            cuda::FeaturePipelineConfig options;
            options.maxTiles = static_cast<int>(batchRows);
            options.width = featW;
            options.workers = cfg.threads;
            options.orderedGrid = MOSAICRAFT_TRIAL_CUDA_ORDERED_GRID && work.fastScore && !engine.m_previewWorkspace;
            options.sharedWorkers = budget.shareWorkers ? &work.featureWorkers : nullptr;
            const auto targetTrial = detail::cudaTargetTrial();
            const bool largeTarget =
                !target.resident().empty() && detail::useDeviceTargetCanny(cfg, featW, featH, totalTiles, targetTrial);
            if (((MOSAICRAFT_TRIAL_CUDA_TARGET && targetTrial != "legacy") || largeTarget) && work.fastScore &&
                !target.resident().empty() && !engine.m_previewWorkspace && !engine.m_preview &&
                !engine.m_selectionOptions.expand && cfg.tileW <= featW && cfg.tileH <= featH)
            {
                options.deviceCanny = largeTarget || MOSAICRAFT_TRIAL_CUDA_CANNY;
                options.target = target.resident().data;
                options.targetStep = target.resident().step;
                options.cols = target.cols;
                options.rows = target.rows;
                options.tileW = cfg.tileW;
                options.tileH = cfg.tileH;
            }
            options.height = featH;
            // 调整权重时，主机缓存需要完整特征以复用同步评分。
            options.downloadTiny = cfg.analyze || bool(newTileFeatures);
            options.downloadLbp = cfg.analyze || cfg.adaptiveWeights || bool(newTileFeatures);
            options.hostBudget = hostBudget - hostRows - budget.scratch - scoreHost;
            options.deviceBudget = deviceBudget - scoreRowBytes - budget.expansionDeviceReserve;
            work.pipeline = detail::prepareCudaTargetPipeline(
                *work.gpu.workspace, *work.gpu.scoreWorkspace, options, largeTarget, N, scoreHost,
                deviceBudget - budget.expansionDeviceReserve, work.fastScore, metrics.featureTimings,
                metrics.scoreTimings, cfg.benchmark);
            work.pinnedBytes = work.gpu.workspace->pinnedBytes() + work.gpu.scoreWorkspace->pinnedBytes();
        }
        if (work.pipeline && engine.m_selectionOptions.expand)
        {
            for (int i = 0; i < 2; ++i)
            {
                if (!work.gpu.expandedScores[i]->preparePipeline(1, i == 0 ? 300 : 600, 16 * 1024,
                                                                 work.gpu.workspace->residentBytes() +
                                                                     work.gpu.scoreWorkspace->pinnedBytes()))
                {
                    return runtime.fail("cuda_execution_failed", "cannot prepare expansion scoring workspace");
                }
            }
            // 这部分 pinned 暂存已包含在 selectionBytes 的额外预算中。
        }
    }

    if (!templateCuda || cfg.analyze)
    {
        const auto readStart = Clock::now();
        work.featureReader = std::make_unique<LibraryFeatureStore::Reader>(
            db, allRecords, index.readerBudget, templateCuda ? nullptr : &runtime,
            index.retained && !templateCuda ? &index.retained->features : nullptr);
        if (cfg.benchmark)
        {
            runtime.metric("featureReaderPrepareMs", Ms(Clock::now() - readStart).count());
        }
        if (index.retained)
        {
            runtime.metric("libraryFeatureRowsReused", work.featureReader->retainedRows());
        }
        if (!templateCuda)
        {
            metrics.msCPUFeatures += Ms(Clock::now() - readStart).count();
        }
    }
    if (backends.scoring == ScoreBackend::CompatibleCuda)
    {
        const auto allocationStart = Clock::now();
        // 先保留提取工作区；仅在连一行评分都放不下时缩小提取批次。
        const size_t scoreMinimum =
            2048 + 9 * sizeof(double) + size_t(N) * (sizeof(int) + budget.scalarBytes) + 8 + 3 * sizeof(int);
        size_t rows = std::min<size_t>(batchRows, 256);
        bool ready = false;
        for (;;)
        {
            const size_t hostRows =
                cpuMatchingBufferBytes(rows, N) + rows * N * (budget.scalarBytes + 2 * sizeof(int)) + budget.scratch;
            const size_t hostUsed = hostRows + work.compatible.hostBytes();
            const size_t remainingHost = hostUsed < hostBudget ? hostBudget - hostUsed : 0;
            const size_t remainingDevice =
                work.compatible.deviceBytes() < deviceBudget ? deviceBudget - work.compatible.deviceBytes() : 0;
            if (remainingHost >= scoreMinimum && remainingDevice >= scoreMinimum)
            {
                ready = work.compatibleScore.prepare(static_cast<int>(rows), N, dbCount, remainingHost, remainingDevice,
                                                     limits.scoreFault, &preflight, work.fastScore);
                break;
            }
            if (rows == 1)
            {
                break;
            }
            rows = std::max<size_t>(1, rows / 2);
            if (compatibleFeatures)
            {
                const size_t reserved = cpuMatchingBufferBytes(rows, N) + budget.scratch;
                compatibleFeatures =
                    reserved < hostBudget &&
                    work.compatible.prepare(featW, featH, static_cast<int>(rows), hostBudget - reserved, false,
                                            deviceBudget, limits.featureFault);
                backends.features = compatibleFeatures ? FeatureBackend::CompatibleCuda : FeatureBackend::Cpu;
                if (compatibleFeatures)
                {
                    rows = std::min(rows, size_t(work.compatible.capacity()));
                }
            }
        }
        metrics.scoreTimings.allocationMs += Ms(Clock::now() - allocationStart).count();
        if (ready)
        {
            batchRows = static_cast<size_t>(work.compatibleScore.capacity());
            work.pinnedBytes += work.compatibleScore.hostBytes();
            if ((MOSAICRAFT_TRIAL_GENERIC_TARGET || detail::cudaTargetTrial() == "generic") && work.fastScore &&
                compatibleFeatures && !target.resident().empty() && !engine.m_previewWorkspace && !engine.m_preview &&
                cfg.tileW <= featW && cfg.tileH <= featH)
            {
                const size_t usedHost = cpuMatchingBufferBytes(batchRows, N) +
                                        batchRows * N * (budget.scalarBytes + 2 * sizeof(int)) + budget.scratch +
                                        work.compatible.hostBytes() + work.compatibleScore.hostBytes();
                const size_t usedDevice = work.compatible.deviceBytes() + work.compatibleScore.deviceBytes();
                if (usedHost < hostBudget && usedDevice < deviceBudget)
                {
                    work.compatible.prepareTarget(target.resident(), cfg.tileW, cfg.tileH, hostBudget - usedHost,
                                                  deviceBudget - usedDevice, &work.compatibleTimings);
                }
            }
            engine.m_compatibleTemporaryBytes = work.compatible.deviceBytes() + work.compatibleScore.deviceBytes();
            // Reader 保留原来源校验及缺失标志，上传暂存按块复用，不复制整库到另一份主机数组。
            work.compatibleScore.uploadLibrary(allRecords, *work.featureReader, &metrics.libraryTimings);
            metrics.libraryReadStats = work.featureReader->stats();
        }
        else
        {
            if (cfg.backend == BackendPolicy::Cuda)
            {
                return runtime.fail("cuda_required", "required CUDA scoring resources unavailable");
            }
            backends.scoring = ScoreBackend::Cpu;
            runtime.emit("warning", "cuda_resource_fallback", work.compatibleScore.preparationFailure());
            // 评分准备失败不牺牲已经可用的提取能力。
            batchRows = compatibleFeatures ? size_t(work.compatible.capacity()) : batchRows;
            std::cout << "  Compatible CUDA scoring unavailable: "
                      << (rows == 1 && work.compatibleScore.capacity() == 0 &&
                                  std::string(work.compatibleScore.preparationFailure()) == "not prepared"
                              ? "combined host/device budget cannot hold one row"
                              : work.compatibleScore.preparationFailure())
                      << "; using CPU scoring." << std::endl;
        }
        metrics.maximumBatchTiles = batchRows;
    }
    if (portableRequested)
    {
        const size_t reserved = cpuMatchingBufferBytes(std::min<size_t>(batchRows, 256), N) + budget.scratch;
        work.portableFeatureReady =
            reserved < hostBudget &&
            work.portableFeatures.prepare(featW, featH, static_cast<int>(std::min<size_t>(batchRows, 256)),
                                          hostBudget - reserved, deviceBudget);
        if (!work.portableFeatureReady)
        {
            if (autoVulkan)
            {
                vulkanFallback = "Vulkan feature resources unavailable; using CPU before computation";
                return false;
            }
            return runtime.fail("gpu_required", "required GPU feature resources unavailable", "backend");
        }
        batchRows = std::min(batchRows, size_t(work.portableFeatures.capacity()));
        if (cfg.scoreMode == ScoreMode::Fast)
        {
            const size_t remaining = work.portableFeatures.deviceBytes() < deviceBudget
                                         ? deviceBudget - work.portableFeatures.deviceBytes()
                                         : 0;
            work.portableScoreReady =
                work.portableScores.prepare(static_cast<int>(batchRows), N, dbCount,
                                            hostBudget > work.portableFeatures.hostBytes() + reserved
                                                ? hostBudget - work.portableFeatures.hostBytes() - reserved
                                                : 0,
                                            remaining, !selection);
            if (!work.portableScoreReady)
            {
                if (autoVulkan)
                {
                    vulkanFallback = "Vulkan scoring resources unavailable; using CPU before computation";
                    return false;
                }
                return runtime.fail("gpu_required", "required GPU scoring resources unavailable", "backend");
            }
            batchRows = std::min(batchRows, size_t(work.portableScores.capacity()));
            work.portableScores.uploadLibrary(allRecords, *work.featureReader);
        }
        metrics.maximumBatchTiles = batchRows;
        runtime.metric("scoreModeFast", cfg.scoreMode == ScoreMode::Fast ? 1 : 0);
    }
    if (!templateCuda)
    {
        std::cout << "Feature backend: " << backendName(backends.features)
                  << "; scoring: " << backendName(backends.scoring) << "." << std::endl;
    }
    identifyScorer(backends.scoring == ScoreBackend::Cpu);
    runtime.backends(backendName(backends.features), backendName(backends.scoring));
    if (engine.m_previewWorkspace)
    {
        if (!templateCuda)
        {
            prepareTileCache();
        }
        runtime.metric("previewTileFeaturesReused", reuseTileFeatures ? 1 : 0);
    }
    if (engine.m_selectionOptions.expand && backends.scoring == ScoreBackend::CompatibleCuda)
    {
        return runtime.fail("invalid_argument", "experimental expansion supports CPU and template CUDA scoring");
    }
    return true;
}
} // namespace mosaicraft
