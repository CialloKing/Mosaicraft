#include "MosaicGeneration.h"
#include "core/FeatureUtils.h"
#include "core/PreviewCandidates.h"
#include "core/RuntimeContext.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <sstream>
#include <utility>

namespace mosaicraft
{
void MosaicEngine::Generation::rememberMatchScore(size_t offset, int index, double score)
{
    if (newScores)
    {
        newScores->values[offset] = score;
    }
    else if (eagerRecommendations)
    {
        recommendationRow.push_back({allRecords[index].id, score});
    }
}

void MosaicEngine::Generation::saveRecommendations(int tile)
{
    if (eagerRecommendations)
    {
        const auto start = Clock::now();
        detail::rankPreviewCandidates(recommendationRow, MosaicSelection::recommendationLimit);
        auto &row = engine.m_preview->recommendations[tile];
        for (size_t i = 0; i < recommendationRow.size(); ++i)
        {
            row[i] = recommendationRow[i].imageId;
        }
        recommendationRow.clear();
        recommendationSortMs += Ms(Clock::now() - start).count();
    }
}

double MosaicEngine::Generation::automaticScore(double score, int index, const std::optional<RowHistory> &history) const
{
    if (history)
    {
        return history->combine(static_cast<float>(score), allRecords[index].useCount, cfg.usePenalty);
    }
    if (previewUsePenalty > 0)
    {
        return score + allRecords[index].useCount * previewUsePenalty;
    }
    return score;
}

void MosaicEngine::Generation::rememberDecision(int position, int index, int rank, int topN)
{
    if (engine.m_preview && !engine.m_preview->decisions.empty())
    {
        double neighbor = 0;
        neighbors->applyPenalty(neighbor, index);
        engine.m_preview->decisions[position] = {static_cast<uint16_t>(rank + 1), static_cast<uint16_t>(topN),
                                          static_cast<float>(neighbor)};
    }
}

void MosaicEngine::Generation::reportMatching(int completed)
{
    const bool boundary = completed == 0 || completed == totalTiles;
    runtime.advance("matching", completed, totalTiles, "tiles", boundary);
    if (!engine.m_preview)
    {
        std::cout << "\r  matching " << completed << "/" << totalTiles << std::flush;
        return;
    }
    const auto now = Clock::now();
    if (boundary || now - lastPreviewProgress >= std::chrono::seconds(1))
    {
        // 换行保留进度记录，按时间节流避免大图每批都刷屏。
        const auto tenths = static_cast<int64_t>(completed) * 1000 / totalTiles;
        std::ostringstream line;
        line << "[Preview] matching " << completed << '/' << totalTiles << " (" << tenths / 10
             << '.' << tenths % 10 << "%)\n";
        std::cout << line.str() << std::flush;
        lastPreviewProgress = now;
    }
}

bool MosaicEngine::Generation::match(Database &db)
{
    N = cfg.candidates;  // 候选数量，GPU 路径需提前确定，用于 benchmark

    cfg.neighborWindow = detail::resolveNeighborWindow(cfg.neighborWindow, tilesX, allRecords.size());

    if (cfg.backend == BackendPolicy::Cpu && cfg.scoreMode == ScoreMode::Fast && cfg.outputMode == OutputMode::Image && !engine.m_preview && !engine.m_renderSelection)
    {
        trialOptions.read(limits, runtime);
    }

    // CUDA 已能与下一批准备重叠，缩短邻域检查未能缩短整次生成，因此仅在 CPU 大单图启用。
    largeFastCpuImage = !cudaEnabled && !portableRequested && !engine.m_preview && !engine.m_renderSelection &&
                                   cfg.scoreMode == ScoreMode::Fast && cfg.outputMode == OutputMode::Image &&
                                   totalTiles >= 14400;
    auto &neighborhood = neighbors.emplace(allRecords, tilesX, cfg.neighborWindow, cfg.neighborPenalty,
                                           cfg.benchmark ? &neighborCounters : nullptr, trialOptions.slots,
                                           trialOptions.ways, largeFastCpuImage);

    defaultWeights = normalizedMatchWeights(cfg);
    N = cfg.candidates;

    // 每个 tile 的最终选择结果：GPU 路径预分配，CPU 路径后续填充
    bestLibIdx.assign(totalTiles, -1);
    newScores = engine.m_preview && sourceVersion && !reusedScores
        ? PreviewScores::create(totalTiles, N, allRecords, previewCache, scoreMiss) : nullptr;

    eagerRecommendations = engine.m_preview && !reusedScores && !newScores;

    if (eagerRecommendations)
    {
        engine.m_preview->recommendations.resize(totalTiles);
        recommendationRow.reserve(N);
    }

    // 超出原有固定缓存的部分先从匹配预算扣除，再决定可用批次大小。
    selectionBytes = GridDuplicateCache::extraBytes(trialOptions.slots) + neighborhood.filterBytes();
    if (trialOptions.reuseTiles)
    {
        selectionBytes += (256 + std::min<size_t>(totalTiles, limits.maxTiles)) * sizeof(int);
    }
    if (engine.m_preview && static_cast<size_t>(totalTiles) <= (16ULL * 1024 * 1024) / sizeof(MosaicSelection::PreviewDecision))
    {
        engine.m_preview->decisions.resize(totalTiles);
        selectionBytes = engine.m_preview->decisions.capacity() * sizeof(MosaicSelection::PreviewDecision);
    }

    if (engine.m_selectionOptions.enabled())
    {
        selection = std::make_unique<detail::SelectionPolicy>(allRecords, neighborhood, engine.m_selectionOptions,
                                                              cfg.usePenalty, N + (engine.m_selectionOptions.expand ? 900 : 0),
                                                              &bestLibIdx, tilesX);
        selectionBytes += selection->capacityBytes();
        // 两个单块 CUDA 评分暂存和最多 600 个查询/分数的上界；不随总图块数增长。
        selectionBytes += engine.m_selectionOptions.expand ? 32 * 1024 : 0;
        if (engine.m_selectionObserver)
        {
            if (selectionBytes >= limits.hostBytes ||
                checkedMatchProduct(totalTiles, sizeof(SelectionDiagnostic)) >= limits.hostBytes - selectionBytes)
            {
                return runtime.fail("invalid_argument", "selection diagnostics exceed matching host budget");
            }
            engine.m_selectionObserver->resize(totalTiles);
            selectionBytes += engine.m_selectionObserver->capacity() * sizeof(SelectionDiagnostic);
        }
    }
    if (selectionBytes >= limits.hostBytes)
    {
        return runtime.fail("invalid_argument", "selection diagnostics exceed matching host budget");
    }
    // 原布局仍供 ANN 和邻域使用；可选平面副本及两个可能重叠的目标批次都先占预算。
    planarLibraryBytes = trialOptions.planar ? checkedMatchProduct(dbCount, 192 * sizeof(float)) : 0;
    const size_t planarTileBytes = trialOptions.planar
        ? checkedMatchProduct(std::min<size_t>(totalTiles, limits.maxTiles), 2 * 192 * sizeof(float)) : 0;
    if (planarLibraryBytes > limits.hostBytes - selectionBytes ||
        planarTileBytes >= limits.hostBytes - selectionBytes - planarLibraryBytes)
    {
        return runtime.fail("invalid_argument", "planar score layout exceeds matching host budget");
    }
    hostBudget = limits.hostBytes - selectionBytes - planarLibraryBytes - planarTileBytes;
    MatchingLimits batchLimits = limits;
    batchLimits.hostBytes = hostBudget;

    // 可控匹配缓冲按预算分批；图库记录和精简选择结果仍独立持有。
    batchRows =
        std::min<size_t>(totalTiles, matchingBatchRows(batchLimits, featW, featH, N, dbCount, templateCuda));
    metrics.maximumBatchTiles = batchRows;

    seededRng.seed(engine.m_seed);
    rankLimit = std::min(N, cfg.topNRandom);
    // 诊断和实验需要所有候选的真实分数；普通路径只需要能进入有序前缀的候选。
    pruneGrid = !cfg.analyze && !selection && rankLimit < N &&
                           size_t(rankLimit) <= hostBudget / sizeof(double) / 16;
    auto &rankBound = rank.emplace(pruneGrid ? rankLimit : 0);
    bound = pruneGrid ? &rankBound : nullptr;
    matchingStart = Clock::now();
    lastPreviewProgress = matchingStart;

    if (engine.m_renderSelection)
    {
        bestLibIdx = engine.m_renderSelection->indices;
        noCandidateCount = static_cast<int>(std::count(bestLibIdx.begin(), bestLibIdx.end(), -1));
        if (noCandidateCount == totalTiles)
        {
            return runtime.fail("no_candidates", "no candidates within --l-range; increase the brightness range",
                                "lRange");
        }
        runtime.backends(engine.m_renderSelection->featureBackend, engine.m_renderSelection->scoreBackend);
        runtime.metric("reusedPreviewSelection", 1);
        runtime.metric("manualPreviewEdits", static_cast<double>(engine.m_renderSelection->manualEdits));
    }
    else if (reusedScores)
    {
        metrics.msPrep = Ms(matchingStart - tStart).count();
        identifyScorer(backends.scoring == ScoreBackend::Cpu);
        runtime.backends(backendName(backends.features), backendName(backends.scoring));
        runtime.metric("previewIndexReused", engine.m_previewWorkspace->index ? 1 : 0);
        runtime.metric("previewCandidatesReused", 1);
        runtime.stage("matching");
        std::cout << "[Preview] Reusing cached candidate scores..." << std::endl;
        std::vector<double> values(N);
        std::vector<int> order(N);
        std::vector<std::pair<double, int>> ranked;
        ranked.reserve(N);
        for (int tile = 0; tile < totalTiles; ++tile)
        {
            if (tile % 256 == 0)
            {
                if (canceled())
                {
                    return runtime.fail("preview_canceled", "preview canceled");
                }
                reportMatching(tile);
            }
            const size_t offset = static_cast<size_t>(tile) * N;
            const int *indices = reusedScores->indices.data() + offset;
            const double *scores = reusedScores->values.data() + offset;
            std::optional<RowHistory> history;
            if (cfg.scoreMode == ScoreMode::Fast && previewUsePenalty > 0)
            {
                history.emplace(indices, N, allRecords, cfg.usePenalty);
            }
            rankBound.reset();
            ranked.clear();
            neighborhood.prepareTile(bestLibIdx, tile);
            int valid = 0;
            for (int j = 0; j < N; ++j)
            {
                values[j] = std::numeric_limits<double>::max();
                if (indices[j] >= 0)
                {
                    values[j] = automaticScore(scores[j], indices[j], history);
                    neighborhood.applyPenalty(values[j], indices[j], bound);
                    ++valid;
                    if (!templateCuda)
                    {
                        ranked.emplace_back(values[j], indices[j]);
                    }
                }
            }
            if (valid == 0)
            {
                ++noCandidateCount;
                continue;
            }
            const int topN = std::min(cfg.topNRandom, valid);
            const int rank = std::uniform_int_distribution<int>(0, topN - 1)(seededRng);
            int chosen;
            if (templateCuda)
            {
                // 模板 CUDA 的自动选图按分数排序，保留原候选位置的平分行为。
                std::iota(order.begin(), order.end(), 0);
                std::partial_sort(order.begin(), order.begin() + topN, order.end(), [&](int a, int b)
                {
                    return values[a] < values[b];
                });
                chosen = indices[order[rank]];
            }
            else
            {
                std::partial_sort(ranked.begin(), ranked.begin() + topN, ranked.end());
                chosen = ranked[rank].second;
            }
            bestLibIdx[tile] = chosen;
            rememberDecision(tile, chosen, rank, topN);
            neighborhood.recordSelection(chosen);
        }
        metrics.msSelect = Ms(Clock::now() - matchingStart).count();
        reportMatching(totalTiles);
    }
    // Release the index, readers, workers and large batches before tile placement and encoding.
    else if (!matchBatches(db))
    {
        return false;
    }
    metrics.matchingWallMs = Ms(Clock::now() - matchingStart).count();
    runtime.metric("matchingMs", metrics.matchingWallMs);
    if (selection || engine.m_matchOnly)
    {
        runtime.metric("selectionBufferBytes", selectionBytes);
    }
    if (engine.m_selectedObserver)
    {
        *engine.m_selectedObserver = bestLibIdx;
    }
    if (selection && noCandidateCount)
    {
        releaseGpuLib();
        return runtime.fail("no_candidates", "experimental selection has tiles without eligible candidates");
    }
    if (engine.m_preview)
    {
        return publishPreview(db);
    }
    if (engine.m_matchOnly)
    {
        // 特征研究止于选图；不读取素材像素、不生成输出，也不累计图库使用次数。
        releaseGpuLib();
        const int selected = static_cast<int>(std::count_if(bestLibIdx.begin(), bestLibIdx.end(), [](int index)
        {
            return index >= 0;
        }));
        runtime.output(tilesX, tilesY, "selection", selected, totalTiles - selected);
        runtime.metric("totalMs", Ms(Clock::now() - tStart).count());
        runtime.metric("matchingMs", metrics.matchingWallMs);
        runtime.metric("featureMs", metrics.msFeat);
        if (metrics.opResizeNs > 0)
        {
            runtime.metric("cpuLabConvertWorkerMs", metrics.opLabNs / 1e6);
            runtime.metric("cpuGridMeanWorkerMs", metrics.opGridNs / 1e6);
        }
        runtime.metric("annQueryMs", metrics.msANNQuery);
        runtime.metric("selectionMs", metrics.msSelect);
        runtime.metric("matchingBufferPeakBytes", metrics.matchingPeakBytes);
        runtime.metric("featureCachePeakBytes", metrics.featureReadStats.peakBytes);
        runtime.metric("featureCacheEvictions", metrics.featureReadStats.evictions);
        runtime.metric("featureSqlRows", metrics.featureReadStats.sourceReads + metrics.libraryReadStats.sourceReads);
        runtime.metric("featureSqlMs", metrics.featureReadStats.sqliteMs + metrics.libraryReadStats.sqliteMs);
        runtime.metric("deviceTemporaryBytes", engine.m_compatibleTemporaryBytes);
        runtime.stage("finalizing");
        return selected == totalTiles || runtime.fail("no_candidates", "some tiles have no eligible candidates");
    }
    return writeResult(db);
}
} // namespace mosaicraft
