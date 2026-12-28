#pragma once

#include "core/AnalysisReport.h"

#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mosaicraft::detail
{
struct AnalysisSummary
{
    int sampleCount;
    std::vector<double> sortedScores;
    double scoreMean, scoreMin, scoreMax;
    double scoreP50, scoreP90, scoreP99;
    std::unordered_map<int, int> useCount;
    std::vector<std::pair<int, int>> topUsed;
    std::vector<std::pair<double, int>> worstIdx;
    int worstCount, top10Total;
};

AnalysisSummary summarizeMatches(const AnalysisReportContext &ctx, RuntimeContext *runtime);
void writeAnalysisHtml(const AnalysisReportContext &ctx, const AnalysisSummary &summary,
                       const std::string &anaDir, RuntimeContext *runtime);
} // namespace mosaicraft::detail
