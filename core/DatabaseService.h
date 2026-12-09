#pragma once
#include "ColorDistribution.h"

#include "MosaicService.h"

#include <cstdint>
#include <string>
#include <vector>

namespace mosaicraft
{

struct DatabaseRequest
{
    std::string dbPath = "library/mosaicraft.db";
    bool deep = false;
    bool dimensionsOnly = false;
    int neutralChroma = ColorDistribution::defaultNeutralChroma;
};

struct DatabaseUsageRequest
{
    std::string dbPath = "library/mosaicraft.db";
    int limit = 50;
    bool showUnused = false;
    bool sortByTiles = false;
    bool complete = false;
};

struct DatabaseUsageExportRequest
{
    std::string selection = "used";
    std::string dbPath = "library/mosaicraft.db";
    std::string outputDir;
    bool confirm = false;
};

struct DatabasePurgeRequest
{
    std::string dbPath = "library/mosaicraft.db";
    bool dryRun = true;
    bool confirm = false;
    bool complete = false;
    std::string assetKey;
    std::optional<std::vector<int>> approvedIds;
};

struct HistogramBin
{
    int lo = 0;
    int hi = 0;
    int count = 0;
};

struct DatabaseStats
{
    ColorDistribution colors;
    bool empty = true;
    int total = 0;
    std::string featureWidth;
    std::string featureHeight;
    int gridDim = 0;
    double minL = 0.0, maxL = 0.0, avgL = 0.0;
    double minA = 0.0, maxA = 0.0, avgA = 0.0;
    double minB = 0.0, maxB = 0.0, avgB = 0.0;
    int dark = 0, mid = 0, bright = 0;
    std::vector<HistogramBin> lHistogram;
    std::vector<std::string> coverageGaps;
};

struct DatabaseHealth
{
    int missingFiles = 0;
    int unreadableFiles = 0;
    int invalidFeatures = 0;
    int corruptImages = 0;
    bool empty = true;
    int total = 0;
    int dark = 0, mid = 0, bright = 0;
    double darkPct = 0.0, midPct = 0.0, brightPct = 0.0;
    double minA = 0.0, maxA = 0.0, minB = 0.0, maxB = 0.0;
    int usedCount = 0;
    int unusedCount = 0;
    double usedPct = 0.0;
    double unusedPct = 0.0;
    int topHotspotCount = 0;
    double topHotspotTilePct = 0.0;
    std::vector<std::string> warnings;
    std::vector<std::string> recommendations;
};

struct UsageItem
{
    int id = 0;
    int runs = 0;
    int tiles = 0;
    std::string filePath;
};

struct UnusedItem
{
    int id = 0;
    std::string filePath;
};

struct DatabaseUsage
{
    bool empty = true;
    int total = 0;
    std::string assetKey;
    std::vector<UsageItem> top;
    int unusedCount = 0;
    std::vector<UnusedItem> unusedPreview;
};

struct ExportedUsageItem
{
    int id = 0;
    int runs = 0;
    int tiles = 0;
    std::string sourcePath;
    std::string outputPath;
};

struct DatabaseUsageExport
{
    std::string outputDir;
    int usedCount = 0;
    int exportedCount = 0;
    int skippedCount = 0;
    int failedCount = 0;
    std::vector<ExportedUsageItem> exportedPreview;
    std::vector<std::string> errors;
};

struct OrphanRecord
{
    int id = 0;
    std::string filePath;
};

struct DatabasePurge
{
    bool dryRun = true;
    int total = 0;
    int orphanCount = 0;
    std::string assetKey;
    int removedCount = 0;
    int failedCount = 0;
    std::vector<OrphanRecord> orphanPreview;
    std::vector<std::string> errors;
    std::vector<std::string> recommendations;
};

struct DatabaseStatsResult
{
    ServiceResult status;
    DatabaseStats stats;
};

struct DatabaseHealthResult
{
    ServiceResult status;
    DatabaseHealth health;
};

struct DatabaseUsageResult
{
    ServiceResult status;
    DatabaseUsage usage;
};

struct DatabaseUsageExportResult
{
    ServiceResult status;
    DatabaseUsageExport exportInfo;
};

struct DatabasePurgeResult
{
    ServiceResult status;
    DatabasePurge purge;
};

class DatabaseService
{
public:
    DatabaseStatsResult stats(const DatabaseRequest& request, RuntimeContext *runtime = nullptr) const;
    DatabaseHealthResult health(const DatabaseRequest& request, RuntimeContext *runtime = nullptr) const;
    DatabaseUsageResult usage(const DatabaseUsageRequest& request, RuntimeContext *runtime = nullptr) const;
    DatabaseUsageExportResult exportUsage(const DatabaseUsageExportRequest& request, RuntimeContext *runtime = nullptr) const;
    ServiceResult removeMaterials(const std::string &dbPath, const std::string &assetKey,
                                  const std::vector<int> &ids, RuntimeContext &runtime) const;
    DatabasePurgeResult purge(const DatabasePurgeRequest& request, RuntimeContext *runtime = nullptr) const;
};

} // namespace mosaicraft
