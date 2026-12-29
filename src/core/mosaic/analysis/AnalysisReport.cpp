#include "AnalysisReport.h"
#include "AnalysisSummary.h"
#include "core/runtime/RuntimeContext.h"
#include "core/features/FeatureUtils.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "json.hpp"

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <utility>

namespace mosaicraft::detail
{
namespace
{
bool writeAnalysisThumbnail(RuntimeContext &runtime, const std::string &dir, const std::string &id,
                            const cv::Mat &image)
{
    const std::string path = dir + "/" + id + ".jpg";
    try
    {
        cv::Mat thumbnail = image;
        const int longestEdge = std::max(image.cols, image.rows);
        if (longestEdge > 256)
        {
            const double scale = 256.0 / longestEdge;
            cv::resize(image, thumbnail, {std::max(1, cvRound(image.cols * scale)),
                                          std::max(1, cvRound(image.rows * scale))}, 0, 0, cv::INTER_AREA);
        }
        if (imwriteUnicode(path, thumbnail, {cv::IMWRITE_JPEG_QUALITY, 85}))
        {
            runtime.artifact(id, "analysis-image", path, "image/jpeg");
            return true;
        }
    }
    catch (const std::exception &error)
    {
        runtime.emit("warning", "analysis_write_failed", error.what(), {}, path);
        return false;
    }
    runtime.emit("warning", "analysis_write_failed", "cannot write analysis thumbnail", {}, path);
    return false;
}

void writeAnalysisData(RuntimeContext &runtime, const std::string &dir, const nlohmann::json &data)
{
    const std::string path = dir + "/analysis-data.json";
    std::ofstream file(u8path(path), std::ios::binary);
    file << data;
    file.close();
    if (file)
    {
        runtime.artifact("analysis-data", "report", path, "application/json");
    }
    else
    {
        runtime.emit("warning", "analysis_write_failed", "cannot write analysis data", {}, path);
    }
}
} // namespace

std::unordered_map<int, int> writeAnalysisReport(const AnalysisReportContext &ctx, RuntimeContext *runtime)
{
    const auto &cfg = ctx.cfg;
    const auto &outputPath = ctx.outputPath;
    auto &target = ctx.target;
    const auto task = imageRead(runtime, ctx.cfg.threads);
    const int tilesX = ctx.tilesX;
    const int tilesY = ctx.tilesY;
    const int featW = ctx.featW;
    const int featH = ctx.featH;
    const int dbCount = ctx.dbCount;
    const auto &analyzeScores = ctx.analyzeScores;
    const auto &analyzeCat = ctx.analyzeCat;
    const double *analyzeGridCellSum = ctx.analyzeGridCellSum;
    const auto &worstTiles = ctx.worstTiles;
    const auto &allRecords = ctx.allRecords;
    const auto &selected = ctx.selected;

    if (!cfg.analyze || analyzeScores.empty() || analyzeGridCellSum == nullptr)
    {
        return {};
    }

    auto summary = summarizeMatches(ctx, runtime);
    const auto &sortedScores = summary.sortedScores;
    const auto scoreMin = summary.scoreMin;
    const auto scoreMax = summary.scoreMax;
    const auto scoreP50 = summary.scoreP50;
    const auto scoreP90 = summary.scoreP90;
    const auto scoreP99 = summary.scoreP99;
    const auto &topUsed = summary.topUsed;
    const auto &worstIdx = summary.worstIdx;
    const auto worstCount = summary.worstCount;

    std::string anaDir = outputPath;
    auto dp = anaDir.rfind('.');
    if (dp != std::string::npos)
    {
        anaDir = anaDir.substr(0, dp) + "_analysis";
    }
    else
    {
        anaDir += "_analysis";
    }
    std::error_code ec;
    std::filesystem::create_directories(u8path(anaDir), ec);
    if (ec)
    {
        if (runtime)
        {
            runtime->emit("warning", "analysis_write_failed", ec.message(), {}, anaDir);
        }
        else
        {
            std::cerr << "WARNING: analysis dir creation failed: " << ec.message() << std::endl;
        }
        return {};
    }

    std::string freqDir = anaDir + "/freq_rank";
    std::filesystem::create_directories(u8path(freqDir), ec);
    if (ec)
    {
        if (runtime)
        {
            runtime->emit("warning", "analysis_write_failed", ec.message(), {}, freqDir);
        }
        else
        {
            std::cerr << "WARNING: freq_rank dir creation failed: " << ec.message() << std::endl;
        }
        return {};
    }
    auto writeImage = [&](const std::string &path, const cv::Mat &image)
    {
        if (!imwriteUnicode(path, image) && runtime)
        {
            runtime->emit("warning", "analysis_write_failed", "cannot write report image", {}, path);
        }
    };
    int exported = 0;
    for (const auto &[cnt, id] : topUsed)
    {
        if (cnt < 2)
        {
            break;
        }
        for (int i = 0; i < dbCount; ++i)
        {
            if (allRecords[i].id == id && !allRecords[i].filePath.empty())
            {
                cv::Mat img = imreadUnicode(allRecords[i].filePath, cv::IMREAD_COLOR);
                if (!img.empty())
                {
                    std::string normFile = std::filesystem::path(allRecords[i].filePath).filename().string();
                    std::string fn = freqDir + "/rank" + (exported + 1 < 10 ? "0" : "") + std::to_string(exported + 1) +
                                     "_" + std::to_string(cnt) + "x_id" + std::to_string(id) + "_" + normFile;
                    writeImage(fn, img);
                    exported++;
                }
                break;
            }
        }
    }
    if (exported > 0)
    {
        std::cout << "  Frequency ranking: " << freqDir << "/ (x" << exported << ")\n";
    }

    auto webTiles = nlohmann::json::array();
    if (runtime && worstCount > 0)
    {
        runtime->advance("analysis_examples", 0, worstCount, "tiles", true);
    }
    for (int k = 0; k < worstCount; ++k)
    {
        int sample = worstIdx[k].second;
        int ti = worstTiles.at(sample).tile;
        int tx = ti % tilesX, ty = ti / tilesX;
        char fname[256];
        cv::Mat tileROI = target.readTile(ti, {tilesX, tilesY}, task);
        cv::Mat tileBig;
        cv::resize(tileROI, tileBig, cv::Size(featW, featH), 0, 0, cv::INTER_NEAREST);
        const char *cn = (sample < static_cast<int>(analyzeCat.size()) && analyzeCat[sample] == 0)   ? "S"
                         : (sample < static_cast<int>(analyzeCat.size()) && analyzeCat[sample] == 1) ? "E"
                         : (sample < static_cast<int>(analyzeCat.size()) && analyzeCat[sample] == 2) ? "T"
                                                                                                     : "N";
        snprintf(fname, sizeof(fname), "%s/worst_%02d_s%.4f_%s_tile.png", anaDir.c_str(), k, worstIdx[k].first, cn);
        writeImage(fname, tileBig);
        const std::string rank = std::to_string(k + 1);
        nlohmann::json webTile;
        if (runtime)
        {
            webTile = {{"row", ty}, {"column", tx}, {"score", worstIdx[k].first},
                       {"imageId", allRecords[selected[ti]].id}};
            const std::string targetId = "analysis-target-" + rank;
            if (writeAnalysisThumbnail(*runtime, anaDir, targetId, tileROI))
            {
                webTile["targetArtifactId"] = targetId;
            }
        }
        if (selected[ti] >= 0 && !allRecords[selected[ti]].filePath.empty())
        {
            cv::Mat match = imreadUnicode(allRecords[selected[ti]].filePath, cv::IMREAD_COLOR);
            if (!match.empty())
            {
                snprintf(fname, sizeof(fname), "%s/worst_%02d_match.png", anaDir.c_str(), k);
                writeImage(fname, match);
                const std::string matchId = "analysis-match-" + rank;
                if (runtime && writeAnalysisThumbnail(*runtime, anaDir, matchId, match))
                {
                    webTile["matchArtifactId"] = matchId;
                }
            }
        }
        if (runtime)
        {
            webTiles.push_back(std::move(webTile));
            runtime->advance("analysis_examples", k + 1, worstCount, "tiles", k + 1 == worstCount);
        }
    }
    std::cout << "  Worst tiles exported: " << anaDir << "/ (x" << worstCount << ")\n";

    {
        std::string rptPath = anaDir + "/worst_report.txt";
        std::ofstream rpt(u8path(rptPath));
        rpt << "=== Worst Tile Analysis ===\n";
        for (int k = 0; k < worstCount; ++k)
        {
            int sample = worstIdx[k].second;
            int ti = worstTiles.at(sample).tile, tx = ti % tilesX, ty = ti / tilesX;
            const auto &rec = allRecords[selected[ti]];
            double labD = labDistance(worstTiles.at(sample).lab[0], worstTiles.at(sample).lab[1],
                                      worstTiles.at(sample).lab[2], rec.avgL, rec.avgA, rec.avgB);
            double gridD = gridDistance8x8(
                std::vector<float>(worstTiles.at(sample).grid.begin(), worstTiles.at(sample).grid.end()), rec.gridLab,
                true);
            double edgeD = std::abs(worstTiles.at(sample).edge - rec.edgeDensity);
            rpt << "\n#" << (k + 1) << " tile(" << tx << "," << ty << ") score=" << worstIdx[k].first << "\n";
            rpt << "  Tile  LAB=" << worstTiles.at(sample).lab[0] << "," << worstTiles.at(sample).lab[1] << ","
                << worstTiles.at(sample).lab[2] << " Edge=" << worstTiles.at(sample).edge << "\n";
            rpt << "  Match LAB=" << rec.avgL << "," << rec.avgA << "," << rec.avgB << " Edge=" << rec.edgeDensity
                << "\n";
            rpt << "  Dists: LAB=" << labD << " Grid=" << gridD << " Edge=" << edgeD << "\n";
            std::string cause;
            if (labD > 0.3)
            {
                cause = "color mismatch (LAB dist " + std::to_string(labD).substr(0, 4) + ")";
            }
            else if (gridD > 0.5)
            {
                cause = "spatial mismatch (Grid dist " + std::to_string(gridD).substr(0, 4) + ")";
            }
            else if (worstTiles.at(sample).lab[0] < 60)
            {
                cause = "dark region (tile L=" + std::to_string((int)worstTiles.at(sample).lab[0]) + ")";
            }
            else if (rec.useCount > 10)
            {
                cause = "popular image penalty (used " + std::to_string(rec.useCount) + "x)";
            }
            else
            {
                cause = "combined mismatch";
            }
            rpt << "  Cause: " << cause << "\n";
        }
        rpt.close();
        if (runtime)
        {
            if (rpt)
            {
                runtime->artifact("analysis-text", "report", rptPath, "text/plain; charset=utf-8");
            }
            else
            {
                runtime->emit("warning", "analysis_write_failed", "cannot write text report", {}, rptPath);
            }
        }
        std::cout << "  Diagnosis report: " << rptPath << "\n";
    }

    std::string heatPath = anaDir + "/heatmap.png";
    double sMin = sortedScores.front(), sRange = sortedScores.back() - sMin;
    if (sRange < 0.001)
    {
        sRange = 0.001;
    }
    int cellW = cfg.tileW;
    int cellH = cfg.tileH;
    cv::Mat heat(tilesY * cellH, tilesX * cellW, CV_8UC3, cv::Scalar(64, 64, 64));
    const int webColumns = std::min(256, tilesX);
    const int webRows = std::min(256, tilesY);
    std::vector<int> webBins(runtime ? webColumns * webRows : 0, -1);
    std::array<uint64_t, 32> scoreHistogram{};
    const double webRange = scoreMax - scoreMin;
    int sample = 0;
    for (int ty = 0; ty < tilesY; ++ty)
    {
        for (int tx = 0; tx < tilesX; ++tx)
        {
            int ti = ty * tilesX + tx;
            if (selected[ti] < 0)
            {
                continue;
            }
            double s = analyzeScores[sample++];
            if (runtime && std::isfinite(s))
            {
                // 保留区域内最高误差，避免孤立的坏格在缩小时被平均掉。
                const auto column = static_cast<int64_t>(tx) * webColumns / tilesX;
                const auto row = static_cast<int64_t>(ty) * webRows / tilesY;
                int &bin = webBins[row * webColumns + column];
                const double ratio = webRange > 0 ? std::clamp((s - scoreMin) / webRange, 0.0, 1.0) : 0.0;
                bin = std::max(bin, static_cast<int>(std::lround(255 * ratio)));
                ++scoreHistogram[std::min<size_t>(scoreHistogram.size() - 1, static_cast<size_t>(ratio * scoreHistogram.size()))];
            }
            double t = (s - sMin) / sRange;
            cv::Vec3b color;
            if (t < 0.5)
            {
                color = cv::Vec3b(0, static_cast<uchar>(255 * t * 2), static_cast<uchar>(255 * (1 - t * 2)));
            }
            else
            {
                color = cv::Vec3b(0, static_cast<uchar>(255 * (1 - (t - 0.5) * 2)), static_cast<uchar>(255));
            }
            cv::rectangle(heat, cv::Rect(tx * cellW, ty * cellH, cellW, cellH), color, cv::FILLED);
        }
    }
    // 缩放到与原图一致的比例
    double srcAspect = (double)target.cols / target.rows;
    double heatAspect = (double)heat.cols / heat.rows;
    if (std::abs(srcAspect - heatAspect) > 0.01)
    {
        int newW = static_cast<int>(heat.rows * srcAspect);
        int newH = heat.rows;
        if (newW > heat.cols)
        {
            newW = heat.cols;
            newH = static_cast<int>(heat.cols / srcAspect);
        }
        if (newW > 1 && newH > 1)
        {
            cv::resize(heat, heat, cv::Size(newW, newH), 0, 0, cv::INTER_NEAREST);
        }
    }
    writeImage(heatPath, heat);
    std::cout << "  Heatmap: " << heatPath << "\n";
    if (runtime)
    {
        writeAnalysisData(*runtime, anaDir,
                          {{"grid", {{"columns", tilesX}, {"rows", tilesY}}},
                           {"scores", {{"min", scoreMin}, {"median", scoreP50}, {"p90", scoreP90},
                                        {"p99", scoreP99}, {"max", scoreMax}, {"histogram", scoreHistogram}}},
                           {"heatmap", {{"columns", webColumns}, {"rows", webRows}, {"bins", std::move(webBins)}}},
                           {"worst", std::move(webTiles)}});
    }

    writeAnalysisHtml(ctx, summary, anaDir, runtime);

    // 仅原实现到达提交点时返回计数；提前退出仍不更新图库使用统计。
    return std::move(summary.useCount);
}
} // namespace mosaicraft::detail
