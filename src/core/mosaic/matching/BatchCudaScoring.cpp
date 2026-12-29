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
#include <sstream>

namespace mosaicraft
{
bool MosaicEngine::Generation::scoreTemplateBatch(BatchWork &work, int first, int count, int nextCount,
                                                  size_t scoreOffset)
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
    auto &tileGrid4x4 = buffers.grid4;

    const auto scoreStart = Clock::now();
    cuda::GpuTimings batchTimings;
    const bool scoredOnGpu =
        work.pipeline
            ? cuda::scoreDeviceBatch(work.gpu.workspace->deviceView(0, count), allTL.data(), allTA.data(), allTB.data(),
                                     allEdge.data(), allIndices.data(), N, gpuLib, tileLabW.data(), tileGridW.data(),
                                     tileTinyW.data(), tileEdgeW.data(), tileLbpW.data(), scoreUsePenalty,
                                     allScores.data(), *work.gpu.scoreWorkspace,
                                     cfg.benchmark ? &batchTimings : nullptr, 256ULL * 1024 * 1024,
                                     work.fastScore ? buffers.fastScores.data() : nullptr)
            : cuda::scoreBatch(count, allTL.data(), allTA.data(), allTB.data(), allGrid.data(), allTiny.data(),
                               allEdge.data(), allLBP.data(), allIndices.data(), N, gpuLib, tileLabW.data(),
                               tileGridW.data(), tileTinyW.data(), tileEdgeW.data(), tileLbpW.data(), scoreUsePenalty,
                               allScores.data(), cfg.benchmark ? &batchTimings : nullptr, 256ULL * 1024 * 1024,
                               work.gpu.scoreWorkspace.get(), work.fastScore ? buffers.fastScores.data() : nullptr);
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
    startPrefetch(work, first + count, nextCount);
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
        double *scores = work.fastScore ? work.fastSelectionRow.data() : &allScores[rowOffset];
        std::optional<RowHistory> history;
        if (work.fastScore)
        {
            history.emplace(indices, N, allRecords, cfg.usePenalty);
            work.wideHistoryRows += history->wide;
            std::fill_n(scores, N, std::numeric_limits<double>::max());
        }
        if (selection)
        {
            selection->clear();
            for (int j = 0; j < N; ++j)
            {
                selection->add(indices[j], scores[j]);
            }
            if (!selectExperimental(work, local, ti))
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
            const double score = work.fastScore ? buffers.fastScores[rowOffset + j] : scores[j];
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
                double grid4d = gridDistance(tileGrid4x4[local], work.libGrid4x4[indices[j]]);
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
        std::iota(work.idxs.begin(), work.idxs.end(), 0);
        int topN = std::min(cfg.topNRandom, std::min(N, validCount));
        std::partial_sort(work.idxs.begin(), work.idxs.begin() + topN, work.idxs.end(),
                          [&](int a, int b) { return scores[a] < scores[b]; });
        if (cfg.benchmark)
        {
            metrics.msSort += Ms(Clock::now() - sortStart).count();
        }
        thread_local std::mt19937 rng(std::random_device{}());
        int rankPos = std::uniform_int_distribution<int>(0, topN - 1)(
            engine.m_fixedSeed ? seededRng : rng); // 随机选取 0-based 索引，存储时转为 rank-1
        int pick = work.idxs[rankPos];
        int chosenLibIdx = indices[pick];
        bestLibIdx[ti] = chosenLibIdx;
        rememberDecision(ti, chosenLibIdx, rankPos, topN);
        // --analyze: 记录每个 tile 的详细匹配数据，用于后续分析报告
        if (cfg.analyze)
        {
            BenchmarkTimer analysisTimer(cfg.benchmark, metrics.msAnalysis);
            const auto &rec = allRecords[chosenLibIdx];
            double labD = labDistance(allTL[local], allTA[local], allTB[local], rec.avgL, rec.avgA, rec.avgB);
            double gridD = gridDistance8x8(allGrid[local], rec.gridLab, true);
            const auto &features = work.featureReader->get(chosenLibIdx);
            const auto *recTiny = features.tinyValid ? &features.tiny : nullptr;
            const auto *recLBP = features.lbpValid ? &features.lbp : nullptr;
            double tinyD = recTiny ? tinyMSE(allTiny[local], *recTiny) : 1.0;
            double edgeD = std::abs(allEdge[local] - rec.edgeDensity);
            double lbpD = recLBP ? lbpDistance(allLBP[local], *recLBP) : 1.0;
            double totalW = cfg.labWeight + cfg.gridWeight + cfg.tinyWeight + cfg.edgeWeight + cfg.lbpWeight;
            double featScore = (cfg.labWeight * labD + cfg.gridWeight * gridD + cfg.tinyWeight * tinyD +
                                cfg.edgeWeight * edgeD + cfg.lbpWeight * lbpD) /
                               totalW;
            analyzeScores.push_back(featScore);
            worstTiles.remember(featScore, static_cast<int>(analyzeScores.size()) - 1, ti, allTL[local], allTA[local],
                                allTB[local], allEdge[local], allGrid[local]);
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
                    gap = scores[work.idxs[1]] - winnerScore;
                }
                else // 未选第一名时，gap 为正
                {
                    gap = winnerScore - scores[work.idxs[0]];
                }
            }
            analyzeGaps.push_back(gap);
            analyzeRanks.push_back(rankPos + 1); // 1-based rank in sorted Top-N

            // ANN rank: winner 在 ANN 返回列表中的位置 (-1=未找到, 0=Top1)
            int annRank = -1;
            for (int j = 0; j < N; ++j)
            {
                if (allIndices[static_cast<size_t>(local) * static_cast<size_t>(N) + static_cast<size_t>(j)] ==
                    chosenLibIdx)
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
    return true;
}
} // namespace mosaicraft
