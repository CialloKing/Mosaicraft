#include "AnalysisSummary.h"
#include "core/runtime/RuntimeContext.h"
#include "core/features/FeatureUtils.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <utility>

namespace mosaicraft::detail
{
AnalysisSummary summarizeMatches(const AnalysisReportContext &ctx, RuntimeContext *runtime)
{
    const auto &cfg = ctx.cfg;
    const int tilesX = ctx.tilesX;
    const auto &analyzeScores = ctx.analyzeScores;
    const auto &analyzeImageIds = ctx.analyzeImageIds;
    const auto &analyzeLabD = ctx.analyzeLabD;
    const auto &analyzeGridD = ctx.analyzeGridD;
    const auto &analyzeEdgeD = ctx.analyzeEdgeD;
    const auto &analyzeGaps = ctx.analyzeGaps;
    const auto &analyzeRanks = ctx.analyzeRanks;
    const auto &analyzeAnnRanks = ctx.analyzeAnnRanks;
    const auto &analyzeCat = ctx.analyzeCat;
    const double *analyzeGridCellSum = ctx.analyzeGridCellSum;
    const auto &worstTiles = ctx.worstTiles;

    int n = static_cast<int>(analyzeScores.size());
    std::vector<double> sortedScores = analyzeScores;
    std::sort(sortedScores.begin(), sortedScores.end());
    double scoreMean = 0, scoreMin = 1e30, scoreMax = 0;
    for (double s : analyzeScores)
    {
        scoreMean += s;
        if (s < scoreMin)
        {
            scoreMin = s;
        }
        if (s > scoreMax)
        {
            scoreMax = s;
        }
    }
    scoreMean /= n;
    double scoreP50 = sortedScores[n / 2];
    double scoreP90 = sortedScores[n * 9 / 10];
    double scoreP99 = sortedScores[n * 99 / 100];
    if (runtime)
    {
        runtime->qualitySummary({static_cast<uint64_t>(n), scoreMean, scoreP50, scoreP90, scoreP99});
    }

    double labSum = 0, gridSum = 0, edgeSum = 0;
    double labW = cfg.labWeight, gridW = cfg.gridWeight, edgeW = cfg.edgeWeight;
    double totalW = labW + gridW + cfg.tinyWeight + edgeW + cfg.lbpWeight;
    labW /= totalW;
    gridW /= totalW;
    edgeW /= totalW;
    for (int i = 0; i < n; ++i)
    {
        labSum += labW * analyzeLabD[i];
        gridSum += gridW * analyzeGridD[i];
        edgeSum += edgeW * analyzeEdgeD[i];
    }
    double contribTotal = labSum + gridSum + edgeSum;

    std::unordered_map<int, int> useCount;
    for (int id : analyzeImageIds)
    {
        useCount[id]++;
    }
    std::vector<std::pair<int, int>> topUsed;
    for (auto &[id, cnt] : useCount)
    {
        topUsed.push_back({cnt, id});
    }
    std::sort(topUsed.rbegin(), topUsed.rend());

    std::cout << "\n=== Match Quality Analysis ===\n";
    std::cout << "  Scores describe selected tiles before brightness adjustment and base-image overlay.\n";
    std::cout << "  Tiles: " << n << "\n";
    std::cout << "  Score: mean=" << std::fixed << std::setprecision(4) << scoreMean << " median=" << scoreP50
              << " p90=" << scoreP90 << " p99=" << scoreP99 << " max=" << scoreMax << "\n";
    std::cout << "  Feature contribution (LAB/Grid/Edge only):\n";
    if (contribTotal > 0)
    {
        std::cout << "    LAB=" << std::setprecision(1) << (labSum * 100 / contribTotal)
                  << "%  Grid=" << (gridSum * 100 / contribTotal) << "%  Edge=" << (edgeSum * 100 / contribTotal)
                  << "%\n";
    }
    if (!analyzeGaps.empty())
    {
        auto sortedGaps = analyzeGaps;
        std::sort(sortedGaps.begin(), sortedGaps.end());
        double gapMean = 0;
        for (double g : analyzeGaps)
        {
            gapMean += g;
        }
        gapMean /= analyzeGaps.size();
        std::cout << "  Winner-RunnerUp gap: mean=" << std::setprecision(4) << gapMean
                  << " median=" << sortedGaps[analyzeGaps.size() / 2]
                  << " p90=" << sortedGaps[analyzeGaps.size() * 9 / 10] << "\n";
    }
    if (!analyzeRanks.empty())
    {
        int rankBuckets[4] = {0, 0, 0, 0};
        for (int r : analyzeRanks)
        {
            if (r <= 3)
            {
                rankBuckets[r - 1]++;
            }
            else
            {
                rankBuckets[3]++;
            }
        }
        double total = static_cast<double>(analyzeRanks.size());
        std::cout << "  Winner rank in TopN: #1=" << std::setprecision(1) << (rankBuckets[0] * 100 / total)
                  << "% #2=" << (rankBuckets[1] * 100 / total) << "% #3=" << (rankBuckets[2] * 100 / total) << "%\n";
    }
    if (!analyzeAnnRanks.empty())
    {
        int annTop1 = 0, annTop5 = 0, annTop10 = 0, annTop20 = 0, annTop50 = 0;
        for (int r : analyzeAnnRanks)
        {
            if (r == 0)
            {
                annTop1++;
            }
            if (r < 5)
            {
                annTop5++;
            }
            if (r < 10)
            {
                annTop10++;
            }
            if (r < 20)
            {
                annTop20++;
            }
            if (r < 50)
            {
                annTop50++;
            }
        }
        double t = static_cast<double>(analyzeAnnRanks.size());
        std::cout << "  ANN recall: Top1=" << std::setprecision(1) << (annTop1 * 100 / t)
                  << "% Top5=" << (annTop5 * 100 / t) << "% Top10=" << (annTop10 * 100 / t)
                  << "% Top20=" << (annTop20 * 100 / t) << "%\n";
    }
    if (!analyzeCat.empty())
    {
        double catScores[4] = {0, 0, 0, 0};
        int catCounts[4] = {0, 0, 0, 0};
        const char *catNames[] = {"Smooth", "Edge", "Texture", "Normal"};
        for (int i = 0; i < static_cast<int>(analyzeCat.size()); ++i)
        {
            int c = analyzeCat[i];
            if (c >= 0 && c < 4)
            {
                catScores[c] += analyzeScores[i];
                catCounts[c]++;
            }
        }
        std::cout << "  Score by category:\n";
        for (int c = 0; c < 4; ++c)
        {
            if (catCounts[c] > 0)
            {
                std::cout << "    " << catNames[c] << "(" << catCounts[c] << "): " << std::setprecision(4)
                          << (catScores[c] / catCounts[c]) << "\n";
            }
        }
    }

    std::cout << "  Worst 5 tiles:\n";
    auto worstIdx = worstTiles.ranks();
    const int worstCount = static_cast<int>(worstIdx.size());
    for (int k = 0; k < std::min(5, worstCount); ++k)
    {
        int sample = worstIdx[k].second;
        int ti = worstTiles.at(sample).tile;
        int tx = ti % tilesX, ty = ti / tilesX;
        std::cout << "    (" << tx << "," << ty << ") score=" << std::fixed << std::setprecision(4)
                  << worstIdx[k].first;
        if (sample < static_cast<int>(analyzeCat.size()))
        {
            const char *cn = (analyzeCat[sample] == 0)   ? "Smooth"
                             : (analyzeCat[sample] == 1) ? "Edge"
                             : (analyzeCat[sample] == 2) ? "Texture"
                                                         : "Normal";
            std::cout << " [" << cn << "]";
        }
        std::cout << "\n";
    }
    {
        double cellSum = 0;
        for (int i = 0; i < 64; ++i)
        {
            cellSum += analyzeGridCellSum[i];
        }
        if (cellSum > 0)
        {
            std::cout << "  Grid 8x8 cell contribution (avg distance, lower=more important):\n";
            for (int r = 0; r < 8; ++r)
            {
                std::cout << "    ";
                for (int c = 0; c < 8; ++c)
                {
                    double val = analyzeGridCellSum[r * 8 + c] / n * 100.0;
                    std::cout << std::fixed << std::setprecision(1) << std::setw(5) << val;
                }
                std::cout << "\n";
            }
            double wTotal = 0;
            for (int i = 0; i < 64; ++i)
            {
                double d = analyzeGridCellSum[i] / n;
                if (d < 0.001)
                {
                    d = 0.001;
                }
                wTotal += 1.0 / d;
            }
            std::cout << "  Grid weights (auto-tuned): {";
            for (int r = 0; r < 8; ++r)
            {
                if (r > 0)
                {
                    std::cout << "   ";
                }
                for (int c = 0; c < 8; ++c)
                {
                    double w = (1.0 / (analyzeGridCellSum[r * 8 + c] / n)) / wTotal * 64.0;
                    std::cout << std::fixed << std::setprecision(2) << w;
                    if (r * 8 + c < 63)
                    {
                        std::cout << ",";
                    }
                }
                std::cout << (r < 7 ? "\n" : "}\n");
            }
        }
    }
    std::cout << "  Reuse: unique=" << useCount.size() << "/" << n << " ratio=" << std::setprecision(2)
              << (static_cast<double>(n) / useCount.size()) << "x\n";
    std::cout << "  Top 10 most used:\n";
    int top10Total = 0;
    for (int i = 0; i < std::min(10, static_cast<int>(topUsed.size())); ++i)
    {
        std::cout << "    id=" << topUsed[i].second << " : " << topUsed[i].first << " times\n";
        top10Total += topUsed[i].first;
    }
    std::cout << "  Top10 share: " << std::fixed << std::setprecision(1) << (100.0 * top10Total / n)
              << "% of all tiles\n";

    int freqDist[6] = {0};
    for (const auto &[id, cnt] : useCount)
    {
        if (cnt == 1)
        {
            freqDist[0]++;
        }
        else if (cnt == 2)
        {
            freqDist[1]++;
        }
        else if (cnt == 3)
        {
            freqDist[2]++;
        }
        else if (cnt <= 5)
        {
            freqDist[3]++;
        }
        else if (cnt <= 10)
        {
            freqDist[4]++;
        }
        else
        {
            freqDist[5]++;
        }
    }
    std::cout << "  Freq dist: 1x=" << freqDist[0] << " 2x=" << freqDist[1] << " 3x=" << freqDist[2]
              << " 4-5x=" << freqDist[3] << " 6-10x=" << freqDist[4] << " 10x+=" << freqDist[5] << "\n";

    return {n, std::move(sortedScores), scoreMean, scoreMin, scoreMax, scoreP50, scoreP90, scoreP99,
            std::move(useCount), std::move(topUsed), std::move(worstIdx), worstCount, top10Total};
}
} // namespace mosaicraft::detail
