#include "MosaicGeneration.h"
#include "core/BenchmarkTimer.h"
#include "core/DesktopPreviewMemory.h"
#include "core/FeatureExtractor.h"
#include "core/FeatureIndex.h"
#include "core/FeatureMatrix.h"
#include "core/FeatureUtils.h"
#include "core/LibraryFeatureStore.h"
#include "core/TileFeatures.h"
#include "core/IdenticalTiles.h"
#include "core/MosaicCudaTarget.h"
#include "core/PreviewEvaluation.h"
#include "core/RuntimeContext.h"
#include "core/UnicodeIO.h"
#include "core/WorkerPool.h"
#include "compute/portable/PortableCompute.h"
#include "compute/cuda/features/CompatibleFeatures.h"
#include "compute/cuda/scoring/CompatibleScoring.h"
#include "compute/cuda/TemplateFeatureSizes.h"

#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace mosaicraft
{
bool MosaicEngine::Generation::matchBatches(Database &db)
{
    auto &neighborhood = *neighbors;
    auto &rankBound = *rank;

    auto &analyzeScores = diagnostics.scores;
    auto &analyzeImageIds = diagnostics.imageIds;
    auto &analyzeLabD = diagnostics.lab;
    auto &analyzeGridD = diagnostics.grid;
    auto &analyzeEdgeD = diagnostics.edge;
    auto &analyzeGaps = diagnostics.gaps;
    auto &analyzeRanks = diagnostics.ranks;
    auto &analyzeAnnRanks = diagnostics.annRanks;
    auto &analyzeCat = diagnostics.categories;
    auto &analyzeGridCellSum = diagnostics.gridCells;
    auto &worstTiles = diagnostics.worstTiles;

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
    bool loaded = (reuseIndex && !indexSession) || annIndex->load(annPath, FeatureIndex::kDimension, allRecords,
                                               retainIndex ? &hotIndex : nullptr, cfg.benchmark ? &indexTimes : nullptr);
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
    const bool shareWorkers = queryThreads == 1 || (!portableRequested &&
        (cfg.threads == 0 ? !cudaEnabled : sharedSchedule || wantPrefetch));
    // 顺序选图和预取协调各占一个执行位，按实际配额而非用户填写的上限预留。
    const bool overlap = wantPrefetch && shareWorkers && cfg.threads > 0 && capacity >= 4 &&
        !selection && !engine.m_preview && !cfg.analyze && !engine.m_previewWorkspace &&
        (templateCuda ? preflight.device == 0 : !cudaEnabled);
    const auto featureSlots = overlap ? std::min(queryThreads, capacity - 2) : queryThreads;
    WorkerPool featureWorkers(featureSlots);
    std::unique_ptr<WorkerPool> separateQueries;
    if (!shareWorkers)
    {
        separateQueries = std::make_unique<WorkerPool>(queryThreads);
    }
    WorkerPool &queryWorkers = separateQueries ? *separateQueries : featureWorkers;
    std::unique_ptr<cuda::FeatureWorkspace> workspace;
    std::unique_ptr<cuda::ScoreWorkspace> scoreWorkspace;
    std::unique_ptr<cuda::ScoreWorkspace> expandedScores[2];
    std::vector<int> expandedIndices;
    std::vector<double> expandedErrors;
    const size_t expansionDeviceReserve = engine.m_selectionOptions.expand ? 64 * 1024 : 0;
    if (engine.m_selectionOptions.expand)
    {
        expandedIndices.reserve(600);
        expandedErrors.reserve(600);
        for (auto &scores : expandedScores)
        {
            scores = std::make_unique<cuda::ScoreWorkspace>();
        }
    }
    const bool fastScore = cfg.scoreMode == ScoreMode::Fast && !selection;
    // 高候选的 14,400 格未通过单项墙钟门槛；只在已验证的较大任务及原生特征尺寸启用。
    const bool columnGrid = MOSAICRAFT_TRIAL_CPU_TILES && largeFastCpuImage && fastScore &&
                            totalTiles >= 57600 && featW == 180 && featH == 320;
    const auto cpuGridAndMean = columnGrid ? detail::gridAndMeanByColumns : detail::gridAndMean;
    const size_t scalarBytes = fastScore ? sizeof(float) : sizeof(double);
    const size_t rankBytes = pruneGrid ? size_t(rankLimit) * sizeof(double) : 0;
    const size_t selectionRowBytes = templateCuda && fastScore ? size_t(N) * sizeof(double) : 0;
    const size_t scratch = rankBytes + selectionRowBytes + checkedMatchProduct(N, sizeof(int) + sizeof(std::pair<double, int>)) +
                           FeatureIndex::kDimension * sizeof(float);
    compute::FeatureWorkspace portableFeatures(portableDevice);
    compute::ScoreWorkspace portableScores(portableDevice);
    bool portableFeatureReady = false, portableScoreReady = false;
    cuda::CompatibleFeatureWorkspace compatible;
    cuda::CompatibleScoreWorkspace compatibleScore;
    const size_t deviceBudget = std::min(limits.deviceBytes, size_t(256ULL * 1024 * 1024));
    cuda::CompatibleTimings compatibleTimings;
    std::vector<cv::Mat> compatibleImages;
    std::vector<cuda::CompatibleFeature> compatibleValues;
    if (compatibleFeatures)
    {
        const size_t requestedRows = std::min<size_t>(batchRows, 256);
        const size_t hostRows = cpuMatchingBufferBytes(requestedRows, N);
        compatibleFeatures = hostRows < hostBudget && scratch < hostBudget - hostRows &&
            compatible.prepare(featW, featH, static_cast<int>(requestedRows),
                               hostBudget - hostRows - scratch, false, deviceBudget, limits.featureFault);
        backends.features = compatibleFeatures ? FeatureBackend::CompatibleCuda : FeatureBackend::Cpu;
        if (compatibleFeatures)
        {
            batchRows = static_cast<size_t>(compatible.capacity());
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
    bool pipeline = false;
    size_t pinnedBytes = 0;
    const auto prepareTileCache = [&]()
    {
        featureKey = tileFeatureKey(backends.features);
        reuseTileFeatures = engine.m_previewWorkspace->tileFeatures && engine.m_previewWorkspace->tileFeatureKey == featureKey;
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
        workspace = std::make_unique<cuda::FeatureWorkspace>(cfg.threads ? &featureWorkers : nullptr);
        scoreWorkspace = std::make_unique<cuda::ScoreWorkspace>();
        // 先预算并准备全部可选资源；计算开始后不能用同步重算掩盖异步错误。
        const size_t scoreRowBytes = 9 * sizeof(double) + checkedMatchProduct(N, sizeof(int) + scalarBytes);
        while (batchRows > 1 &&
               gpuMatchingBufferBytes(batchRows, featBytes, N, cfg.analyze) +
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
            const bool largeTarget = !target.resident().empty() && detail::useDeviceTargetCanny(cfg, featW, featH, totalTiles, targetTrial);
            if (((MOSAICRAFT_TRIAL_CUDA_TARGET && targetTrial != "legacy") || largeTarget) &&
                fastScore && !target.resident().empty() && !engine.m_previewWorkspace && !engine.m_preview &&
                !engine.m_selectionOptions.expand &&
                cfg.tileW <= featW && cfg.tileH <= featH)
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
            pipeline = detail::prepareCudaTargetPipeline(*workspace, *scoreWorkspace, options, largeTarget, N,
                scoreHost, deviceBudget - expansionDeviceReserve, fastScore, metrics.featureTimings,
                metrics.scoreTimings, cfg.benchmark);
            pinnedBytes = workspace->pinnedBytes() + scoreWorkspace->pinnedBytes();
        }
        if (pipeline && engine.m_selectionOptions.expand)
        {
            for (int i = 0; i < 2; ++i)
            {
                if (!expandedScores[i]->preparePipeline(1, i == 0 ? 300 : 600, 16 * 1024,
                                                       workspace->residentBytes() + scoreWorkspace->pinnedBytes()))
                {
                    return runtime.fail("cuda_execution_failed", "cannot prepare expansion scoring workspace");
                }
            }
            // 这部分 pinned 暂存已包含在 selectionBytes 的额外预算中。
        }
    }
    std::unique_ptr<LibraryFeatureStore::Reader> featureReader;
    if (!templateCuda || cfg.analyze)
    {
        const auto readStart = Clock::now();
        featureReader = std::make_unique<LibraryFeatureStore::Reader>(db, allRecords,
            readerBudget, templateCuda ? nullptr : &runtime,
            retainIndex && !templateCuda ? &indexSession->features : nullptr);
        if (cfg.benchmark)
        {
            runtime.metric("featureReaderPrepareMs", Ms(Clock::now() - readStart).count());
        }
        if (retainIndex)
        {
            runtime.metric("libraryFeatureRowsReused", featureReader->retainedRows());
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
        const size_t scoreMinimum = 2048 + 9 * sizeof(double) +
            size_t(N) * (sizeof(int) + scalarBytes) + 8 + 3 * sizeof(int);
        size_t rows = std::min<size_t>(batchRows, 256);
        bool ready = false;
        for (;;)
        {
            const size_t hostRows = cpuMatchingBufferBytes(rows, N) +
                rows * N * (scalarBytes + 2 * sizeof(int)) + scratch;
            const size_t hostUsed = hostRows + compatible.hostBytes();
            const size_t remainingHost = hostUsed < hostBudget ? hostBudget - hostUsed : 0;
            const size_t remainingDevice = compatible.deviceBytes() < deviceBudget
                ? deviceBudget - compatible.deviceBytes() : 0;
            if (remainingHost >= scoreMinimum && remainingDevice >= scoreMinimum)
            {
                ready = compatibleScore.prepare(static_cast<int>(rows), N, dbCount, remainingHost,
                                                 remainingDevice, limits.scoreFault, &preflight, fastScore);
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
                compatibleFeatures = reserved < hostBudget &&
                    compatible.prepare(featW, featH, static_cast<int>(rows), hostBudget - reserved,
                                       false, deviceBudget, limits.featureFault);
                backends.features = compatibleFeatures ? FeatureBackend::CompatibleCuda : FeatureBackend::Cpu;
                if (compatibleFeatures)
                {
                    rows = std::min(rows, size_t(compatible.capacity()));
                }
            }
        }
        metrics.scoreTimings.allocationMs += Ms(Clock::now() - allocationStart).count();
        if (ready)
        {
            batchRows = static_cast<size_t>(compatibleScore.capacity());
            pinnedBytes += compatibleScore.hostBytes();
            if ((MOSAICRAFT_TRIAL_GENERIC_TARGET || detail::cudaTargetTrial() == "generic") &&
                fastScore && compatibleFeatures && !target.resident().empty() && !engine.m_previewWorkspace &&
                !engine.m_preview && cfg.tileW <= featW && cfg.tileH <= featH)
            {
                const size_t usedHost = cpuMatchingBufferBytes(batchRows, N) + batchRows * N *
                    (scalarBytes + 2 * sizeof(int)) + scratch + compatible.hostBytes() + compatibleScore.hostBytes();
                const size_t usedDevice = compatible.deviceBytes() + compatibleScore.deviceBytes();
                if (usedHost < hostBudget && usedDevice < deviceBudget)
                {
                    compatible.prepareTarget(target.resident(), cfg.tileW, cfg.tileH, hostBudget - usedHost,
                                             deviceBudget - usedDevice, &compatibleTimings);
                }
            }
            engine.m_compatibleTemporaryBytes = compatible.deviceBytes() + compatibleScore.deviceBytes();
            // Reader 保留原来源校验及缺失标志，上传暂存按块复用，不复制整库到另一份主机数组。
            compatibleScore.uploadLibrary(allRecords, *featureReader, &metrics.libraryTimings);
            metrics.libraryReadStats = featureReader->stats();
        }
        else
        {
            if (cfg.backend == BackendPolicy::Cuda)
            {
                return runtime.fail("cuda_required", "required CUDA scoring resources unavailable");
            }
            backends.scoring = ScoreBackend::Cpu;
            runtime.emit("warning", "cuda_resource_fallback", compatibleScore.preparationFailure());
            // 评分准备失败不牺牲已经可用的提取能力。
            batchRows = compatibleFeatures ? size_t(compatible.capacity()) : batchRows;
            std::cout << "  Compatible CUDA scoring unavailable: "
                      << (rows == 1 && compatibleScore.capacity() == 0 &&
                          std::string(compatibleScore.preparationFailure()) == "not prepared"
                          ? "combined host/device budget cannot hold one row"
                          : compatibleScore.preparationFailure()) << "; using CPU scoring." << std::endl;
        }
        metrics.maximumBatchTiles = batchRows;
    }
    if (portableRequested)
    {
        const size_t reserved = cpuMatchingBufferBytes(std::min<size_t>(batchRows, 256), N) + scratch;
        portableFeatureReady = reserved < hostBudget && portableFeatures.prepare(featW, featH,
            static_cast<int>(std::min<size_t>(batchRows, 256)), hostBudget - reserved, deviceBudget);
        if (!portableFeatureReady)
        {
            if (autoVulkan)
            {
                vulkanFallback = "Vulkan feature resources unavailable; using CPU before computation";
                return false;
            }
            return runtime.fail("gpu_required", "required GPU feature resources unavailable", "backend");
        }
        batchRows = std::min(batchRows, size_t(portableFeatures.capacity()));
        if (cfg.scoreMode == ScoreMode::Fast)
        {
            const size_t remaining = portableFeatures.deviceBytes() < deviceBudget
                ? deviceBudget - portableFeatures.deviceBytes() : 0;
            portableScoreReady = portableScores.prepare(static_cast<int>(batchRows), N, dbCount,
                hostBudget > portableFeatures.hostBytes() + reserved ? hostBudget - portableFeatures.hostBytes() - reserved : 0,
                remaining, !selection);
            if (!portableScoreReady)
            {
                if (autoVulkan)
                {
                    vulkanFallback = "Vulkan scoring resources unavailable; using CPU before computation";
                    return false;
                }
                return runtime.fail("gpu_required", "required GPU scoring resources unavailable", "backend");
            }
            batchRows = std::min(batchRows, size_t(portableScores.capacity()));
            portableScores.uploadLibrary(allRecords, *featureReader);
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
    std::vector<std::vector<float>> libGrid4x4;
    if (templateCuda && cfg.analyze)
    {
        libGrid4x4.resize(dbCount);
        for (int i = 0; i < dbCount; ++i)
        {
            downsampleGrid(allRecords[i].gridLab, libGrid4x4[i]);
        }
    }
    MatchingBuffers buffers;
    std::vector<float> tileVector;
    std::vector<int> idxs(N);
    std::vector<std::pair<double, int>> scored;
    scored.reserve(N);
    bool hasCandidates = false;
    MatchingBuffers ahead;
    if (engine.m_previewWorkspace)
    {
        candidateKey = featureKey + ":" + db.path() + ":" + std::to_string(libraryVersion) + ":" + std::to_string(N);
        reuseCandidates = engine.m_previewWorkspace->candidates && engine.m_previewWorkspace->candidateKey == candidateKey;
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
                newCandidates = PreviewCacheRows<int>::create(static_cast<size_t>(entries),
                                                              PreviewCacheKind::Candidates, previewCache, candidateMiss);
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
                    newDistances = PreviewCacheRows<std::array<float, 5>>::create(static_cast<size_t>(entries),
                        PreviewCacheKind::Scores, previewCache, distanceMiss);
                }
                else
                {
                    distanceMiss = PreviewCacheMiss::Size;
                }
            }
        }
    }
    std::vector<double> fastSelectionRow(templateCuda && fastScore ? N : 0);
    size_t wideHistoryRows = 0;
    const auto transposeGrid = [](const float *in, float *out)
    {
        for (int i = 0; i < 64; ++i)
        {
            for (int c = 0; c < 3; ++c)
            {
                out[64 * c + i] = in[3 * i + c];
            }
        }
    };
    FeatureMatrix<float, 192> planarLibrary(trialOptions.planar ? dbCount : 0);
    if (trialOptions.planar)
    {
        for (int i = 0; i < dbCount; ++i)
        {
            transposeGrid(allRecords[i].gridLab.data(), planarLibrary[i].data());
        }
    }
    const auto fastDistance = [&](const MatchingBuffers &batch, size_t tile, int index, size_t position,
                                  const LibraryFeatureStore::Reader::Row &features)
    {
        const auto d = compute::fp32Distances(batch, tile, allRecords[index], features,
            trialOptions.planar ? batch.planar[tile].data() : nullptr,
            trialOptions.planar ? planarLibrary[index].data() : nullptr);
        if (newDistances)
        {
            newDistances->data[position] = d;
        }
        return weightedFastScore(batch, tile, d);
    };
    const size_t cpuWorkspace = scratch + compatible.hostBytes() + portableFeatures.hostBytes();
    const auto fitsCpuScores = [&](size_t rows)
    {
        return cpuWorkspace <= hostBudget && cpuMatchingBufferBytes(rows, N) +
               checkedMatchProduct(checkedMatchProduct(rows, N), scalarBytes + 2 * sizeof(int)) <= hostBudget - cpuWorkspace;
    };
    if (backends.scoring == ScoreBackend::Cpu && !selection && queryWorkers.size() > 1)
    {
        while (batchRows > 1 && !fitsCpuScores(batchRows))
        {
            batchRows /= 2;
        }
        metrics.maximumBatchTiles = batchRows;
    }
    const bool parallelBase = backends.scoring == ScoreBackend::Cpu && !selection && queryWorkers.size() > 1 &&
                              batchRows > 1 && fitsCpuScores(batchRows);
    size_t identicalHits = 0;
    double identicalProbeMs = 0;
    auto prepare = [&](int first, int count, MatchingBuffers &buffers)
    {
        if (canceled())
        {
            return runtime.fail("preview_canceled", "preview canceled");
        }
        buffers.resize(count, featBytes, N, templateCuda, cfg.analyze, pipeline, fastScore);
        if (fastScore && (parallelBase || backends.scoring != ScoreBackend::Cpu))
        {
            buffers.fastScores.resize(size_t(count) * N);
        }
        else if (backends.scoring == ScoreBackend::CompatibleCuda || portableScoreReady || parallelBase)
        {
            buffers.scores.resize(size_t(count) * N);
        }
        auto &allTL = buffers.l;
        auto &allTA = buffers.a;
        auto &allTB = buffers.b;
        auto &allEdge = buffers.edge;
        auto &allGrid = buffers.grid;
        auto &allTiny = buffers.tiny;
        auto &allLBP = buffers.lbp;
        auto &allIndices = buffers.indices;
        auto &allScores = buffers.scores;
        auto &tileLabW = buffers.labW;
        auto &tileGridW = buffers.gridW;
        auto &tileTinyW = buffers.tinyW;
        auto &tileEdgeW = buffers.edgeW;
        auto &tileLbpW = buffers.lbpW;
        auto &tileGrid4x4 = buffers.grid4;
        const auto featureStart = Clock::now();
        std::vector<int> owners;
        if (trialOptions.reuseTiles && !target.resident().empty())
        {
            identicalHits += detail::identicalTileOwners(target.resident(), {cfg.tileW, cfg.tileH}, tilesX, first, count, owners);
            if (cfg.benchmark)
            {
                identicalProbeMs += Ms(Clock::now() - featureStart).count();
            }
        }
        if (reuseTileFeatures)
        {
            for (int local = 0; local < count; ++local)
            {
                const auto &row = engine.m_previewWorkspace->tileFeatures->data[first + local];
                allTL[local] = row.l;
                allTA[local] = row.a;
                allTB[local] = row.b;
                allEdge[local] = row.edge;
                std::copy(row.grid.begin(), row.grid.end(), allGrid[local].begin());
                std::copy(row.tiny.begin(), row.tiny.end(), allTiny[local].begin());
                std::copy(row.lbp.begin(), row.lbp.end(), allLBP[local].begin());
            }
        }
        else if (templateCuda)
        {
            // CUDA 沿用原有 256 张提取粒度；外层较大批次仍统一查询、评分和顺序选图。
            // 复用输入暂存，避免放大 kernel/暂存容量导致吞吐回退。
            if (pipeline)
            {
                workspace->beginBatch(count, first);
            }
            for (int piece = 0; piece < count;)
            {
                if (canceled())
                {
                    return runtime.fail("preview_canceled", "preview canceled");
                }
                const int limit = std::min(256, count - piece);
                const int pieceCount = pipeline ? workspace->pieceSize(first + piece, limit) : limit;
                auto *input = pipeline ? workspace->pipelineInput() : buffers.images.data();
                if (!pipeline || workspace->needsHostPixels())
                {
                    featureWorkers.run(
                        pieceCount,
                        [&](size_t local)
                        {
                            const int ti = first + piece + static_cast<int>(local);
                            cv::Mat roi = target.readTile(ti, {tilesX, tilesY}, task);
                            cv::Mat resized(featH, featW, CV_8UC3, input + local * featBytes);
                            cv::resize(roi, resized, cv::Size(featW, featH), 0, 0, cv::INTER_LINEAR);
                        });
                }
                if (pipeline)
                {
                    workspace->extract(piece, pieceCount, buffers.lab.data() + piece * 3, allGrid[piece].data(),
                                       allTiny[piece].data(), allEdge.data() + piece, allLBP[piece].data(),
                                       cfg.benchmark ? &metrics.featureTimings : nullptr);
                }
                else if (cuda::extractFeaturesRaw(input, pieceCount, featW, featH,
                                             buffers.lab.data() + piece * 3, allGrid[piece].data(),
                                             allTiny[piece].data(), allEdge.data() + piece, allLBP[piece].data(),
                                             workspace.get(), cfg.benchmark ? &metrics.featureTimings : nullptr) < 0)
                {
                    {
                        std::ostringstream detail;
                        detail << "GPU feature extraction failed.";
                        runtime.fail("cuda_execution_failed", detail.str());
                    }
                    return false;
                }
                piece += pieceCount;
            }
            for (int local = 0; local < count; ++local)
            {
                allTL[local] = buffers.lab[local * 3];
                allTA[local] = buffers.lab[local * 3 + 1];
                allTB[local] = buffers.lab[local * 3 + 2];
            }
        }
        else if (compatibleFeatures || portableFeatureReady)
        {
            compatibleImages.resize(count);
            featureWorkers.run(count, [&](size_t local)
            {
                const int ti = first + static_cast<int>(local);
                const auto roi = target.readTile(ti, {tilesX, tilesY}, task);
                cv::resize(roi, compatibleImages[local], cv::Size(featW, featH), 0, 0, cv::INTER_LINEAR);
            });
            if (portableFeatureReady)
            {
                portableFeatures.extract(compatibleImages, compatibleValues, featureWorkers);
            }
            else
            {
                compatible.extract(compatibleImages, compatibleValues, featureWorkers, {}, &compatibleTimings, first);
            }
            engine.m_compatibleFeatureImages += count;
            for (int local = 0; local < count; ++local)
            {
                const auto &feature = compatibleValues[local];
                allTL[local] = feature.lab[0];
                allTA[local] = feature.lab[1];
                allTB[local] = feature.lab[2];
                allEdge[local] = feature.edge;
                std::copy(feature.grid.begin(), feature.grid.end(), allGrid[local].data());
                std::copy(feature.tiny.begin(), feature.tiny.end(), allTiny[local].data());
                std::copy(feature.lbp.begin(), feature.lbp.end(), allLBP[local].data());
            }
        }
        else
        {
            featureWorkers.runChunks(count, trialOptions.featureGrain,
                               [&](size_t local)
                               {
                                   if (!owners.empty() && owners[local] != static_cast<int>(local))
                                   {
                                       return;
                                   }
                                   using Ns = std::chrono::nanoseconds;
                                   const int ti = first + static_cast<int>(local);
                                   cv::Mat roi = target.readTile(ti, {tilesX, tilesY}, task);
                                   const bool trial = MOSAICRAFT_TRIAL_CPU_TILES && fastScore;
                                   // 线程随本次任务收束；复用暂存但不缓存任何目标像素的计算结果。
                                   thread_local cv::Mat nativeScratch, labScratch, grayScratch, edgeScratch;
                                   cv::Mat nativeLocal, labLocal, grayLocal;
                                   auto &roiNative = trial ? nativeScratch : nativeLocal;
                                   auto t0 = cfg.benchmark ? Clock::now() : Clock::time_point{};
                                   cv::resize(roi, roiNative, cv::Size(featW, featH), 0, 0, cv::INTER_LINEAR);
                                   auto t1 = cfg.benchmark ? Clock::now() : Clock::time_point{};
                                   if (cfg.benchmark)
                                   {
                                       metrics.opResizeNs += std::chrono::duration_cast<Ns>(t1 - t0).count();
                                   }
                                   auto &lab = trial ? labScratch : labLocal;
                                   cv::cvtColor(roiNative, lab, cv::COLOR_BGR2Lab);
                                   // 快速路径把整图均值与 Grid 合算，因此应在颜色转换结束处切分计时。
                                   auto t2 = cfg.benchmark ? Clock::now() : Clock::time_point{};
                                   if (cfg.benchmark)
                                   {
                                       metrics.opLabNs += std::chrono::duration_cast<Ns>(t2 - t1).count();
                                   }
                                   cv::Scalar m = trial ? cpuGridAndMean(lab, allGrid[local].data()) : cv::mean(lab);
                                   allTL[local] = m[0];
                                   allTA[local] = m[1];
                                   allTB[local] = m[2];
                                   if (!trial)
                                   {
                                       allGrid[local] = computeGrid8x8FromLab(lab);
                                   }
                                   auto t3 = cfg.benchmark ? Clock::now() : Clock::time_point{};
                                   if (cfg.benchmark)
                                   {
                                       metrics.opGridNs += std::chrono::duration_cast<Ns>(t3 - t2).count();
                                   }
                                   auto &gray = trial ? grayScratch : grayLocal;
                                   cv::cvtColor(roiNative, gray, cv::COLOR_BGR2GRAY);
                                   if (trial)
                                   {
                                       cv::Mat tiny(16, 16, CV_8UC1, allTiny[local].data());
                                       cv::resize(gray, tiny, tiny.size(), 0, 0, cv::INTER_AREA);
                                   }
                                   else
                                   {
                                       allTiny[local] = computeTinyImageFromGray(gray);
                                   }
                                   auto t4 = cfg.benchmark ? Clock::now() : Clock::time_point{};
                                   if (cfg.benchmark)
                                   {
                                       metrics.opTinyNs += std::chrono::duration_cast<Ns>(t4 - t3).count();
                                   }
                                   if (trial)
                                   {
                                       cv::Canny(gray, edgeScratch, 60, 120);
                                       allEdge[local] = static_cast<double>(cv::countNonZero(edgeScratch)) / gray.total();
                                   }
                                   else
                                   {
                                       allEdge[local] = computeEdgeDensityFromGray(gray);
                                   }
                                   auto t5 = cfg.benchmark ? Clock::now() : Clock::time_point{};
                                   if (cfg.benchmark)
                                   {
                                       metrics.opEdgeNs += std::chrono::duration_cast<Ns>(t5 - t4).count();
                                   }
                                   if (trial)
                                   {
                                       detail::lbpInto(gray, allLBP[local].data(), MOSAICRAFT_TRIAL_LBP_SIMD);
                                   }
                                   else
                                   {
                                       allLBP[local] = computeLBPHistogramFromGray(gray);
                                   }
                                   auto t6 = cfg.benchmark ? Clock::now() : Clock::time_point{};
                                   if (cfg.benchmark)
                                   {
                                       metrics.opLbpNs += std::chrono::duration_cast<Ns>(t6 - t5).count();
                                   }
                               });
        }
        for (size_t i = 0; i < owners.size(); ++i)
        {
            const size_t from = owners[i];
            if (from != i)
            {
                allTL[i] = allTL[from];
                allTA[i] = allTA[from];
                allTB[i] = allTB[from];
                allEdge[i] = allEdge[from];
                std::copy_n(allGrid[from].data(), 192, allGrid[i].data());
                std::copy_n(allTiny[from].data(), 256, allTiny[i].data());
                std::copy_n(allLBP[from].data(), 256, allLBP[i].data());
            }
        }
        if (trialOptions.planar)
        {
            buffers.planar.resize(count);
            for (int local = 0; local < count; ++local)
            {
                transposeGrid(allGrid[local].data(), buffers.planar[local].data());
            }
        }
        if (newTileFeatures)
        {
            for (int local = 0; local < count; ++local)
            {
                auto &row = newTileFeatures->data[first + local];
                row.l = allTL[local];
                row.a = allTA[local];
                row.b = allTB[local];
                row.edge = allEdge[local];
                std::copy(allGrid[local].begin(), allGrid[local].end(), row.grid.begin());
                std::copy(allTiny[local].begin(), allTiny[local].end(), row.tiny.begin());
                std::copy(allLBP[local].begin(), allLBP[local].end(), row.lbp.begin());
            }
        }
        metrics.msFeat += Ms(Clock::now() - featureStart).count();
        if (canceled())
        {
            return runtime.fail("preview_canceled", "preview canceled");
        }
        const auto queryStart = Clock::now();
        const size_t candidateOffset = static_cast<size_t>(first) * N;
        const size_t candidateCount = static_cast<size_t>(count) * N;
        if (reuseCandidates)
        {
            std::copy_n(engine.m_previewWorkspace->candidates->data.begin() + candidateOffset, candidateCount,
                        allIndices.begin());
        }
        else
        {
            for (int local = 0; local < count; ++local)
            {
                auto *row = buffers.queries.data() + static_cast<size_t>(local) * FeatureIndex::kDimension;
                if (MOSAICRAFT_TRIAL_ANN_ROWS)
                {
                    writeTileVector(allTL[local], allTA[local], allTB[local], allGrid[local], allEdge[local], row);
                }
                else
                {
                    buildTileVector(allTL[local], allTA[local], allTB[local], allGrid[local], allTiny[local],
                                    allEdge[local], allLBP[local], tileVector);
                    std::copy(tileVector.begin(), tileVector.end(), row);
                }
            }
            annIndex->queryBatch(buffers.queries, N, allIndices, queryWorkers, MOSAICRAFT_TRIAL_ANN_ROWS, owners);
            if (newCandidates)
            {
                // 亮度阈值会变，缓存必须在原地过滤之前保存。
                std::copy_n(allIndices.begin(), candidateCount, newCandidates->data.begin() + candidateOffset);
            }
        }
        for (int local = 0; local < count; ++local)
        {
            for (int j = 0; j < N; ++j)
            {
                auto &index = allIndices[static_cast<size_t>(local) * N + j];
                filterCandidateLightness(index, allRecords, allTL[local], cfg.lRange);
                hasCandidates = hasCandidates || index >= 0;
            }
        }
        metrics.msANNQuery += Ms(Clock::now() - queryStart).count();
        std::fill(tileLabW.begin(), tileLabW.end(), defaultWeights[0]);
        std::fill(tileGridW.begin(), tileGridW.end(), defaultWeights[1]);
        std::fill(tileTinyW.begin(), tileTinyW.end(), defaultWeights[2]);
        std::fill(tileEdgeW.begin(), tileEdgeW.end(), defaultWeights[3]);
        std::fill(tileLbpW.begin(), tileLbpW.end(), defaultWeights[4]);
        if (cfg.adaptiveWeights)
        {
            for (int ti = 0; ti < count; ++ti)
            {
                const auto category = classifyTile(allEdge[ti], allGrid[ti], allLBP[ti]);
                const auto weights = adaptiveTileWeights(category, defaultWeights);
                tileLabW[ti] = weights[0];
                tileGridW[ti] = weights[1];
                tileTinyW[ti] = weights[2];
                tileEdgeW[ti] = weights[3];
                tileLbpW[ti] = weights[4];
                adaptiveSmoothCount += category == TileClass::Smooth;
                adaptiveEdgeCount += category == TileClass::Edge;
                adaptiveTextureCount += category == TileClass::Texture;
                adaptiveNormalCount += category == TileClass::Normal;
            }
        }

        if (templateCuda && cfg.adaptiveWeights)
        {
            for (int local = 0; local < count; ++local)
            {
                edgeDistribution.push_back(allEdge[local]);
                double entropy = 0;
                for (int k = 0; k < 256; ++k)
                {
                    float value = allLBP[local][k];
                    if (value > 0.0f)
                    {
                        entropy -= value * std::log2(value);
                    }
                }
                entropyDistribution.push_back(entropy);
            }
        }
        return true;
    };
    // 扩搜会再次读取当前设备特征；下一批预取不能提前覆盖同一个工作区。
    const bool cpuOverlap = overlap && !cudaEnabled && parallelBase && fitsCpuScores(batchRows * 2);
    const bool gpuOverlap = templateCuda && capacity > 1 && (cfg.threads == 0 || overlap) && !engine.m_selectionOptions.expand &&
                            hostBudget >= scratch + pinnedBytes &&
                            gpuMatchingBufferBytes(batchRows, featBytes, N, cfg.analyze, pipeline) <=
                                (hostBudget - scratch - pinnedBytes) / 2;
    const bool prefetch = totalTiles > batchRows && (cpuOverlap || gpuOverlap);
    metrics.matchingPrefetch = prefetch;
    if (cfg.benchmark)
    {
        runtime.metric("featureWorkerSlots", featureWorkers.size());
        runtime.metric("annWorkerSlots", queryWorkers.size());
        runtime.metric("cpuBaseScoreWorkerSlots", parallelBase ? queryWorkers.size() : 0);
        runtime.metric("matchingBatchTiles", batchRows);
        runtime.metric("matchingPrefetch", prefetch);
        runtime.metric("matchingHostBudgetBytes", hostBudget);
        runtime.metric("featureReaderBudgetBytes", readerBudget);
        runtime.metric("neighborCacheSlots", trialOptions.slots);
        runtime.metric("neighborGridFilterBytes", neighborhood.filterBytes());
        runtime.metric("cpuColumnGrid", columnGrid);
    }
    bool preparedNext = false;
    // 池必须在缓冲/prepare 之后创建，错误退出也会先等待预取线程，再销毁它引用的数据。
    std::unique_ptr<WorkerPool> prefetchWorkers;
    if (prefetch)
    {
        prefetchWorkers = std::make_unique<WorkerPool>(1);
        if (cfg.benchmark)
        {
            runtime.metric("matchingPrefetchWorkerSlots", prefetchWorkers->size());
        }
    }
    if (canceled())
    {
        return runtime.fail("preview_canceled", "preview canceled");
    }
    const auto rowsAt = [&](int first)
    {
        const int limit = static_cast<int>(std::min<size_t>(batchRows, totalTiles - first));
        return compatible.targetBatchRows(first, limit);
    };
    if (!prepare(0, rowsAt(0), buffers))
    {
        return false;
    }
    std::cout << "Matching: ordered batches, max " << batchRows << " tiles"
              << (prefetch ? " (one batch ahead)" : "") << std::endl;
    for (int first = 0; first < totalTiles;)
    {
        const int count = rowsAt(first);
        const int next = first + count;
        const int nextCount = rowsAt(next);
        ++metrics.matchingBatches;
        auto &allTL = buffers.l;
        auto &allTA = buffers.a;
        auto &allTB = buffers.b;
        auto &allEdge = buffers.edge;
        auto &allGrid = buffers.grid;
        auto &allTiny = buffers.tiny;
        auto &allLBP = buffers.lbp;
        auto &allIndices = buffers.indices;
        auto &allScores = buffers.scores;
        auto &tileLabW = buffers.labW;
        auto &tileGridW = buffers.gridW;
        auto &tileTinyW = buffers.tinyW;
        auto &tileEdgeW = buffers.edgeW;
        auto &tileLbpW = buffers.lbpW;
        auto &tileGrid4x4 = buffers.grid4;
        const size_t scoreOffset = static_cast<size_t>(first) * N;
        if (newScores)
        {
            std::copy(allIndices.begin(), allIndices.end(), newScores->indices.begin() + scoreOffset);
        }
        auto selectExperimental = [&](int local, int ti) -> bool
        {
            const auto initial = selection->inspect(ti);
            int queried = N, steps = 0;
            double expansionMs = 0;
            for (const int wanted : {300, 600})
            {
                if (!engine.m_selectionOptions.expand || wanted <= N || selection->inspect(ti).radius3Candidates >= 3)
                {
                    continue;
                }
                const auto expansionStart = Clock::now();
                const auto queryStart = Clock::now();
                const auto ids = annIndex->query(buffers.queries.data() + local * FeatureIndex::kDimension, wanted);
                expandedIndices.assign(wanted, -1);
                size_t added = 0;
                for (const int id : ids)
                {
                    const int index = annIndex->idToAllRecordsIndex(id);
                    if (index >= 0 && std::abs(allRecords[index].avgL - allTL[local]) <= cfg.lRange &&
                        !selection->contains(index))
                    {
                        expandedIndices[added++] = index;
                    }
                }
                metrics.msANNQuery += Ms(Clock::now() - queryStart).count();
                if (added)
                {
                    const auto scoreStart = Clock::now();
                    expandedErrors.resize(wanted);
                    if (templateCuda)
                    {
                        auto &extra = *expandedScores[wanted == 300 ? 0 : 1];
                        const bool ok = pipeline
                            ? cuda::scoreDeviceBatch(workspace->deviceView(local, 1), &allTL[local], &allTA[local],
                                &allTB[local], &allEdge[local], expandedIndices.data(), wanted, gpuLib,
                                &tileLabW[local], &tileGridW[local], &tileTinyW[local], &tileEdgeW[local],
                                &tileLbpW[local], 0, expandedErrors.data(), extra)
                            : cuda::scoreBatch(1, &allTL[local], &allTA[local], &allTB[local], allGrid[local].data(),
                                allTiny[local].data(), &allEdge[local], allLBP[local].data(), expandedIndices.data(),
                                wanted, gpuLib, &tileLabW[local], &tileGridW[local], &tileTinyW[local],
                                &tileEdgeW[local], &tileLbpW[local], 0, expandedErrors.data(), nullptr, 32 * 1024, &extra);
                        if (!ok)
                        {
                            return runtime.fail("cuda_execution_failed", "CUDA expansion scoring failed");
                        }
                        metrics.msGPUScore += Ms(Clock::now() - scoreStart).count();
                    }
                    else
                    {
                        featureReader->scoreBatches(expandedIndices.data(), added, false,
                            [&](size_t j, int index, const LibraryFeatureStore::Reader::Row &row)
                        {
                            expandedErrors[j] = cpuBaseScore(buffers, local, allRecords[index], row, 0);
                        });
                        metrics.msCPUScore += Ms(Clock::now() - scoreStart).count();
                    }
                    for (size_t j = 0; j < added; ++j)
                    {
                        selection->add(expandedIndices[j], expandedErrors[j]);
                    }
                }
                queried = wanted;
                ++steps;
                expansionMs += Ms(Clock::now() - expansionStart).count();
            }
            SelectionDiagnostic diagnostic;
            thread_local std::mt19937 rng(std::random_device{}());
            if (!engine.m_selectionOptions.spatial)
            {
                neighborhood.prepareTile(bestLibIdx, ti);
            }
            const int chosen = selection->choose(ti, cfg.topNRandom, engine.m_fixedSeed ? seededRng : rng, diagnostic);
            diagnostic.initialCandidates = initial.candidates;
            diagnostic.initialMinimum = initial.minimum;
            diagnostic.initialRadius3Candidates = initial.radius3Candidates;
            diagnostic.queried = queried;
            diagnostic.expansionSteps = steps;
            diagnostic.expansionMs = expansionMs;
            if (engine.m_selectionObserver)
            {
                (*engine.m_selectionObserver)[ti] = diagnostic;
            }
            if (chosen < 0)
            {
                ++noCandidateCount;
                return true;
            }
            bestLibIdx[ti] = chosen;
            hasCandidates = true;
            if (!engine.m_selectionOptions.spatial)
            {
                neighborhood.recordSelection(chosen);
            }
            return true;
        };
        const auto startPrefetch = [&]()
        {
            if (prefetch && nextCount > 0)
            {
                preparedNext = false;
                // 只准备独立批次；候选筛选不读邻域、使用历史或 RNG。
                prefetchWorkers->start(1, [&, next, nextCount](size_t)
                {
                    preparedNext = prepare(next, nextCount, ahead);
                });
            }
        };
        if (templateCuda)
        {
            const auto scoreStart = Clock::now();
            cuda::GpuTimings batchTimings;
            const bool scoredOnGpu = pipeline
                ? cuda::scoreDeviceBatch(workspace->deviceView(0, count), allTL.data(), allTA.data(), allTB.data(),
                                         allEdge.data(), allIndices.data(), N, gpuLib, tileLabW.data(),
                                         tileGridW.data(), tileTinyW.data(), tileEdgeW.data(), tileLbpW.data(),
                                         scoreUsePenalty, allScores.data(), *scoreWorkspace,
                                         cfg.benchmark ? &batchTimings : nullptr, 256ULL * 1024 * 1024,
                                         fastScore ? buffers.fastScores.data() : nullptr)
                : cuda::scoreBatch(count, allTL.data(), allTA.data(), allTB.data(), allGrid.data(), allTiny.data(),
                                  allEdge.data(), allLBP.data(), allIndices.data(), N, gpuLib, tileLabW.data(),
                                  tileGridW.data(), tileTinyW.data(), tileEdgeW.data(), tileLbpW.data(),
                                  scoreUsePenalty, allScores.data(), cfg.benchmark ? &batchTimings : nullptr,
                                  256ULL * 1024 * 1024, scoreWorkspace.get(),
                                  fastScore ? buffers.fastScores.data() : nullptr);
            if (!scoredOnGpu)
            {
                {
                    std::ostringstream detail;
                    detail << "GPU scoring failed; mosaic was not generated.";
                    runtime.fail("cuda_execution_failed", detail.str(), "");
                }
                return false;
            }
            metrics.scoreTimings.allocationMs += batchTimings.allocationMs;
            metrics.scoreTimings.uploadMs += batchTimings.uploadMs;
            metrics.scoreTimings.computeMs += batchTimings.computeMs;
            metrics.scoreTimings.downloadMs += batchTimings.downloadMs;
            metrics.scoreTimings.waitMs += batchTimings.waitMs;
            metrics.scoreTimings.eventUploadMs += batchTimings.eventUploadMs;
            metrics.scoreTimings.eventComputeMs += batchTimings.eventComputeMs;
            metrics.scoreTimings.eventDownloadMs += batchTimings.eventDownloadMs;
            metrics.scoreTimings.uploadBytes += batchTimings.uploadBytes;
            metrics.scoreTimings.candidateUploadBytes += batchTimings.candidateUploadBytes;
            metrics.scoreTimings.downloadBytes += batchTimings.downloadBytes;
            metrics.scoreTimings.pinnedBytes = std::max(metrics.scoreTimings.pinnedBytes, batchTimings.pinnedBytes);
            metrics.scoreTimings.peakTemporaryBytes =
                std::max(metrics.scoreTimings.peakTemporaryBytes, batchTimings.peakTemporaryBytes);
            metrics.msGPUScore += Ms(Clock::now() - scoreStart).count();
            startPrefetch();
            const auto selectionStart = Clock::now();
            if (cfg.analyze)
            {
                for (int local = 0; local < count; ++local)
                {
                    downsampleGrid(allGrid[local], tileGrid4x4[local]);
                }
            }
            for (int local = 0; local < count; ++local)
            {
                const int ti = first + local;
                const size_t rowOffset = static_cast<size_t>(local) * static_cast<size_t>(N);
                const int *indices = &allIndices[rowOffset];
                double *scores = fastScore ? fastSelectionRow.data() : &allScores[rowOffset];
                std::optional<RowHistory> history;
                if (fastScore)
                {
                    history.emplace(indices, N, allRecords, cfg.usePenalty);
                    wideHistoryRows += history->wide;
                    std::fill_n(scores, N, std::numeric_limits<double>::max());
                }
                if (selection)
                {
                    selection->clear();
                    for (int j = 0; j < N; ++j)
                    {
                        selection->add(indices[j], scores[j]);
                    }
                    if (!selectExperimental(local, ti))
                    {
                        return false;
                    }
                    continue;
                }
                // 统计有效候选数，跳过全为 -1 的 tile
                rankBound.reset();
                int validCount = 0;
                for (int j = 0; j < N; ++j)
                {
                    if (indices[j] >= 0)
                    {
                        validCount++;
                    }
                }
                if (validCount == 0)
                {
                    noCandidateCount++;
                    continue;
                }
                // 频次分级惩罚：1次轻微、2次中等、3+次重度（上限封顶）
                const auto neighborStart = cfg.benchmark ? Clock::now() : Clock::time_point{};
                neighborhood.prepareTile(bestLibIdx, ti);
                for (int j = 0; j < N; ++j)
                {
                    int libIdx = indices[j];
                    if (libIdx < 0 || libIdx >= static_cast<int>(allRecords.size()))
                    {
                        continue;
                    }
                    const double score = fastScore ? buffers.fastScores[rowOffset + j] : scores[j];
                    rememberMatchScore(scoreOffset + rowOffset + j, libIdx, score);
                    scores[j] = automaticScore(score, libIdx, history);
                    neighborhood.applyPenalty(scores[j], libIdx, bound);
                }
                // Top-N 随机选取：从前 topN 个最佳候选中随机选择
                // 8, 8 vs 4, 4 Grid 对比实验（--analyze 模式）
                if (cfg.benchmark)
                {
                    metrics.msNeighbor += Ms(Clock::now() - neighborStart).count();
                }
                if (cfg.analyze && validCount > 0)
                {
                    BenchmarkTimer analysisTimer(cfg.benchmark, metrics.msAnalysis);
                    double best4 = 1e30, best8 = 1e30;
                    int best4idx = -1, best8idx = -1;
                    for (int j = 0; j < N; ++j)
                    {
                        if (indices[j] < 0)
                        {
                            continue;
                        }
                        // GPU scores 基于 8x8 grid，4x4 分数 = 原分数 - 8x8 grid项 + 4x4 grid项
                        double grid8d = gridDistance8x8(allGrid[local], allRecords[indices[j]].gridLab, true);
                        double grid4d = gridDistance(tileGrid4x4[local], libGrid4x4[indices[j]]);
                        double score4 = scores[j] - defaultWeights[1] * grid8d + defaultWeights[1] * grid4d;
                        double score8 = scores[j]; // GPU , ,  8, 8
                        if (score4 < best4)
                        {
                            best4 = score4;
                            best4idx = indices[j];
                        }
                        if (score8 < best8)
                        {
                            best8 = score8;
                            best8idx = indices[j];
                        }
                    }
                    if (best4idx >= 0)
                    {
                        grid4Top1++;
                    }
                    if (best8idx >= 0)
                    {
                        grid8Top1++;
                    }
                    if (best4idx != best8idx)
                    {
                        top1Differ++;
                    }
                }

                const auto sortStart = cfg.benchmark ? Clock::now() : Clock::time_point{};
                std::iota(idxs.begin(), idxs.end(), 0);
                int topN = std::min(cfg.topNRandom, std::min(N, validCount));
                std::partial_sort(idxs.begin(), idxs.begin() + topN, idxs.end(),
                                  [&](int a, int b)
                                  {
                                      return scores[a] < scores[b];
                                  });
                if (cfg.benchmark)
                {
                    metrics.msSort += Ms(Clock::now() - sortStart).count();
                }
                thread_local std::mt19937 rng(std::random_device{}());
                int rankPos = std::uniform_int_distribution<int>(0, topN - 1)(
                    engine.m_fixedSeed ? seededRng : rng); // 随机选取 0-based 索引，存储时转为 rank-1
                int pick = idxs[rankPos];
                int chosenLibIdx = indices[pick];
                bestLibIdx[ti] = chosenLibIdx;
                rememberDecision(ti, chosenLibIdx, rankPos, topN);
                // --analyze: 记录每个 tile 的详细匹配数据，用于后续分析报告
                if (cfg.analyze)
                {
                    BenchmarkTimer analysisTimer(cfg.benchmark, metrics.msAnalysis);
                    const auto &rec = allRecords[chosenLibIdx];
                    double labD =
                        labDistance(allTL[local], allTA[local], allTB[local], rec.avgL, rec.avgA, rec.avgB);
                    double gridD = gridDistance8x8(allGrid[local], rec.gridLab, true);
                    const auto &features = featureReader->get(chosenLibIdx);
                    const auto *recTiny = features.tinyValid ? &features.tiny : nullptr;
                    const auto *recLBP = features.lbpValid ? &features.lbp : nullptr;
                    double tinyD = recTiny ? tinyMSE(allTiny[local], *recTiny) : 1.0;
                    double edgeD = std::abs(allEdge[local] - rec.edgeDensity);
                    double lbpD = recLBP ? lbpDistance(allLBP[local], *recLBP) : 1.0;
                    double totalW =
                        cfg.labWeight + cfg.gridWeight + cfg.tinyWeight + cfg.edgeWeight + cfg.lbpWeight;
                    double featScore = (cfg.labWeight * labD + cfg.gridWeight * gridD + cfg.tinyWeight * tinyD +
                                        cfg.edgeWeight * edgeD + cfg.lbpWeight * lbpD) /
                                       totalW;
                    analyzeScores.push_back(featScore);
                    worstTiles.remember(featScore, static_cast<int>(analyzeScores.size()) - 1, ti, allTL[local],
                                        allTA[local], allTB[local], allEdge[local], allGrid[local]);
                    analyzeImageIds.push_back(rec.id);
                    analyzeLabD.push_back(labD);
                    analyzeGridD.push_back(gridD);
                    analyzeEdgeD.push_back(edgeD);

                    // Top-K Gap: winner vs true best 的分数差距，衡量随机选取代价
                    double winnerScore = scores[pick];
                    double gap = 0.0;
                    if (validCount >= 2)
                    {
                        if (rankPos == 0) // winner , , ,
                        {
                            gap = scores[idxs[1]] - winnerScore;
                        }
                        else // 未选第一名时，gap 为正
                        {
                            gap = winnerScore - scores[idxs[0]];
                        }
                    }
                    analyzeGaps.push_back(gap);
                    analyzeRanks.push_back(rankPos + 1); // 1-based rank in sorted Top-N

                    // ANN rank: winner 在 ANN 返回列表中的位置 (-1=未找到, 0=Top1)
                    int annRank = -1;
                    for (int j = 0; j < N; ++j)
                    {
                        if (allIndices[static_cast<size_t>(local) * static_cast<size_t>(N) +
                                       static_cast<size_t>(j)] == chosenLibIdx)
                        {
                            annRank = j;
                            break;
                        }
                    }
                    analyzeAnnRanks.push_back(annRank);

                    // 记录 tile 分类（用于自适应权重分析）
                    int cat = 3; // Normal
                    if (allEdge[local] < 0.005)
                    {
                        double lSum = 0, lSq = 0;
                        for (int k = 0; k < 64; ++k)
                        {
                            double lv = allGrid[local][k * 3];
                            lSum += lv;
                            lSq += lv * lv;
                        }
                        double lVar = lSq / 64.0 - (lSum / 64.0) * (lSum / 64.0);
                        if (lVar < 100.0)
                        {
                            cat = 0; // Smooth
                        }
                    }
                    else if (allEdge[local] > 0.01)
                    {
                        cat = 1;
                    } // Edge
                    else
                    {
                        double lbpEnt = 0.0;
                        for (int k = 0; k < 256; ++k)
                        {
                            float v = allLBP[local][k];
                            if (v > 0.0f)
                            {
                                lbpEnt -= v * std::log2(v);
                            }
                        }
                        if (lbpEnt > 3.0)
                        {
                            cat = 2; // Texture
                        }
                    }
                    analyzeCat.push_back(cat);

                    // Grid 8x8 每个 cell 的 LAB 误差累计，用于分析网格匹配质量
                    for (int ci = 0; ci < 64; ++ci)
                    {
                        int off = ci * 3;
                        double dl = allGrid[local][off] / 255.0 - rec.gridLab[off] / 255.0;
                        double da = allGrid[local][off + 1] / 255.0 - rec.gridLab[off + 1] / 255.0;
                        double db = allGrid[local][off + 2] / 255.0 - rec.gridLab[off + 2] / 255.0;
                        analyzeGridCellSum[ci] += std::sqrt(dl * dl + da * da + db * db);
                    }
                }
                saveRecommendations(ti);
                neighborhood.recordSelection(chosenLibIdx);
            }

            metrics.msSelect += Ms(Clock::now() - selectionStart).count();
        }
        else
        {
            const bool gpuScoring = backends.scoring == ScoreBackend::CompatibleCuda || portableScoreReady;
            if (gpuScoring)
            {
                const auto scoreStart = Clock::now();
                if (portableScoreReady)
                {
                    portableScores.score(buffers, count, scoreUsePenalty, allScores.data(),
                                         fastScore ? buffers.fastScores.data() : nullptr);
                }
                else
                {
                    compatibleScore.score(buffers, count, scoreUsePenalty, allScores.data(), &metrics.scoreTimings,
                                          fastScore ? buffers.fastScores.data() : nullptr);
                }
                metrics.msGPUScore += Ms(Clock::now() - scoreStart).count();
                engine.m_compatibleScoreTiles += count;
            }
            const bool preparedFeatures = !gpuScoring && !selection && !reusedDistances && featureReader->capacity() >=
                std::min(allRecords.size(), allIndices.size());
            if (preparedFeatures)
            {
                const auto readStart = Clock::now();
                featureReader->prepare(allIndices);
                const double readMs = Ms(Clock::now() - readStart).count();
                metrics.msCPUFeatures += readMs;
                metrics.msSelect += readMs;
            }
            bool preparedScores = gpuScoring;
            if (parallelBase && (preparedFeatures || reusedDistances))
            {
                const auto start = Clock::now();
                queryWorkers.runChunks(count, trialOptions.scoreGrain, [&](size_t local)
                {
                    const size_t begin = local * N;
                    for (size_t pos = begin; pos < begin + N; ++pos)
                    {
                        const int index = allIndices[pos];
                        if (index < 0)
                        {
                            continue;
                        }
                        if (reusedDistances)
                        {
                            buffers.fastScores[pos] = weightedFastScore(buffers, local, reusedDistances->data[scoreOffset + pos]);
                        }
                        else if (fastScore)
                        {
                            buffers.fastScores[pos] = fastDistance(buffers, local, index, scoreOffset + pos,
                                                                  *featureReader->preparedRow(index));
                        }
                        else
                        {
                            allScores[pos] = cpuBaseScore(buffers, local, allRecords[index],
                                                          *featureReader->preparedRow(index), scoreUsePenalty);
                        }
                    }
                });
                preparedScores = true;
                metrics.msBaseScore += Ms(Clock::now() - start).count();
            }
            startPrefetch();
            const auto selectionStart = Clock::now();
            for (int local = 0; local < count; ++local)
            {
                const int ti = first + local;
                const size_t begin = static_cast<size_t>(local) * N;
                const int *indices = allIndices.data() + begin;
                if (selection)
                {
                    selection->clear();
                    if (gpuScoring)
                    {
                        for (int j = 0; j < N; ++j)
                        {
                            if (indices[j] >= 0)
                            {
                                selection->add(indices[j], allScores[begin + j]);
                            }
                        }
                    }
                    else
                    {
                        featureReader->scoreBatches(indices, N, false,
                            [&](size_t, int index, const LibraryFeatureStore::Reader::Row &row)
                        {
                            selection->add(index, cpuBaseScore(buffers, local, allRecords[index], row, 0));
                        });
                    }
                    if (!selectExperimental(local, ti))
                    {
                        return false;
                    }
                    continue;
                }
                rankBound.reset();
                scored.clear();
                {
                    BenchmarkTimer neighborTimer(cfg.benchmark, metrics.msNeighbor);
                    neighborhood.prepareTile(bestLibIdx, ti);
                }
                std::optional<RowHistory> history;
                if (fastScore)
                {
                    history.emplace(indices, N, allRecords, cfg.usePenalty);
                    wideHistoryRows += history->wide;
                }
                const auto scoreStart = cfg.benchmark ? Clock::now() : Clock::time_point{};
                const auto rankCandidate = [&](size_t j, int index, double score)
                {
                    rememberMatchScore(scoreOffset + begin + j, index, score);
                    double value = automaticScore(score, index, history);
                    BenchmarkTimer neighborTimer(cfg.benchmark, metrics.msNeighbor);
                    neighborhood.applyPenalty(value, index, bound);
                    scored.push_back({value, index});
                };
                if (preparedScores || reusedDistances)
                {
                    for (int j = 0; j < N; ++j)
                    {
                        const int index = indices[j];
                        if (index >= 0)
                        {
                            rankCandidate(j, index, fastScore
                                ? (preparedScores ? buffers.fastScores[begin + j]
                                    : weightedFastScore(buffers, local, reusedDistances->data[scoreOffset + begin + j]))
                                : allScores[begin + j]);
                        }
                    }
                }
                else
                {
                    // 扩展候选可能已淘汰本批特征行；实验分支独立处理，不会走到这里。
                    featureReader->scoreBatches(indices, N, preparedFeatures,
                        [&](size_t j, int index, const LibraryFeatureStore::Reader::Row &row)
                    {
                        const auto &record = allRecords[index];
                        rankCandidate(j, index, fastScore
                            ? fastDistance(buffers, local, index, scoreOffset + begin + j, row)
                            : cpuBaseScore(buffers, local, record, row, scoreUsePenalty));
                    });
                }
                if (cfg.benchmark)
                {
                    // 候选评分包含原有邻域惩罚；排序和最终选图另计。
                    metrics.msCPUScore += Ms(Clock::now() - scoreStart).count();
                }
                if (scored.empty())
                {
                    noCandidateCount++;
                    continue;
                }
                const int scoredCount = static_cast<int>(scored.size());
                const int topN = std::min(cfg.topNRandom, scoredCount);
                const auto sortStart = cfg.benchmark ? Clock::now() : Clock::time_point{};
                std::partial_sort(scored.begin(), scored.begin() + topN, scored.end());
                if (cfg.benchmark)
                {
                    metrics.msSort += Ms(Clock::now() - sortStart).count();
                }
                thread_local std::mt19937 rng2(std::random_device{}());
                const int rankPos = std::uniform_int_distribution<int>(0, topN - 1)(engine.m_fixedSeed ? seededRng : rng2);
                const int pickIdx = scored[rankPos].second;
                bestLibIdx[ti] = pickIdx;
                rememberDecision(ti, pickIdx, rankPos, topN);
                if (cfg.analyze)
                {
                    BenchmarkTimer analysisTimer(cfg.benchmark, metrics.msAnalysis);
                    const auto &w = allRecords[pickIdx];
                    const auto &winnerFeatures = featureReader->get(pickIdx);

                    // --analyze: 仅记录胜出者的匹配数据，每个 tile 一条记录

                    double wLabD = tileLabW[local] *
                                   labDistance(allTL[local], allTA[local], allTB[local], w.avgL, w.avgA, w.avgB);
                    double wGridD = tileGridW[local] * gridDistance8x8(allGrid[local], w.gridLab, true);
                    double wEdgeD = tileEdgeW[local] * std::abs(allEdge[local] - w.edgeDensity);
                    double wS =
                        wLabD + wGridD + wEdgeD +
                        tileTinyW[local] *
                            (winnerFeatures.tinyValid ? tinyMSE(allTiny[local], winnerFeatures.tiny) : 1.0) +
                        tileLbpW[local] *
                            (winnerFeatures.lbpValid ? lbpDistance(allLBP[local], winnerFeatures.lbp) : 1.0);
                    analyzeScores.push_back(wS);
                    worstTiles.remember(wS, static_cast<int>(analyzeScores.size()) - 1, ti, allTL[local],
                                        allTA[local], allTB[local], allEdge[local], allGrid[local]);
                    analyzeImageIds.push_back(w.id);
                    analyzeLabD.push_back(wLabD);
                    analyzeGridD.push_back(wGridD);
                    analyzeEdgeD.push_back(wEdgeD);
                }
                saveRecommendations(ti);
                neighborhood.recordSelection(pickIdx);
            }

            metrics.msSelect += Ms(Clock::now() - selectionStart).count();
        }
        if (prefetch && nextCount > 0)
        {
            prefetchWorkers->wait();
            if (!preparedNext)
            {
                return false;
            }
        }
        const size_t temporary = featureReader ? featureReader->stats().temporaryPeakBytes : 0;
        metrics.matchingPeakBytes = std::max(metrics.matchingPeakBytes, selectionBytes + planarLibraryBytes + buffers.capacityBytes() + ahead.capacityBytes() +
                                                            temporary + pinnedBytes + compatible.hostBytes() + rankBytes +
                                                            fastSelectionRow.capacity() * sizeof(double) +
                                                            idxs.capacity() * sizeof(int) +
                                                            scored.capacity() * sizeof(std::pair<double, int>) +
                                                            tileVector.capacity() * sizeof(float));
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
                std::swap(buffers, ahead);
            }
            else if (!prepare(first, nextCount, buffers))
            {
                return false;
            }
        }
    }
    if (portableRequested)
    {
        const auto features = portableFeatures.timings(), scoring = portableScores.timings();
        runtime.metric("gpuAllocationMs", features.allocationMs + scoring.allocationMs);
        runtime.metric("gpuUploadMs", features.uploadMs + scoring.uploadMs);
        runtime.metric("gpuComputeWaitMs", features.computeMs + scoring.computeMs);
        runtime.metric("gpuDownloadMs", features.downloadMs + scoring.downloadMs);
        runtime.metric("gpuResidentBytes", double(features.residentBytes + scoring.residentBytes));
        runtime.metric("gpuPeakBufferBytes", double(features.peakResidentBytes + scoring.peakResidentBytes));
        runtime.metric("gpuLibraryResidentBytes", double(portableScores.libraryBytes()));
        runtime.metric("gpuSharedMemoryBytes", portableDevice.integrated
            ? double(features.residentBytes + scoring.residentBytes) : 0);
        runtime.metric("gpuUploadBytes", double(features.uploadBytes + scoring.uploadBytes));
        runtime.metric("gpuDownloadBytes", double(features.downloadBytes + scoring.downloadBytes));
    }
    runtime.metric("wideHistoryRows", static_cast<double>(wideHistoryRows));
    if (cfg.benchmark && trialOptions.reuseTiles)
    {
        runtime.metric("identicalTileHits", identicalHits);
        runtime.metric("identicalTileProbeMs", identicalProbeMs);
    }
    if (templateCuda && cfg.benchmark)
    {
        // 已处理的格数，而非请求的开关：预算不足仍可能使用主机 Canny。
        runtime.metric("deviceCannyTiles", double(metrics.featureTimings.deviceCannyTiles));
    }
    if (featureReader)
    {
        metrics.featureReadStats = featureReader->stats();
    }
    if (compatibleFeatures)
    {
        if (cfg.benchmark)
        {
            runtime.metric("genericFeatureUploadBytes", double(compatibleTimings.gpu.uploadBytes));
            runtime.metric("genericFeatureDownloadBytes", double(compatibleTimings.gpu.downloadBytes));
        }
        std::cout << "\n  Generic CUDA: " << compatibleTimings.images << " images, "
                  << compatibleTimings.batches << " batches; host/device buffers "
                  << compatible.hostBytes() << "/" << compatible.deviceBytes() << " bytes; preprocess "
                  << compatibleTimings.prepareMs << " ms, CPU completion " << compatibleTimings.cpuMs
                  << " ms, device upload/compute/download " << compatibleTimings.gpu.eventUploadMs << "/"
                  << compatibleTimings.gpu.eventComputeMs << "/" << compatibleTimings.gpu.eventDownloadMs
                  << " ms" << std::endl;
    }
    if (backends.scoring == ScoreBackend::CompatibleCuda)
    {
        std::cout << "\n  Compatible CUDA scoring: " << engine.m_compatibleScoreTiles << " tiles; library "
                  << compatibleScore.libraryBytes() << " bytes, combined device temporary "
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
    if (!hasCandidates && !engine.m_preview)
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
