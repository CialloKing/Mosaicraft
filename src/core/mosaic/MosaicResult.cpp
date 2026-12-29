#include "MosaicGeneration.h"
#include "core/mosaic/analysis/AnalysisReport.h"
#include "core/runtime/BenchmarkTimer.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/features/FeatureExtractor.h"
#include "core/features/FeatureUtils.h"
#include "core/library/storage/LibraryFeatureStore.h"
#include "core/output/MosaicOutput.h"
#include "core/project/ProjectService.h"
#include "core/runtime/RuntimeContext.h"
#include "core/features/TileFeatures.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"

#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace mosaicraft
{
namespace
{
SelectionAnalysis analyzeEditedTiles(TargetImage &target, const MosaicEngine::Config &cfg,
                                     cv::Size featureSize, cv::Size gridSize, Database &db,
                                     const std::vector<ImageRecord> &records, const std::vector<int> &indices,
                                     RuntimeContext &runtime)
{
    SelectionAnalysis result;
    LibraryFeatureStore::Reader reader(db, records, 64ULL * 1024 * 1024, &runtime);
    const auto sum = cfg.labWeight + cfg.gridWeight + cfg.tinyWeight + cfg.edgeWeight + cfg.lbpWeight;
    const MatchWeights defaults{cfg.labWeight / sum, cfg.gridWeight / sum, cfg.tinyWeight / sum,
                                cfg.edgeWeight / sum, cfg.lbpWeight / sum};
    struct Sample
    {
        cv::Scalar lab;
        std::vector<float> grid, lbp;
        std::vector<uint8_t> tiny;
        double edge = 0;
    };
    // 报告评估实际输出的选图。特征按批提取，手动选择没有自动候选名次。
    const auto task = imageRead(&runtime, cfg.threads);
    std::array<Sample, 64> samples;
    WorkerPool workers(cpuWorkers(std::min(samples.size(), indices.size()), cfg.threads));
    for (size_t first = 0; first < indices.size(); first += samples.size())
    {
        const size_t count = std::min(samples.size(), indices.size() - first);
        workers.run(count, [&](size_t local)
        {
            const int position = static_cast<int>(first + local);
            if (indices[position] < 0)
            {
                return;
            }
            cv::Mat tile, lab, gray;
            cv::resize(target.readTile(position, gridSize, task), tile, featureSize, 0, 0, cv::INTER_LINEAR);
            cv::cvtColor(tile, lab, cv::COLOR_BGR2Lab);
            cv::cvtColor(tile, gray, cv::COLOR_BGR2GRAY);
            auto &sample = samples[local];
            sample.lab = cv::mean(lab);
            sample.grid = computeGrid8x8FromLab(lab);
            sample.tiny = computeTinyImageFromGray(gray);
            sample.edge = computeEdgeDensityFromGray(gray);
            sample.lbp = computeLBPHistogramFromGray(gray);
        });
        for (size_t local = 0; local < count; ++local)
        {
            const int position = static_cast<int>(first + local);
            const int index = indices[position];
            if (index < 0)
            {
                continue;
            }
            const auto &record = records[index];
            const auto &sample = samples[local];
            const auto &features = reader.get(index);
            const auto category = classifyTile(sample.edge, sample.grid, sample.lbp);
            const auto weights = cfg.adaptiveWeights ? adaptiveTileWeights(category, defaults) : defaults;
            const double lab = labDistance(sample.lab[0], sample.lab[1], sample.lab[2],
                                           record.avgL, record.avgA, record.avgB);
            const double grid = gridDistance8x8(sample.grid, record.gridLab, true);
            const double edge = std::abs(sample.edge - record.edgeDensity);
            const double tiny = features.tinyValid ? tinyMSE(sample.tiny, features.tiny) : 1.0;
            const double lbp = features.lbpValid ? lbpDistance(sample.lbp, features.lbp) : 1.0;
            const double score = weights[0] * lab + weights[1] * grid + weights[2] * tiny +
                                 weights[3] * edge + weights[4] * lbp;
            result.worstTiles.remember(score, static_cast<int>(result.scores.size()), position,
                                       sample.lab[0], sample.lab[1], sample.lab[2], sample.edge, sample.grid);
            result.scores.push_back(score);
            result.imageIds.push_back(record.id);
            result.lab.push_back(lab);
            result.grid.push_back(grid);
            result.edge.push_back(edge);
            result.categories.push_back(static_cast<int>(category));
        }
    }
    return result;
}
} // namespace

void MosaicEngine::Generation::runAnalysis(Database &db, const std::string &analysisOutputPath)
{
    if (cfg.analyze)
    {
        runtime.stage("analyzing");
        if (engine.m_renderSelection && engine.m_renderSelection->manualEdits)
        {
            diagnostics = analyzeEditedTiles(target, cfg, {featW, featH}, {tilesX, tilesY}, db,
                                             allRecords, bestLibIdx, runtime);
        }
    }
    const auto &report = engine.m_renderSelection && !engine.m_renderSelection->manualEdits
        ? engine.m_renderSelection->analysis : diagnostics;
    detail::writeAnalysisReport(
        detail::AnalysisReportContext{
            outputConfig, analysisOutputPath, target,        totalTiles,      tilesX,
            tilesY,       outTileW,           outTileH,      featW,           featH,
            dbCount,      matched.load(),     report.scores, report.imageIds, report.lab,
            report.grid,  report.edge,       report.gaps,   report.ranks,    report.annRanks,
            report.categories, report.gridCells, report.worstTiles, allRecords, bestLibIdx},
        &runtime);
    // 使用记录来自最终排列，不依赖可选的分析报告是否生成。
    std::unordered_map<int, int> usage;
    for (int index : bestLibIdx)
    {
        if (index >= 0)
        {
            ++usage[allRecords.at(index).id];
        }
    }
    if (cfg.deferUsage)
    {
        runtime.queueUsage(dbPath, std::move(usage), targetHash, targetPath);
    }
    else if (db.isOpen() && !usage.empty() && !db.recordRunUsage(usage, targetHash, targetPath))
    {
        runtime.fail("usage_commit_failed", "mosaic output saved, but usage statistics could not be committed",
                     "dbPath", dbPath);
        throw std::runtime_error("mosaic output saved, but usage statistics could not be committed");
    }
}

bool MosaicEngine::Generation::publishPreview(Database &db)
{
    runtime.stage("finalizing");
    std::cout << "[Preview] Preparing the selection grid and reference image..." << std::endl;
    releaseGpuLib();
    engine.m_preview->matchingKey = matchingKey(config);
    engine.m_preview->targetVersion = targetVersion;
    engine.m_preview->libraryVersion = libraryVersion;
    engine.m_preview->dbPath = db.path();
    engine.m_preview->catalog = engine.m_previewWorkspace->catalog;
    const auto editIdentity = preparedKey + ":" + std::to_string(cfg.tileW) + ":" +
                              std::to_string(cfg.tileH) + ":" + std::to_string(libraryVersion) + ":" + db.path();
    engine.m_preview->editKey = std::to_string(previewFileVersion({editIdentity.begin(), editIdentity.end()}));
    engine.m_preview->columns = tilesX;
    engine.m_preview->rows = tilesY;
    engine.m_preview->featureWidth = featW;
    engine.m_preview->featureHeight = featH;
    const auto state = runtime.snapshot();
    engine.m_preview->featureBackend = state.featureBackend;
    engine.m_preview->scoreBackend = state.scoreBackend;
    engine.m_preview->imageIds.reserve(totalTiles);
    for (int index : bestLibIdx)
    {
        if (index < 0)
        {
            engine.m_preview->imageIds.push_back(-1);
            continue;
        }
        const auto &record = allRecords[index];
        engine.m_preview->imageIds.push_back(record.id);
        if (engine.m_preview->assets.find(record.id) == engine.m_preview->assets.end())
        {
            engine.m_preview->assets.emplace(record.id, previewAsset(record));
        }
    }
    engine.m_preview->indices = std::move(bestLibIdx);
    engine.m_preview->analysis = std::move(diagnostics);
    if (engine.m_preview->useReferencePixels)
    {
        // The desktop canvas can inspect individual padded pixels as it zooms in.
        engine.m_preview->referencePixels = std::make_shared<TargetImage>(std::move(target));
    }
    if (canceled())
    {
        return runtime.fail("preview_canceled", "preview canceled");
    }
    if (reusedScores || newScores)
    {
        engine.m_preview->deferRecommendations(reusedScores ? reusedScores : newScores);
    }
    if (publishScores)
    {
        engine.m_previewWorkspace->scoreKey = scoreKey(backends);
        engine.m_previewWorkspace->scores = newScores;
    }
    if (newCandidates)
    {
        engine.m_previewWorkspace->candidateKey = std::move(candidateKey);
        engine.m_previewWorkspace->candidates = std::move(newCandidates);
    }
    if (newTileFeatures)
    {
        engine.m_previewWorkspace->tileFeatureKey = std::move(featureKey);
        engine.m_previewWorkspace->tileFeatures = std::move(newTileFeatures);
    }
    if (publishDistances)
    {
        engine.m_previewWorkspace->distanceKey = std::move(distanceKey);
        engine.m_previewWorkspace->distances = std::move(newDistances);
    }
    if (cfg.benchmark)
    {
        const auto &space = *engine.m_previewWorkspace;
        const auto activeScores = reusedScores ? reusedScores : newScores;
        const auto miss = [](PreviewCacheMiss reason, bool hit)
        {
            return static_cast<double>(reason == PreviewCacheMiss::None && !hit ? PreviewCacheMiss::Key : reason);
        };
        runtime.metric("previewCacheTier", static_cast<double>(previewCache.tier));
        runtime.metric("previewCacheBudgetBytes", static_cast<double>(previewCache.totalLimit));
        runtime.metric("previewCacheReservedBytes", static_cast<double>(PreviewCacheReservation::totalBytes()));
        runtime.metric("previewScoresBytes", activeScores ? static_cast<double>(activeScores->bytes()) : 0);
        runtime.metric("previewTileFeaturesBytes", space.tileFeatures ? static_cast<double>(space.tileFeatures->storage.bytes()) : 0);
        runtime.metric("previewCandidatesBytes", space.candidates ? static_cast<double>(space.candidates->storage.bytes()) : 0);
        if (cacheDistances)
        {
            runtime.metric("previewDistancesReused", reusedDistances ? 1 : 0);
            runtime.metric("previewDistancesBytes", space.distances ? static_cast<double>(space.distances->storage.bytes()) : 0);
            if (!reusedScores)
            {
                runtime.metric("previewDistancesMissReason", miss(distanceMiss, reusedDistances != nullptr));
            }
        }
        runtime.metric("previewScoresMissReason", miss(scoreMiss, bool(reusedScores)));
        if (!reusedScores)
        {
            runtime.metric("previewTileFeaturesMissReason", miss(featureMiss, reuseTileFeatures));
            runtime.metric("previewCandidatesMissReason", miss(candidateMiss, reuseCandidates));
        }
        runtime.metric("previewCacheEvicted", workspaceDrops);
        runtime.metric("previewFeatureSourceVersionMs", featureVersionMs);
        if (newScores)
        {
            runtime.metric("previewFeatureSourceVerifyMs", featureVerifyMs);
        }
    }
    runtime.output(tilesX, tilesY, "selection", totalTiles - noCandidateCount, noCandidateCount);
    runtime.metric("totalMs", Ms(Clock::now() - tStart).count());
    runtime.metric("prepareMs", metrics.msPrep);
    runtime.metric("matchingMs", metrics.matchingWallMs);
    runtime.metric("featureMs", metrics.msFeat);
    if (metrics.opResizeNs > 0)
    {
        runtime.metric("cpuLabConvertWorkerMs", metrics.opLabNs / 1e6);
        runtime.metric("cpuGridMeanWorkerMs", metrics.opGridNs / 1e6);
    }
    runtime.metric("annQueryMs", metrics.msANNQuery);
    runtime.metric("selectionMs", metrics.msSelect);
    runtime.metric("matchingPrefetch", metrics.matchingPrefetch ? 1 : 0);
    runtime.metric("previewScoresReused", reusedScores ? 1 : 0);
    runtime.metric("recommendationSortMs", recommendationSortMs);
    return true;
}

bool MosaicEngine::Generation::writeResult(Database &db)
{
    std::cout << " done" << std::endl;
    if (templateCuda && cfg.adaptiveWeights)
    {
        std::sort(edgeDistribution.begin(), edgeDistribution.end());
        std::sort(entropyDistribution.begin(), entropyDistribution.end());
        auto pct = [](const auto &values, double p)
        {
            return values[std::min(values.size() - 1, static_cast<size_t>(p * values.size()))];
        };
        std::cout << "  Edge: P50=" << std::fixed << std::setprecision(3) << pct(edgeDistribution, 0.50)
                  << " P90=" << pct(edgeDistribution, 0.90) << " P95=" << pct(edgeDistribution, 0.95)
                  << " P99=" << pct(edgeDistribution, 0.99) << "\n"
                  << "  LBP: P50=" << std::setprecision(2) << pct(entropyDistribution, 0.50)
                  << " P90=" << pct(entropyDistribution, 0.90) << " P95=" << pct(entropyDistribution, 0.95)
                  << " P99=" << pct(entropyDistribution, 0.99) << "\n"
                  << "  Class: S=" << adaptiveSmoothCount << " E=" << adaptiveEdgeCount << " T=" << adaptiveTextureCount
                  << " N=" << adaptiveNormalCount << "\n";
    }
    std::vector<double>().swap(edgeDistribution);
    std::vector<double>().swap(entropyDistribution);
    if (templateCuda && cfg.analyze && totalTiles > noCandidateCount)
    {
        std::cout << "  Grid 8x8 experiment: Top1 differ=" << top1Differ << "/" << totalTiles - noCandidateCount
                  << "\n";
    }
    cntGrid = cntTiny = cntEdge = cntLBP = totalTiles;
    if (noCandidateCount)
    {
        std::cout << "  " << noCandidateCount << " tiles had no candidates\n";
        runtime.emit("warning", "no_candidates", "some tiles had no candidates and retained the existing background",
                     "lRange", {}, noCandidateCount);
    }
    if (!cfg.analyze && cfg.overlayStrength == 0 && cfg.outputMode != OutputMode::Html)
    {
        target = TargetImage{};
    }

    releaseGpuLib();
    const bool outputOk = cfg.outputMode == OutputMode::Html
                              ? writeHtmlProject(cfg, outputPath, targetPath, tilesX, tilesY, allRecords, bestLibIdx,
                                                 metrics.outputStats, runtime)
                              : writeIndexedMosaicOutput(outputConfig, outputPlan, allRecords, bestLibIdx,
                                                         metrics.outputStats, target, &runtime);
    if (!outputOk)
    {
        return false;
    }
    matched = metrics.outputStats.matched;
    loadFail = metrics.outputStats.failed;
    metrics.msPlace = metrics.outputStats.placementMs;
    metrics.msEncode = metrics.outputStats.encodingMs;
    std::cout << "Mosaic saved: " << metrics.outputStats.path << " (" << matched << " / " << totalTiles
              << " tiles, loadFail=" << loadFail << ")" << std::endl;
    if (!metrics.outputStats.previewPath.empty())
    {
        std::cout << "Preview saved: " << metrics.outputStats.previewPath << std::endl;
    }
    if (metrics.outputStats.failed > 0)
    {
        runtime.emit("warning", "output_tile_missing",
                     "Some output tiles could not be loaded; background was retained.", {}, {},
                     metrics.outputStats.failed);
    }
    // 修正特征计数器：各路径可能在 return 前未完整设置
    if (cntEdge + cntMissEdge == 0)
    {
        cntEdge = totalTiles;
        cntMissEdge = 0;
    }
    if (cntGrid + cntMissGrid == 0)
    {
        cntGrid = totalTiles;
        cntMissGrid = 0;
    }
    if (cntTiny + cntMissTiny == 0)
    {
        cntTiny = totalTiles;
        cntMissTiny = 0;
    }
    if (cntLBP + cntMissLBP == 0)
    {
        cntLBP = totalTiles;
        cntMissLBP = 0;
    }
    std::cout << "  Features used:"
              << " grid=" << cntGrid << "/" << (cntGrid + cntMissGrid) << " tiny=" << cntTiny << "/"
              << (cntTiny + cntMissTiny) << " edge=" << cntEdge << "/" << (cntEdge + cntMissEdge) << " lbp=" << cntLBP
              << "/" << (cntLBP + cntMissLBP) << std::endl;

    // 根据扩展名与 --format 自动切换或保持原路径格式一致
    {
        BenchmarkTimer analysisTimer(cfg.benchmark, metrics.msAnalysis);
        runAnalysis(db, metrics.outputStats.path);
        if (cfg.outputMode == OutputMode::Html)
        {
            finalizeHtmlProject(outputPath, runtime);
        }
    }

    releaseGpuLib();

    // 运行分析报告（如有 --analyze）
    const double totalMs = Ms(Clock::now() - tStart).count();
    runtime.metric("totalMs", totalMs);
    if (cfg.benchmark)
    {
        runtime.metric("threadsRequested", cfg.threads);
        detail::reportMosaicBenchmark(metrics, {outputConfig, totalTiles, N, engine.m_compatibleTemporaryBytes, totalMs},
                                      runtime);
        runtime.metric("annLoadMs", metrics.msANNLoad);
        runtime.metric("annBuildMs", metrics.msANNBuild);
        runtime.metric("cpuScoreMs", metrics.msCPUScore);
        runtime.metric("batchBaseScoreMs", metrics.msBaseScore);
        runtime.metric("gpuScoreMs", metrics.msGPUScore);
        runtime.metric("neighborMs", metrics.msNeighbor);
        runtime.metric("prepareMs", metrics.msPrep);
        runtime.metric("neighborCandidates", static_cast<double>(neighborCounters.candidates));
        runtime.metric("neighborGridCacheHits", static_cast<double>(neighborCounters.hits));
        runtime.metric("neighborCacheReplacements", static_cast<double>(neighborCounters.replacements));
        runtime.metric("neighborGridDistances", static_cast<double>(neighborCounters.distances));
        runtime.metric("neighborGridEarlyExits", static_cast<double>(neighborCounters.earlyExits));
        runtime.metric("neighborPruned", static_cast<double>(neighborCounters.pruned));
        runtime.metric("sortMs", metrics.msSort);
        runtime.metric("matchingMs", metrics.matchingWallMs);
        runtime.metric("featureMs", metrics.msFeat);
        runtime.metric("annQueryMs", metrics.msANNQuery);
        runtime.metric("selectionMs", metrics.msSelect);
        if (cfg.outputMode != OutputMode::Image)
        {
            runtime.metric("encodingMs", metrics.msEncode); // Preserve the legacy key outside image mode.
        }
        if (cfg.outputMode == OutputMode::Html)
        {
            runtime.metric("placementMs", metrics.msPlace);
        }
        runtime.metric("analysisMs", metrics.msAnalysis);
        runtime.metric("matchingBufferPeakBytes", metrics.matchingPeakBytes);
        runtime.metric("featureCachePeakBytes", metrics.featureReadStats.peakBytes);
        runtime.metric("featureCacheEvictions", metrics.featureReadStats.evictions);
        runtime.metric("featureSqlRows", metrics.featureReadStats.sourceReads + metrics.libraryReadStats.sourceReads);
        runtime.metric("featureSqlMs", metrics.featureReadStats.sqliteMs + metrics.libraryReadStats.sqliteMs);
        runtime.metric("deviceTemporaryBytes", engine.m_compatibleTemporaryBytes);
    }
    runtime.stage("finalizing");
    return true;
}
} // namespace mosaicraft
