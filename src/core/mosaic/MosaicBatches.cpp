#include "matching/BatchWork.h"
#include "core/runtime/BenchmarkTimer.h"
#include "core/preview/PreviewEvaluation.h"
#include "core/runtime/RuntimeContext.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <sstream>
#include <utility>

namespace mosaicraft
{
void MosaicEngine::Generation::transposeGrid(const float *in, float *out)
{
    for (int i = 0; i < 64; ++i)
    {
        for (int c = 0; c < 3; ++c)
        {
            out[64 * c + i] = in[3 * i + c];
        }
    }
}

void MosaicEngine::Generation::startPrefetch(BatchWork &work, int next, int nextCount)
{
    if (work.prefetchWorkers && nextCount > 0)
    {
        work.preparedNext = false;
        // 只准备独立批次；候选筛选不读邻域、使用历史或 RNG。
        work.prefetchWorkers->start(1, [this, &work, next, nextCount](size_t)
        { work.preparedNext = prepareBatch(work, next, nextCount, work.ahead); });
    }
}

bool MosaicEngine::Generation::matchBatches(Database &db)
{
    auto &neighborhood = *neighbors;
    BatchIndex index;
    if (!prepareBatchIndex(db, index))
    {
        return false;
    }

    // 自动匹配的 CPU 特征、ANN 和基础评分依次执行，按实际批量共用一套工作池。
    const auto capacity = cpuLimit(cfg.threads);
    const auto queryThreads = cpuWorkers(batchRows, cfg.threads);
    const bool sharedSchedule = trialOptions.share < 0 ? bool(MOSAICRAFT_TRIAL_SCHEDULE) : trialOptions.share != 0;
    const bool wantPrefetch = trialOptions.prefetch < 0 ? bool(MOSAICRAFT_TRIAL_SCHEDULE) : trialOptions.prefetch != 0;
    const bool shareWorkers =
        queryThreads == 1 || (!portableRequested && (cfg.threads == 0 ? !cudaEnabled : sharedSchedule || wantPrefetch));
    // 顺序选图和预取协调各占一个执行位，按实际配额而非用户填写的上限预留。
    const bool overlap = wantPrefetch && shareWorkers && cfg.threads > 0 && capacity >= 4 && !selection &&
                         !engine.m_preview && !cfg.analyze && !engine.m_previewWorkspace &&
                         (templateCuda ? preflight.device == 0 : !cudaEnabled);
    const auto featureSlots = overlap ? std::min(queryThreads, capacity - 2) : queryThreads;
    WorkerPool featureWorkers(featureSlots);
    std::unique_ptr<WorkerPool> separateQueries;
    if (!shareWorkers)
    {
        separateQueries = std::make_unique<WorkerPool>(queryThreads);
    }
    WorkerPool &queryWorkers = separateQueries ? *separateQueries : featureWorkers;
    BatchWork::TemplateWorkspaces gpu;
    const size_t expansionDeviceReserve = engine.m_selectionOptions.expand ? 64 * 1024 : 0;
    if (engine.m_selectionOptions.expand)
    {
        gpu.expandedIndices.reserve(600);
        gpu.expandedErrors.reserve(600);
        for (auto &scores : gpu.expandedScores)
        {
            scores = std::make_unique<cuda::ScoreWorkspace>();
        }
    }
    const bool fastScore = cfg.scoreMode == ScoreMode::Fast && !selection;
    // 高候选的 14,400 格未通过单项墙钟门槛；只在已验证的较大任务及原生特征尺寸启用。
    const bool columnGrid = MOSAICRAFT_TRIAL_CPU_TILES && largeFastCpuImage && fastScore && totalTiles >= 57600 &&
                            featW == 180 && featH == 320;
    const auto cpuGridAndMean = columnGrid ? detail::gridAndMeanByColumns : detail::gridAndMean;
    const size_t scalarBytes = fastScore ? sizeof(float) : sizeof(double);
    const size_t rankBytes = pruneGrid ? size_t(rankLimit) * sizeof(double) : 0;
    const size_t selectionRowBytes = templateCuda && fastScore ? size_t(N) * sizeof(double) : 0;
    const size_t scratch = rankBytes + selectionRowBytes +
                           checkedMatchProduct(N, sizeof(int) + sizeof(std::pair<double, int>)) +
                           FeatureIndex::kDimension * sizeof(float);
    BatchWork work(*index.ann, featureWorkers, queryWorkers, gpu, fastScore, cpuGridAndMean, portableDevice);
    const BatchLimits budget{scratch, scalarBytes, expansionDeviceReserve, shareWorkers};
    if (!prepareBatchDevices(db, index, budget, work))
    {
        return false;
    }

    if (templateCuda && cfg.analyze)
    {
        work.libGrid4x4.resize(dbCount);
        for (int i = 0; i < dbCount; ++i)
        {
            downsampleGrid(allRecords[i].gridLab, work.libGrid4x4[i]);
        }
    }

    work.idxs.resize(N);
    work.scored.reserve(N);

    if (engine.m_previewWorkspace)
    {
        candidateKey = featureKey + ":" + db.path() + ":" + std::to_string(libraryVersion) + ":" + std::to_string(N);
        reuseCandidates =
            engine.m_previewWorkspace->candidates && engine.m_previewWorkspace->candidateKey == candidateKey;
        if (!reuseCandidates)
        {
            workspaceDrops += bool(engine.m_previewWorkspace->candidates);
            engine.m_previewWorkspace->candidates.reset();
            engine.m_previewWorkspace->candidateKey.clear();
            workspaceDrops += bool(engine.m_previewWorkspace->distances);
            engine.m_previewWorkspace->distances.reset();
            engine.m_previewWorkspace->distanceKey.clear();
            const auto entries = static_cast<uint64_t>(totalTiles) * N;
            if (entries > SIZE_MAX)
            {
                candidateMiss = PreviewCacheMiss::Size;
            }
            else
            {
                newCandidates = PreviewCacheRows<int>::create(
                    static_cast<size_t>(entries), PreviewCacheKind::Candidates, previewCache, candidateMiss);
            }
        }
        runtime.metric("previewCandidatesReused", reuseCandidates ? 1 : 0);
        if (!distanceKey.empty() && (reuseCandidates || newCandidates))
        {
            if (reuseCandidates)
            {
                reusedDistances = engine.m_previewWorkspace->distances.get();
            }
            if (!reusedDistances)
            {
                const auto entries = static_cast<uint64_t>(totalTiles) * N;
                if (entries <= SIZE_MAX)
                {
                    // 距离表与旧预览持有的加权评分共同计入评分预算。
                    newDistances = PreviewCacheRows<std::array<float, 5>>::create(
                        static_cast<size_t>(entries), PreviewCacheKind::Scores, previewCache, distanceMiss);
                }
                else
                {
                    distanceMiss = PreviewCacheMiss::Size;
                }
            }
        }
    }

    work.fastSelectionRow.resize(templateCuda && fastScore ? N : 0);
    work.planarLibrary.resize(trialOptions.planar ? dbCount : 0);

    if (trialOptions.planar)
    {
        for (int i = 0; i < dbCount; ++i)
        {
            transposeGrid(allRecords[i].gridLab.data(), work.planarLibrary[i].data());
        }
    }

    const size_t cpuWorkspace = scratch + work.compatible.hostBytes() + work.portableFeatures.hostBytes();
    const auto fitsCpuScores = [&](size_t rows)
    {
        return cpuWorkspace <= hostBudget &&
               cpuMatchingBufferBytes(rows, N) +
                       checkedMatchProduct(checkedMatchProduct(rows, N), scalarBytes + 2 * sizeof(int)) <=
                   hostBudget - cpuWorkspace;
    };
    if (backends.scoring == ScoreBackend::Cpu && !selection && queryWorkers.size() > 1)
    {
        while (batchRows > 1 && !fitsCpuScores(batchRows))
        {
            batchRows /= 2;
        }
        metrics.maximumBatchTiles = batchRows;
    }
    work.parallelBase = backends.scoring == ScoreBackend::Cpu && !selection && queryWorkers.size() > 1 &&
                        batchRows > 1 && fitsCpuScores(batchRows);

    // 扩搜会再次读取当前设备特征；下一批预取不能提前覆盖同一个工作区。
    const bool cpuOverlap = overlap && !cudaEnabled && work.parallelBase && fitsCpuScores(batchRows * 2);
    const bool gpuOverlap = templateCuda && capacity > 1 && (cfg.threads == 0 || overlap) &&
                            !engine.m_selectionOptions.expand && hostBudget >= scratch + work.pinnedBytes &&
                            gpuMatchingBufferBytes(batchRows, featBytes, N, cfg.analyze, work.pipeline) <=
                                (hostBudget - scratch - work.pinnedBytes) / 2;
    const bool prefetch = totalTiles > batchRows && (cpuOverlap || gpuOverlap);
    metrics.matchingPrefetch = prefetch;
    if (cfg.benchmark)
    {
        runtime.metric("featureWorkerSlots", featureWorkers.size());
        runtime.metric("annWorkerSlots", queryWorkers.size());
        runtime.metric("cpuBaseScoreWorkerSlots", work.parallelBase ? queryWorkers.size() : 0);
        runtime.metric("matchingBatchTiles", batchRows);
        runtime.metric("matchingPrefetch", prefetch);
        runtime.metric("matchingHostBudgetBytes", hostBudget);
        runtime.metric("featureReaderBudgetBytes", index.readerBudget);
        runtime.metric("neighborCacheSlots", trialOptions.slots);
        runtime.metric("neighborGridFilterBytes", neighborhood.filterBytes());
        runtime.metric("cpuColumnGrid", columnGrid);
    }

    if (prefetch)
    {
        work.prefetchWorkers = std::make_unique<WorkerPool>(1);
        if (cfg.benchmark)
        {
            runtime.metric("matchingPrefetchWorkerSlots", work.prefetchWorkers->size());
        }
    }
    if (canceled())
    {
        return runtime.fail("preview_canceled", "preview canceled");
    }
    const auto rowsAt = [&](int first)
    {
        const int limit = static_cast<int>(std::min<size_t>(batchRows, totalTiles - first));
        return work.compatible.targetBatchRows(first, limit);
    };
    if (!prepareBatch(work, 0, rowsAt(0), work.buffers))
    {
        return false;
    }
    std::cout << "Matching: ordered batches, max " << batchRows << " tiles" << (prefetch ? " (one batch ahead)" : "")
              << std::endl;
    for (int first = 0; first < totalTiles;)
    {
        const int count = rowsAt(first);
        const int next = first + count;
        const int nextCount = rowsAt(next);
        ++metrics.matchingBatches;
        const size_t scoreOffset = static_cast<size_t>(first) * N;
        if (newScores)
        {
            std::copy(work.buffers.indices.begin(), work.buffers.indices.end(),
                      newScores->indices.begin() + scoreOffset);
        }
        const bool ok = templateCuda ? scoreTemplateBatch(work, first, count, nextCount, scoreOffset)
                                     : scoreGenericBatch(work, first, count, nextCount, scoreOffset);
        if (!ok)
        {
            return false;
        }
        if (prefetch && nextCount > 0)
        {
            work.prefetchWorkers->wait();
            if (!work.preparedNext)
            {
                return false;
            }
        }
        const size_t temporary = work.featureReader ? work.featureReader->stats().temporaryPeakBytes : 0;
        metrics.matchingPeakBytes = std::max(
            metrics.matchingPeakBytes,
            selectionBytes + planarLibraryBytes + work.buffers.capacityBytes() + work.ahead.capacityBytes() +
                temporary + work.pinnedBytes + work.compatible.hostBytes() + rankBytes +
                work.fastSelectionRow.capacity() * sizeof(double) + work.idxs.capacity() * sizeof(int) +
                work.scored.capacity() * sizeof(std::pair<double, int>) + work.tileVector.capacity() * sizeof(float));
        if (canceled())
        {
            return runtime.fail("preview_canceled", "preview canceled");
        }
        first += count;
        reportMatching(first);
        if (nextCount > 0)
        {
            if (prefetch)
            {
                std::swap(work.buffers, work.ahead);
            }
            else if (!prepareBatch(work, first, nextCount, work.buffers))
            {
                return false;
            }
        }
    }
    if (portableRequested)
    {
        const auto features = work.portableFeatures.timings(), scoring = work.portableScores.timings();
        runtime.metric("gpuAllocationMs", features.allocationMs + scoring.allocationMs);
        runtime.metric("gpuUploadMs", features.uploadMs + scoring.uploadMs);
        runtime.metric("gpuComputeWaitMs", features.computeMs + scoring.computeMs);
        runtime.metric("gpuDownloadMs", features.downloadMs + scoring.downloadMs);
        runtime.metric("gpuResidentBytes", double(features.residentBytes + scoring.residentBytes));
        runtime.metric("gpuPeakBufferBytes", double(features.peakResidentBytes + scoring.peakResidentBytes));
        runtime.metric("gpuLibraryResidentBytes", double(work.portableScores.libraryBytes()));
        runtime.metric("gpuSharedMemoryBytes",
                       portableDevice.integrated ? double(features.residentBytes + scoring.residentBytes) : 0);
        runtime.metric("gpuUploadBytes", double(features.uploadBytes + scoring.uploadBytes));
        runtime.metric("gpuDownloadBytes", double(features.downloadBytes + scoring.downloadBytes));
    }
    runtime.metric("wideHistoryRows", static_cast<double>(work.wideHistoryRows));
    if (cfg.benchmark && trialOptions.reuseTiles)
    {
        runtime.metric("identicalTileHits", work.identicalHits);
        runtime.metric("identicalTileProbeMs", work.identicalProbeMs);
    }
    if (templateCuda && cfg.benchmark)
    {
        // 已处理的格数，而非请求的开关：预算不足仍可能使用主机 Canny。
        runtime.metric("deviceCannyTiles", double(metrics.featureTimings.deviceCannyTiles));
    }
    if (work.featureReader)
    {
        metrics.featureReadStats = work.featureReader->stats();
    }
    if (compatibleFeatures)
    {
        if (cfg.benchmark)
        {
            runtime.metric("genericFeatureUploadBytes", double(work.compatibleTimings.gpu.uploadBytes));
            runtime.metric("genericFeatureDownloadBytes", double(work.compatibleTimings.gpu.downloadBytes));
        }
        std::cout << "\n  Generic CUDA: " << work.compatibleTimings.images << " images, "
                  << work.compatibleTimings.batches << " batches; host/device buffers " << work.compatible.hostBytes()
                  << "/" << work.compatible.deviceBytes() << " bytes; preprocess " << work.compatibleTimings.prepareMs
                  << " ms, CPU completion " << work.compatibleTimings.cpuMs << " ms, device upload/compute/download "
                  << work.compatibleTimings.gpu.eventUploadMs << "/" << work.compatibleTimings.gpu.eventComputeMs << "/"
                  << work.compatibleTimings.gpu.eventDownloadMs << " ms" << std::endl;
    }
    if (backends.scoring == ScoreBackend::CompatibleCuda)
    {
        std::cout << "\n  Compatible CUDA scoring: " << engine.m_compatibleScoreTiles << " tiles; library "
                  << work.compatibleScore.libraryBytes() << " bytes, combined device temporary "
                  << engine.m_compatibleTemporaryBytes << " bytes; library upload " << metrics.libraryTimings.uploadMs
                  << " ms, score packing/copy " << metrics.scoreTimings.uploadMs + metrics.scoreTimings.downloadMs
                  << " ms, device upload/kernel/download " << metrics.scoreTimings.eventUploadMs << "/"
                  << metrics.scoreTimings.eventComputeMs << "/" << metrics.scoreTimings.eventDownloadMs << " ms"
                  << std::endl;
    }
    if (newScores || newDistances)
    {
        BenchmarkTimer timer(cfg.benchmark, featureVerifyMs);
        const bool verified = sourceVersion == db.featureKey();
        publishScores = newScores && verified;
        publishDistances = newDistances && verified;
        if (!verified)
        {
            scoreMiss = PreviewCacheMiss::SourceVersion;
            distanceMiss = scoreMiss;
        }
    }
    if (!work.hasCandidates && !engine.m_preview)
    {
        {
            std::ostringstream detail;
            detail << "No candidates within --l-range; increase the brightness range.";
            runtime.fail("no_candidates", detail.str(), "lRange");
        }
        return false;
    }
    return true;
}
} // namespace mosaicraft
