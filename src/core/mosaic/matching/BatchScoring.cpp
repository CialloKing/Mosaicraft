#include "BatchWork.h"
#include "core/features/FeatureExtractor.h"
#include "core/features/FeatureUtils.h"
#include "core/preview/PreviewEvaluation.h"
#include "core/runtime/RuntimeContext.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <random>

namespace mosaicraft
{
bool MosaicEngine::Generation::scoreGenericBatch(BatchWork &work, int first, int count, int nextCount,
                                                 size_t scoreOffset)
{
    auto &neighborhood = *neighbors;
    auto &rankBound = *rank;

    auto &analyzeScores = diagnostics.scores;
    auto &analyzeImageIds = diagnostics.imageIds;
    auto &analyzeLabD = diagnostics.lab;
    auto &analyzeGridD = diagnostics.grid;
    auto &analyzeEdgeD = diagnostics.edge;
    auto &worstTiles = diagnostics.worstTiles;

    auto &buffers = work.buffers;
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

    const auto fastDistance = [&](const MatchingBuffers &batch, size_t tile, int index, size_t position,
                                  const LibraryFeatureStore::Reader::Row &features)
    {
        const auto d = compute::fp32Distances(batch, tile, allRecords[index], features,
                                              trialOptions.planar ? batch.planar[tile].data() : nullptr,
                                              trialOptions.planar ? work.planarLibrary[index].data() : nullptr);
        if (newDistances)
        {
            newDistances->data[position] = d;
        }
        return weightedFastScore(batch, tile, d);
    };

    const bool gpuScoring = backends.scoring == ScoreBackend::CompatibleCuda || work.portableScoreReady;
    if (gpuScoring)
    {
        const auto scoreStart = Clock::now();
        if (work.portableScoreReady)
        {
            work.portableScores.score(buffers, count, scoreUsePenalty, allScores.data(),
                                      work.fastScore ? buffers.fastScores.data() : nullptr);
        }
        else
        {
            work.compatibleScore.score(buffers, count, scoreUsePenalty, allScores.data(), &metrics.scoreTimings,
                                       work.fastScore ? buffers.fastScores.data() : nullptr);
        }
        metrics.msGPUScore += Ms(Clock::now() - scoreStart).count();
        engine.m_compatibleScoreTiles += count;
    }
    const bool preparedFeatures = !gpuScoring && !selection && !reusedDistances &&
                                  work.featureReader->capacity() >= std::min(allRecords.size(), allIndices.size());
    if (preparedFeatures)
    {
        const auto readStart = Clock::now();
        work.featureReader->prepare(allIndices);
        const double readMs = Ms(Clock::now() - readStart).count();
        metrics.msCPUFeatures += readMs;
        metrics.msSelect += readMs;
    }
    bool preparedScores = gpuScoring;
    if (work.parallelBase && (preparedFeatures || reusedDistances))
    {
        const auto start = Clock::now();
        work.queryWorkers.runChunks(count, trialOptions.scoreGrain, [&](size_t local)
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
                    buffers.fastScores[pos] =
                        weightedFastScore(buffers, local, reusedDistances->data[scoreOffset + pos]);
                }
                else if (work.fastScore)
                {
                    buffers.fastScores[pos] =
                        fastDistance(buffers, local, index, scoreOffset + pos, *work.featureReader->preparedRow(index));
                }
                else
                {
                    allScores[pos] = cpuBaseScore(buffers, local, allRecords[index],
                                                  *work.featureReader->preparedRow(index), scoreUsePenalty);
                }
            }
        });
        preparedScores = true;
        metrics.msBaseScore += Ms(Clock::now() - start).count();
    }
    startPrefetch(work, first + count, nextCount);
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
                work.featureReader->scoreBatches(indices, N, false,
                                                 [&](size_t, int index, const LibraryFeatureStore::Reader::Row &row)
                { selection->add(index, cpuBaseScore(buffers, local, allRecords[index], row, 0)); });
            }
            if (!selectExperimental(work, local, ti))
            {
                return false;
            }
            continue;
        }
        rankBound.reset();
        work.scored.clear();
        {
            BenchmarkTimer neighborTimer(cfg.benchmark, metrics.msNeighbor);
            neighborhood.prepareTile(bestLibIdx, ti);
        }
        std::optional<RowHistory> history;
        if (work.fastScore)
        {
            history.emplace(indices, N, allRecords, cfg.usePenalty);
            work.wideHistoryRows += history->wide;
        }
        const auto scoreStart = cfg.benchmark ? Clock::now() : Clock::time_point{};
        const auto rankCandidate = [&](size_t j, int index, double score)
        {
            rememberMatchScore(scoreOffset + begin + j, index, score);
            double value = automaticScore(score, index, history);
            BenchmarkTimer neighborTimer(cfg.benchmark, metrics.msNeighbor);
            neighborhood.applyPenalty(value, index, bound);
            work.scored.push_back({value, index});
        };
        if (preparedScores || reusedDistances)
        {
            for (int j = 0; j < N; ++j)
            {
                const int index = indices[j];
                if (index >= 0)
                {
                    rankCandidate(
                        j, index,
                        work.fastScore
                            ? (preparedScores
                                   ? buffers.fastScores[begin + j]
                                   : weightedFastScore(buffers, local, reusedDistances->data[scoreOffset + begin + j]))
                            : allScores[begin + j]);
                }
            }
        }
        else
        {
            // 扩展候选可能已淘汰本批特征行；实验分支独立处理，不会走到这里。
            work.featureReader->scoreBatches(indices, N, preparedFeatures,
                                             [&](size_t j, int index, const LibraryFeatureStore::Reader::Row &row)
            {
                const auto &record = allRecords[index];
                rankCandidate(j, index,
                              work.fastScore ? fastDistance(buffers, local, index, scoreOffset + begin + j, row)
                                             : cpuBaseScore(buffers, local, record, row, scoreUsePenalty));
            });
        }
        if (cfg.benchmark)
        {
            // 候选评分包含原有邻域惩罚；排序和最终选图另计。
            metrics.msCPUScore += Ms(Clock::now() - scoreStart).count();
        }
        if (work.scored.empty())
        {
            noCandidateCount++;
            continue;
        }
        const int scoredCount = static_cast<int>(work.scored.size());
        const int topN = std::min(cfg.topNRandom, scoredCount);
        const auto sortStart = cfg.benchmark ? Clock::now() : Clock::time_point{};
        std::partial_sort(work.scored.begin(), work.scored.begin() + topN, work.scored.end());
        if (cfg.benchmark)
        {
            metrics.msSort += Ms(Clock::now() - sortStart).count();
        }
        thread_local std::mt19937 rng2(std::random_device{}());
        const int rankPos = std::uniform_int_distribution<int>(0, topN - 1)(engine.m_fixedSeed ? seededRng : rng2);
        const int pickIdx = work.scored[rankPos].second;
        bestLibIdx[ti] = pickIdx;
        rememberDecision(ti, pickIdx, rankPos, topN);
        if (cfg.analyze)
        {
            BenchmarkTimer analysisTimer(cfg.benchmark, metrics.msAnalysis);
            const auto &w = allRecords[pickIdx];
            const auto &winnerFeatures = work.featureReader->get(pickIdx);

            // --analyze: 仅记录胜出者的匹配数据，每个 tile 一条记录

            double wLabD =
                tileLabW[local] * labDistance(allTL[local], allTA[local], allTB[local], w.avgL, w.avgA, w.avgB);
            double wGridD = tileGridW[local] * gridDistance8x8(allGrid[local], w.gridLab, true);
            double wEdgeD = tileEdgeW[local] * std::abs(allEdge[local] - w.edgeDensity);
            double wS =
                wLabD + wGridD + wEdgeD +
                tileTinyW[local] * (winnerFeatures.tinyValid ? tinyMSE(allTiny[local], winnerFeatures.tiny) : 1.0) +
                tileLbpW[local] * (winnerFeatures.lbpValid ? lbpDistance(allLBP[local], winnerFeatures.lbp) : 1.0);
            analyzeScores.push_back(wS);
            worstTiles.remember(wS, static_cast<int>(analyzeScores.size()) - 1, ti, allTL[local], allTA[local],
                                allTB[local], allEdge[local], allGrid[local]);
            analyzeImageIds.push_back(w.id);
            analyzeLabD.push_back(wLabD);
            analyzeGridD.push_back(wGridD);
            analyzeEdgeD.push_back(wEdgeD);
        }
        saveRecommendations(ti);
        neighborhood.recordSelection(pickIdx);
    }

    metrics.msSelect += Ms(Clock::now() - selectionStart).count();
    return true;
}
} // namespace mosaicraft
