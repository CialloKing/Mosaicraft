#include "matching/BatchWork.h"
#include "core/BenchmarkTimer.h"
#include "core/DesktopPreviewMemory.h"
#include "core/FeatureUtils.h"
#include "core/MosaicCudaTarget.h"
#include "core/PreviewEvaluation.h"
#include "core/RuntimeContext.h"
#include "core/UnicodeIO.h"
#include "compute/cuda/TemplateFeatureSizes.h"
#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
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
    const auto preparationEnd = Clock::now();
    metrics.msPrep = Ms(preparationEnd - tStart).count();
    runtime.stage("building_index");
    if (canceled())
    {
        return runtime.fail("preview_canceled", "preview canceled");
    }
    if (engine.m_preview)
    {
        std::cout << "[Preview] Preparing the ANN index..." << std::endl;
    }
    const bool reuseIndex = engine.m_previewWorkspace && engine.m_previewWorkspace->index &&
                            engine.m_previewWorkspace->libraryFeatureKey == db.featureKey() && !includeUseCounts;
    auto annIndex = reuseIndex ? engine.m_previewWorkspace->index : std::make_shared<FeatureIndex>();
    const auto annDirectory = u8path(db.path()).parent_path() / "index";
    const auto annPath = pathToUtf8(annDirectory / "lib.ann196");
    // Only CPU and CUDA sessions were qualified; portable backends keep their original preview behavior.
    auto *indexSession = portableRequested ? nullptr : engine.m_indexSession;
    bool retainIndex = false, hotIndex = false;
    size_t readerBudget = limits.featureBytes;
    if (indexSession)
    {
        std::error_code ec;
        const auto disk = std::filesystem::file_size(u8path(annPath), ec);
        // 保守限制单个闲置图（序列化数据外还有锁、访问表与标签表），不在新任务旁保留第二份。
        retainIndex = !ec && disk <= limits.featureBytes / 6 && dbCount <= 100000;
        if (retainIndex)
        {
            // 图、访问表和标签映射的保守预留；剩余预算才能用作只读行缓存。
            readerBudget -= std::min<uint64_t>(readerBudget, disk * 2 + 8 * 1024 * 1024);
        }
        if (!retainIndex || indexSession->database != db.path() || indexSession->device != actualDevice)
        {
            *indexSession = {};
        }
        if (retainIndex && !reuseIndex && indexSession->index)
        {
            annIndex = std::move(indexSession->index);
        }
    }
    FeatureIndex::LoadTimings indexTimes;
    const auto indexStart = Clock::now();
    bool loaded = (reuseIndex && !indexSession) ||
                  annIndex->load(annPath, FeatureIndex::kDimension, allRecords, retainIndex ? &hotIndex : nullptr,
                                 cfg.benchmark ? &indexTimes : nullptr);
    metrics.msANNLoad = Ms(Clock::now() - indexStart).count();
    if (cfg.benchmark)
    {
        runtime.metric("annFingerprintMs", indexTimes.fingerprintMs);
        runtime.metric("annFileDigestMs", indexTimes.fileDigestMs);
        runtime.metric("annDeserializeMs", indexTimes.deserializeMs);
    }
    if (!loaded)
    {
        const auto buildStart = Clock::now();
        std::cout << "  building ANN index (196 dimensions)..." << (engine.m_preview ? "\n" : "") << std::flush;
        if (!annIndex->build(allRecords, &runtime))
        {
            releaseGpuLib();
            return runtime.fail("library_unavailable", "ANN index could not be built", "dbPath", dbPath);
        }
        std::error_code indexError;
        if (!engine.m_preview)
        {
            runtime.stage("saving_index");
            std::filesystem::create_directories(annDirectory, indexError);
            if (indexError || !annIndex->save(annPath))
            {
                runtime.emit("warning", "feature_cache_failed", "ANN cache could not be saved.", "dbPath", annPath);
            }
        }
        metrics.msANNBuild = Ms(Clock::now() - buildStart).count();
    }

    if (retainIndex)
    {
        indexSession->database = db.path();
        indexSession->device = actualDevice;
        indexSession->index = annIndex;
        runtime.metric("libraryIndexReused", hotIndex ? 1 : 0);
    }
    if (engine.m_previewWorkspace)
    {
        // 196 维索引按图库代际复用；超大图库仍沿用单次匹配的内存模型。
        if (!engine.m_previewWorkspace->catalog || engine.m_previewWorkspace->libraryPath != db.path() ||
            engine.m_previewWorkspace->libraryVersion != libraryVersion)
        {
            engine.m_previewWorkspace->catalog = makePreviewCatalog(allRecords);
        }
        engine.m_previewWorkspace->index = dbCount <= 100000 ? annIndex : nullptr;
        engine.m_previewWorkspace->libraryPath = db.path();
        engine.m_previewWorkspace->libraryVersion = libraryVersion;
        engine.m_previewWorkspace->libraryFeatureKey = db.featureKey();
        runtime.metric("previewIndexReused", indexSession ? hotIndex : reuseIndex);
    }
    runtime.stage("matching");
    if (engine.m_preview)
    {
        reportMatching(0);
    }
    if (!templateCuda && static_cast<size_t>(dbCount) > readerBudget / LibraryFeatureStore::Reader::rowBytes)
    {
        // ANN 保留量会压缩读缓存，批次必须随实际预算下降才能在评分前固定所有候选。
        batchRows = std::min(batchRows, std::max<size_t>(1, readerBudget / LibraryFeatureStore::Reader::rowBytes / N));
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
    BatchWork work(*annIndex, featureWorkers, queryWorkers, gpu, fastScore, cpuGridAndMean, portableDevice);
    const size_t deviceBudget = std::min(limits.deviceBytes, size_t(256ULL * 1024 * 1024));
    if (compatibleFeatures)
    {
        const size_t requestedRows = std::min<size_t>(batchRows, 256);
        const size_t hostRows = cpuMatchingBufferBytes(requestedRows, N);
        compatibleFeatures =
            hostRows < hostBudget && scratch < hostBudget - hostRows &&
            work.compatible.prepare(featW, featH, static_cast<int>(requestedRows), hostBudget - hostRows - scratch,
                                    false, deviceBudget, limits.featureFault);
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
        work.gpu.workspace = std::make_unique<cuda::FeatureWorkspace>(cfg.threads ? &featureWorkers : nullptr);
        work.gpu.scoreWorkspace = std::make_unique<cuda::ScoreWorkspace>();
        // 先预算并准备全部可选资源；计算开始后不能用同步重算掩盖异步错误。
        const size_t scoreRowBytes = 9 * sizeof(double) + checkedMatchProduct(N, sizeof(int) + scalarBytes);
        while (batchRows > 1 && gpuMatchingBufferBytes(batchRows, featBytes, N, cfg.analyze) +
                                        std::min<size_t>(batchRows, 256) * 2072 + batchRows * scoreRowBytes + scratch >
                                    hostBudget)
        {
            batchRows /= 2;
        }
        metrics.maximumBatchTiles = batchRows;
        if (gpuMatchingBufferBytes(batchRows, featBytes, N, cfg.analyze) + scratch > hostBudget)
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
        if (!templateFeatureHit && limits.cudaPipeline && hostRows + scratch + scoreHost < hostBudget &&
            scoreRowBytes + expansionDeviceReserve < deviceBudget)
        {
            cuda::FeaturePipelineConfig options;
            options.maxTiles = static_cast<int>(batchRows);
            options.width = featW;
            options.workers = cfg.threads;
            options.orderedGrid = MOSAICRAFT_TRIAL_CUDA_ORDERED_GRID && fastScore && !engine.m_previewWorkspace;
            options.sharedWorkers = shareWorkers ? &featureWorkers : nullptr;
            const auto targetTrial = detail::cudaTargetTrial();
            const bool largeTarget =
                !target.resident().empty() && detail::useDeviceTargetCanny(cfg, featW, featH, totalTiles, targetTrial);
            if (((MOSAICRAFT_TRIAL_CUDA_TARGET && targetTrial != "legacy") || largeTarget) && fastScore &&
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
            options.hostBudget = hostBudget - hostRows - scratch - scoreHost;
            options.deviceBudget = deviceBudget - scoreRowBytes - expansionDeviceReserve;
            work.pipeline =
                detail::prepareCudaTargetPipeline(*work.gpu.workspace, *work.gpu.scoreWorkspace, options, largeTarget,
                                                  N, scoreHost, deviceBudget - expansionDeviceReserve, fastScore,
                                                  metrics.featureTimings, metrics.scoreTimings, cfg.benchmark);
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
            db, allRecords, readerBudget, templateCuda ? nullptr : &runtime,
            retainIndex && !templateCuda ? &indexSession->features : nullptr);
        if (cfg.benchmark)
        {
            runtime.metric("featureReaderPrepareMs", Ms(Clock::now() - readStart).count());
        }
        if (retainIndex)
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
            2048 + 9 * sizeof(double) + size_t(N) * (sizeof(int) + scalarBytes) + 8 + 3 * sizeof(int);
        size_t rows = std::min<size_t>(batchRows, 256);
        bool ready = false;
        for (;;)
        {
            const size_t hostRows =
                cpuMatchingBufferBytes(rows, N) + rows * N * (scalarBytes + 2 * sizeof(int)) + scratch;
            const size_t hostUsed = hostRows + work.compatible.hostBytes();
            const size_t remainingHost = hostUsed < hostBudget ? hostBudget - hostUsed : 0;
            const size_t remainingDevice =
                work.compatible.deviceBytes() < deviceBudget ? deviceBudget - work.compatible.deviceBytes() : 0;
            if (remainingHost >= scoreMinimum && remainingDevice >= scoreMinimum)
            {
                ready = work.compatibleScore.prepare(static_cast<int>(rows), N, dbCount, remainingHost, remainingDevice,
                                                     limits.scoreFault, &preflight, fastScore);
                break;
            }
            if (rows == 1)
            {
                break;
            }
            rows = std::max<size_t>(1, rows / 2);
            if (compatibleFeatures)
            {
                const size_t reserved = cpuMatchingBufferBytes(rows, N) + scratch;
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
            if ((MOSAICRAFT_TRIAL_GENERIC_TARGET || detail::cudaTargetTrial() == "generic") && fastScore &&
                compatibleFeatures && !target.resident().empty() && !engine.m_previewWorkspace && !engine.m_preview &&
                cfg.tileW <= featW && cfg.tileH <= featH)
            {
                const size_t usedHost = cpuMatchingBufferBytes(batchRows, N) +
                                        batchRows * N * (scalarBytes + 2 * sizeof(int)) + scratch +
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
        const size_t reserved = cpuMatchingBufferBytes(std::min<size_t>(batchRows, 256), N) + scratch;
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
        runtime.metric("featureReaderBudgetBytes", readerBudget);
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
