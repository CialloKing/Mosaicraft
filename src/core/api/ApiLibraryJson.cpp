#include "core/ApiJson.h"

#include <utility>

namespace mosaicraft
{
nlohmann::json colorDistributionToJson(const ColorDistribution &distribution)
{
    return {{"axes", ColorDistribution::axes}, {"ab", distribution.ab}, {"hue", distribution.hue},
            {"lightness", distribution.lightness}, {"gray", distribution.gray}, {"total", distribution.total},
            {"hueLightness", distribution.hueLightness}, {"grayLightness", distribution.grayLightness},
            {"hueChroma", distribution.hueChroma}, {"chromaLimits", ColorDistribution::chromaLimits},
            {"neutralChroma", distribution.neutralChroma}};
}

nlohmann::json databaseStatsToJson(const DatabaseStats& stats)
{
    nlohmann::json histogram = nlohmann::json::array();
    for (const auto& bin : stats.lHistogram) {
        histogram.push_back({{"lo", bin.lo}, {"hi", bin.hi}, {"count", bin.count}});
    }
    return {
        {"empty", stats.empty},
        {"total", stats.total},
        {"featureWidth", stats.featureWidth},
        {"featureHeight", stats.featureHeight},
        {"gridDim", stats.gridDim},
        {"lab", {
            {"minL", stats.minL}, {"maxL", stats.maxL}, {"avgL", stats.avgL},
            {"minA", stats.minA}, {"maxA", stats.maxA}, {"avgA", stats.avgA},
            {"minB", stats.minB}, {"maxB", stats.maxB}, {"avgB", stats.avgB}
        }},
        {"brightness", {{"dark", stats.dark}, {"mid", stats.mid}, {"bright", stats.bright}}},
        {"lHistogram", histogram},
        {"colors", colorDistributionToJson(stats.colors)},
        {"coverageGaps", stats.coverageGaps}
    };
}

nlohmann::json databaseHealthToJson(const DatabaseHealth& health)
{
    return {
        {"missingFiles", health.missingFiles},
        {"unreadableFiles", health.unreadableFiles},
        {"invalidFeatures", health.invalidFeatures},
        {"corruptImages", health.corruptImages},
        {"empty", health.empty},
        {"total", health.total},
        {"brightness",
         {{"dark", health.dark},
          {"mid", health.mid},
          {"bright", health.bright},
          {"darkPct", health.darkPct},
          {"midPct", health.midPct},
          {"brightPct", health.brightPct}}},
        {"colorGamut", {{"minA", health.minA}, {"maxA", health.maxA}, {"minB", health.minB}, {"maxB", health.maxB}}},
        {"usage",
         {{"usedCount", health.usedCount},
          {"unusedCount", health.unusedCount},
          {"usedPct", health.usedPct},
          {"unusedPct", health.unusedPct}}},
        {"hotspot", {{"topHotspotCount", health.topHotspotCount}, {"topHotspotTilePct", health.topHotspotTilePct}}},
        {"warnings", health.warnings},
        {"recommendations", health.recommendations}};
}

nlohmann::json databaseUsageToJson(const DatabaseUsage& usage)
{
    nlohmann::json top = nlohmann::json::array();
    for (const auto& item : usage.top) {
        top.push_back({{"id", item.id}, {"runs", item.runs}, {"tiles", item.tiles}});
    }
    nlohmann::json unused = nlohmann::json::array();
    for (const auto& item : usage.unusedPreview) {
        unused.push_back({{"id", item.id}, {"filePath", item.filePath}});
    }
    return {
        {"empty", usage.empty},
        {"total", usage.total},
        {"top", top},
        {"unusedCount", usage.unusedCount},
        {"unusedPreview", unused}
    };
}

nlohmann::json databaseUsageExportToJson(const DatabaseUsageExport& info)
{
    nlohmann::json exported = nlohmann::json::array();
    for (const auto& item : info.exportedPreview) {
        exported.push_back({
            {"id", item.id},
            {"runs", item.runs},
            {"tiles", item.tiles},
            {"sourcePath", item.sourcePath},
            {"outputPath", item.outputPath}
        });
    }
    return {
        {"outputDir", info.outputDir},
        {"usedCount", info.usedCount},
        {"exportedCount", info.exportedCount},
        {"skippedCount", info.skippedCount},
        {"failedCount", info.failedCount},
        {"exportedPreview", exported},
        {"errors", info.errors}
    };
}

nlohmann::json databasePurgeToJson(const DatabasePurge& purge)
{
    nlohmann::json orphans = nlohmann::json::array();
    for (const auto& item : purge.orphanPreview) {
        orphans.push_back({
            {"id", item.id},
            {"filePath", item.filePath}
        });
    }
    return {
        {"dryRun", purge.dryRun},
        {"total", purge.total},
        {"orphanCount", purge.orphanCount},
        {"removedCount", purge.removedCount},
        {"failedCount", purge.failedCount},
        {"orphanPreview", orphans},
        {"errors", purge.errors},
        {"recommendations", purge.recommendations}
    };
}

nlohmann::json inspectResultToJson(const InspectResult& info)
{
    return {
        {"imagePath", info.imagePath},
        {"width", info.width},
        {"height", info.height},
        {"avgL", info.avgL},
        {"avgA", info.avgA},
        {"avgB", info.avgB},
        {"edgeDensity", info.edgeDensity},
        {"lbpEntropy", info.lbpEntropy},
        {"databaseAvailable", info.databaseAvailable},
        {"databaseTotal", info.databaseTotal},
        {"candidateMinL", info.candidateMinL},
        {"candidateMaxL", info.candidateMaxL},
        {"candidateCount", info.candidateCount},
        {"libraryMinL", info.libraryMinL},
        {"libraryMaxL", info.libraryMaxL},
        {"libraryAvgL", info.libraryAvgL},
        {"libraryDark", info.libraryDark},
        {"libraryMid", info.libraryMid},
        {"libraryBright", info.libraryBright}
    };
}
} // namespace mosaicraft
