#include "AnalysisSummary.h"
#include "core/runtime/RuntimeContext.h"
#include "core/runtime/platform/UnicodeIO.h"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <iostream>

namespace mosaicraft::detail
{
void writeAnalysisHtml(const AnalysisReportContext &ctx, const AnalysisSummary &summary,
                       const std::string &anaDir, RuntimeContext *runtime)
{
    const int totalTiles = ctx.totalTiles;
    const int tilesX = ctx.tilesX;
    const int tilesY = ctx.tilesY;
    const int outTileW = ctx.outTileW;
    const int outTileH = ctx.outTileH;
    const int matched = ctx.matchedTiles > 0 ? ctx.matchedTiles : totalTiles;
    const auto &analyzeScores = ctx.analyzeScores;
    const auto &analyzeCat = ctx.analyzeCat;
    const auto &worstTiles = ctx.worstTiles;

    const auto n = summary.sampleCount;
    const auto scoreMean = summary.scoreMean;
    const auto scoreMax = summary.scoreMax;
    const auto scoreP50 = summary.scoreP50;
    const auto scoreP90 = summary.scoreP90;
    const auto scoreP99 = summary.scoreP99;
    const auto &useCount = summary.useCount;
    const auto &topUsed = summary.topUsed;
    const auto &worstIdx = summary.worstIdx;
    const auto worstCount = summary.worstCount;
    const auto top10Total = summary.top10Total;

    std::string htmlPath = anaDir + "/report.html";
    std::ofstream html(u8path(htmlPath));
    if (html.is_open())
    {
        html << "<!DOCTYPE html><html><head><meta charset=\"UTF-8\">\n";
        html << "<title>Mosaicraft Analysis</title>\n";
        html << "<style>body{font-family:system-ui,sans-serif;max-width:960px;margin:0 auto;padding:20px;"
             << "background:#1a1a2e;color:#e0e0e0}h1{color:#e94560}h2{color:#f0a500;border-bottom:1px solid #333}"
             << "table{border-collapse:collapse;width:100%;margin:10px 0}"
             << "th,td{border:1px solid #444;padding:8px;text-align:right}th{background:#16213e;color:#f0a500}"
             << "tr:nth-child(even){background:#0f3460}.good{color:#4ecca3}.warn{color:#f0a500}.bad{color:#e94560}"
             << ".bar{display:inline-block;height:12px;background:#e94560;border-radius:2px}"
             << "</style></head><body>\n";
        html << "<h1>&#55356;&#57211; Mosaicraft Analysis Report</h1>\n";

        html << "<h2>Overview</h2><table>\n";
        html << "<tr><th>Tiles</th><td>" << totalTiles << "</td></tr>\n";
        html << "<tr><th>Output</th><td>" << (tilesX * outTileW) << " x " << (tilesY * outTileH) << "</td></tr>\n";
        html << "<tr><th>Matched</th><td>" << matched << " / " << totalTiles << "</td></tr>\n";
        html << "</table>\n";

        html << "<h2>Match Quality</h2><p>Scores describe selected tiles before brightness adjustment and "
             << "base-image overlay, not the final composited image.</p><table>\n";
        html << "<tr><th>Score Mean</th><td>" << scoreMean << "</td></tr>\n";
        html << "<tr><th>Score Median</th><td>" << scoreP50 << "</td></tr>\n";
        html << "<tr><th>Score P90</th><td>" << scoreP90 << "</td></tr>\n";
        html << "<tr><th>Score P99</th><td>" << scoreP99 << "</td></tr>\n";
        html << "<tr><th>Score Max</th><td class=\"warn\">" << scoreMax << "</td></tr>\n";
        html << "</table>\n";

        {
            int histBins[10] = {0};
            for (double s : analyzeScores)
            {
                int bi = static_cast<int>(s * 30);
                if (bi < 0)
                {
                    bi = 0;
                }
                if (bi > 9)
                {
                    bi = 9;
                }
                histBins[bi]++;
            }
            int histMax = 1;
            for (int h : histBins)
            {
                if (h > histMax)
                {
                    histMax = h;
                }
            }
            html << "<h2>Score Distribution</h2>\n";
            html << "<div style=\"font-family:monospace;font-size:12px;line-height:1.4\">\n";
            for (int i = 0; i < 10; ++i)
            {
                int w = (int)(60.0 * histBins[i] / histMax);
                double lo = i * 0.033;
                html << "<span style=\"color:#888\">" << std::fixed << std::setprecision(2) << lo << "</span> "
                     << "<span style=\"background:#e94560;display:inline-block;width:" << w << "px;height:12px\" "
                     << "title=\"" << histBins[i] << " tiles\"></span> " << histBins[i] << "<br>\n";
            }
            html << "</div>\n";
        }

        html << "<h2>Diversity</h2><table>\n";
        html << "<tr><th>Unique Images</th><td>" << useCount.size() << " / " << n << "</td></tr>\n";
        html << "<tr><th>Reuse Ratio</th><td>" << std::fixed << std::setprecision(2) << (double)n / useCount.size()
             << "x</td></tr>\n";
        html << "<tr><th>Top10 Share</th><td>" << std::setprecision(1) << (100.0 * top10Total / n) << "%</td></tr>\n";
        html << "</table>\n";

        html << "<h2>Top 10 Most Used</h2><table>\n";
        html << "<tr><th>Rank</th><th>Image ID</th><th>Uses</th><th>Bar</th></tr>\n";
        int topMax = topUsed.empty() ? 1 : topUsed[0].first;
        for (int i = 0; i < std::min(10, (int)topUsed.size()); ++i)
        {
            int w = (int)(100.0 * topUsed[i].first / topMax);
            html << "<tr><td>" << (i + 1) << "</td><td>" << topUsed[i].second << "</td><td>" << topUsed[i].first
                 << "</td><td><span class=\"bar\" style=\"width:" << w << "px\"></span></td></tr>\n";
        }
        html << "</table>\n";

        html << "<h2>Frequency Distribution</h2><table>\n";
        html << "<tr><th>Category</th><th>Count</th><th>%</th></tr>\n";
        const char *catNames[] = {"1x", "2x", "3x", "4-5x", "6-10x", "10x+"};
        int htmlFreqDist[6] = {0};
        for (const auto &[id, cnt] : useCount)
        {
            if (cnt == 1)
            {
                htmlFreqDist[0]++;
            }
            else if (cnt == 2)
            {
                htmlFreqDist[1]++;
            }
            else if (cnt == 3)
            {
                htmlFreqDist[2]++;
            }
            else if (cnt <= 5)
            {
                htmlFreqDist[3]++;
            }
            else if (cnt <= 10)
            {
                htmlFreqDist[4]++;
            }
            else
            {
                htmlFreqDist[5]++;
            }
        }
        for (int i = 0; i < 6; ++i)
        {
            html << "<tr><td>" << catNames[i] << "</td><td>" << htmlFreqDist[i] << "</td><td>" << std::setprecision(1)
                 << (100.0 * htmlFreqDist[i] / n) << "%</td></tr>\n";
        }
        html << "</table>\n";

        html << "<h2>Worst Tiles Gallery (Top 10)</h2>\n";
        html << "<div style=\"display:grid;grid-template-columns:repeat(5,1fr);gap:8px\">\n";
        constexpr int kShowWorst = 10;
        for (int k = 0; k < std::min(kShowWorst, worstCount); ++k)
        {
            int sample = worstIdx[k].second;
            int ti = worstTiles.at(sample).tile;
            int tx = ti % tilesX, ty = ti / tilesX;
            const char *cn = (sample < (int)analyzeCat.size() && analyzeCat[sample] == 0)   ? "S"
                             : (sample < (int)analyzeCat.size() && analyzeCat[sample] == 1) ? "E"
                             : (sample < (int)analyzeCat.size() && analyzeCat[sample] == 2) ? "T"
                                                                                            : "N";
            const char *cnFull = cn[0] == 'S' ? "Smooth" : cn[0] == 'E' ? "Edge" : cn[0] == 'T' ? "Texture" : "Normal";
            html << "<div style=\"background:#0f3460;padding:4px;text-align:center\">\n";
            html << "<img src=\"worst_" << std::setfill('0') << std::setw(2) << k << "_s" << std::fixed
                 << std::setprecision(4) << worstIdx[k].first << "_" << cn
                 << "_tile.png\" style=\"width:90px;height:160px\"><br>\n";
            html << "<img src=\"worst_" << std::setfill('0') << std::setw(2) << k
                 << "_match.png\" style=\"width:90px;height:160px;margin-top:2px\"><br>\n";
            html << "<span style=\"font-size:10px;color:#aaa\">(" << tx << "," << ty << ") " << std::setprecision(3)
                 << worstIdx[k].first << " " << cnFull << "</span>\n";
            html << "</div>\n";
        }
        html << "</div>\n";

        html << "<p>Heatmap: <a href=\"heatmap.png\">heatmap.png</a></p>\n";
        html << "</body></html>";
        html.close();
        if (runtime && html)
        {
            runtime->artifact("analysis-html", "report", htmlPath, "text/html; charset=utf-8");
        }
        std::cout << "  HTML report: " << htmlPath << "\n";
    }

    if (runtime && !html)
    {
        // 报告写入失败仍沿用原先的尽力生成和使用统计提交规则。
        runtime->emit("warning", "analysis_write_failed", "cannot write HTML report", {}, htmlPath);
    }
}
} // namespace mosaicraft::detail
