#include "DatabaseService.h"

#include "Database.h"
#include "LibraryInspection.h"
#include "LibraryVisuals.h"
#include "MosaicPlanning.h"
#include "MosaicService.h"
#include "OutputPublication.h"
#include "UnicodeIO.h"
#include "WorkerPool.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>
#include <tuple>

namespace mosaicraft
{

DatabaseStatsResult DatabaseService::stats(const DatabaseRequest& request, RuntimeContext *runtime) const
{
    DatabaseStatsResult out;
    Database db(resolveDbPathForService(request.dbPath), Database::OpenMode::ReadOnly);
    if (!db.isOpen())
    {
        out.status = ServiceResult::failure(2, db.error(), db.errorCode(), "dbPath");
        return out;
    }

    if (request.dimensionsOnly)
    {
        // 自动填表只需要元数据，避免在输入路径时加载全库颜色统计。
        int width = 0, height = 0;
        if (!readLibraryDimensions(db, width, height))
        {
            out.status = ServiceResult::failure(2, "invalid library feature dimensions", "library_incompatible", "dbPath");
            return out;
        }
        out.stats.featureWidth = std::to_string(width);
        out.stats.featureHeight = std::to_string(height);
        out.status = ServiceResult::success("database dimensions read");
        return out;
    }

    Database::RecordReadProgress reportRead;
    if (runtime)
    {
        const auto total = db.totalCount();
        runtime->stage("reading_colors");
        reportRead = [runtime, total](size_t completed)
        {
            runtime->checkCanceled();
            runtime->advance("reading_colors", completed, total, "images", completed == size_t(total));
        };
        reportRead(0);
    }
    const auto all = db.averageColors(reportRead);
    if (runtime)
    {
        runtime->stage("analyzing");
    }
    out.stats.colors.neutralChroma = request.neutralChroma;
    out.stats.total = static_cast<int>(all.size());
    out.stats.empty = out.stats.total == 0;
    if (out.stats.empty)
    {
        out.status = ServiceResult::success("database is empty");
        return out;
    }

    out.stats.featureWidth = db.getMeta("feature_w");
    out.stats.featureHeight = db.getMeta("feature_h");
    out.stats.gridDim = 8 * 8 * 3;

    double sumL = 0.0, sumA = 0.0, sumB = 0.0;
    out.stats.minL = out.stats.minA = out.stats.minB = 255.0;
    out.stats.maxL = out.stats.maxA = out.stats.maxB = 0.0;

    if (runtime)
    {
        runtime->advance("analyzed_colors", 0, all.size(), "images", true);
    }
    for (size_t i = 0; i < all.size(); ++i)
    {
        const auto &[l, a, b] = all[i];
        out.stats.colors.add(l, a, b);
        out.stats.minL = std::min(out.stats.minL, l);
        out.stats.maxL = std::max(out.stats.maxL, l);
        out.stats.minA = std::min(out.stats.minA, a);
        out.stats.maxA = std::max(out.stats.maxA, a);
        out.stats.minB = std::min(out.stats.minB, b);
        out.stats.maxB = std::max(out.stats.maxB, b);
        sumL += l;
        sumA += a;
        sumB += b;
        if (lightnessBand(l) == 0)
        {
            ++out.stats.dark;
        }
        else if (lightnessBand(l) == 1)
        {
            ++out.stats.mid;
        }
        else
        {
            ++out.stats.bright;
        }
        if (runtime && ((i + 1) % 256 == 0 || i + 1 == all.size()))
        {
            runtime->advance("analyzed_colors", i + 1, all.size(), "images", i + 1 == all.size());
        }
    }

    out.stats.avgL = sumL / out.stats.total;
    out.stats.avgA = sumA / out.stats.total;
    out.stats.avgB = sumB / out.stats.total;

    for (int i = 0; i < 8; ++i)
    {
        out.stats.lHistogram.push_back({i * 32, i == 7 ? 255 : (i + 1) * 32 - 1,
                                        static_cast<int>(out.stats.colors.lightness[i])});
    }

    const auto coverage =
        libraryCoverage(100.0 * out.stats.dark / out.stats.total, 100.0 * out.stats.mid / out.stats.total,
                        out.stats.minA, out.stats.maxA, out.stats.minB, out.stats.maxB);
    for (const auto &[missing, name] :
         std::vector<std::pair<bool, const char *>>{{coverage.dark, "dark"},
                                                    {coverage.mid, "mid"},
                                                    {coverage.green, "green-deficient"},
                                                    {coverage.red, "red-deficient"},
                                                    {coverage.blue, "blue-deficient"},
                                                    {coverage.yellow, "yellow-deficient"}})
    {
        if (missing)
        {
            out.stats.coverageGaps.push_back(name);
        }
    }

    out.status = ServiceResult::success("database stats generated");
    return out;
}

DatabaseHealthResult DatabaseService::health(const DatabaseRequest& request, RuntimeContext *runtime) const
{
    if (runtime)
    {
        runtime->checkCanceled();
    }
    DatabaseHealthResult out;
    Database db(resolveDbPathForService(request.dbPath), Database::OpenMode::ReadOnly);
    if (!db.isOpen())
    {
        out.status = ServiceResult::failure(2, db.error(), db.errorCode(), "dbPath");
        return out;
    }
    const auto total = db.totalCount();
    Database::RecordReadProgress reportMetadata;
    if (runtime)
    {
        runtime->stage("reading_metadata");
        reportMetadata = [runtime, total](size_t completed)
        {
            runtime->checkCanceled();
            runtime->advance("reading_metadata", completed, total, "images", completed == size_t(total));
        };
        reportMetadata(0);
    }
    const auto all = db.metadataRecords(true, reportMetadata);
    out.health.total = static_cast<int>(all.size());
    if (out.health.total != total)
    {
        out.status = ServiceResult::failure(2, "cannot read all library metadata", "library_incompatible", "dbPath");
        return out;
    }
    Database::RecordReadProgress reportFeatures;
    if (runtime)
    {
        runtime->checkCanceled();
        runtime->stage("checking_features");
        reportFeatures = [runtime, total = out.health.total](size_t completed)
        {
            runtime->advance("checking_features", completed, total, "images", completed == size_t(total));
        };
        reportFeatures(0);
    }
    std::vector<int> invalid;
    try
    {
        invalid = db.invalidFeatureIds(reportFeatures);
    }
    catch (const std::exception &error)
    {
        out.status = ServiceResult::failure(2, error.what(), "library_incompatible", "dbPath");
        return out;
    }
    out.health.invalidFeatures = static_cast<int>(invalid.size());
    for (size_t i = 0; i < std::min<size_t>(invalid.size(), 50); ++i)
    {
        out.health.warnings.push_back("Invalid features for image " + std::to_string(invalid[i]));
    }
    if (runtime)
    {
        runtime->checkCanceled();
        runtime->stage("checking_database");
    }
    if (!db.checkIntegrity())
    {
        out.status = ServiceResult::failure(2, "SQLite integrity or foreign key check failed", "library_incompatible", "dbPath");
        return out;
    }
    out.health.empty = out.health.total == 0;
    if (out.health.empty)
    {
        out.status = ServiceResult::success("database is empty");
        return out;
    }

    out.health.minA = out.health.minB = 255.0;
    out.health.maxA = out.health.maxB = 0.0;
    size_t checked = 0;
    if (runtime)
    {
        runtime->stage("checking_files");
        runtime->advance("checking_files", 0, all.size(), "images");
    }
    struct FileCheck
    {
        LibraryFileState status;
        bool corrupt = false;
    };
    const auto checkFile = [&](const ImageRecord &record)
    {
        FileCheck check{inspectLibraryFile(record.filePath)};
        if (!request.deep || check.status != LibraryFileState::Available)
        {
            return check;
        }
        const auto image = imreadUnicode(record.filePath);
        if (image.empty())
        {
            check.corrupt = true;
            return check;
        }
        uint64_t hash = 14695981039346656037ULL;
        const auto bytes = image.total() * image.elemSize();
        for (size_t i = 0; i < bytes; ++i)
        {
            hash = (hash ^ image.data[i]) * 1099511628211ULL;
        }
        check.corrupt = std::to_string(hash) != record.fileHash;
        return check;
    };
    const auto summarizeFile = [&](const ImageRecord &r, const FileCheck &check)
    {
        out.health.missingFiles += check.status == LibraryFileState::Missing;
        out.health.unreadableFiles += check.status == LibraryFileState::Unreadable;
        out.health.corruptImages += check.corrupt;
        if (lightnessBand(r.avgL) == 0)
        {
            out.health.dark++;
        }
        else if (lightnessBand(r.avgL) == 1)
        {
            out.health.mid++;
        }
        else
        {
            out.health.bright++;
        }
        out.health.minA = std::min(out.health.minA, r.avgA);
        out.health.maxA = std::max(out.health.maxA, r.avgA);
        out.health.minB = std::min(out.health.minB, r.avgB);
        out.health.maxB = std::max(out.health.maxB, r.avgB);
        if (runtime)
        {
            ++checked;
            runtime->advance("checking_files", checked, all.size(), "images", checked == all.size());
        }
    };
    constexpr size_t batchSize = 128;
    const auto workers = cpuLimit();
    if (request.deep && all.size() >= batchSize && workers > 1)
    {
        // 解码和摘要可独立执行。只保留一批状态，由调用线程按原顺序汇总并报告进度。
        std::array<FileCheck, batchSize> checks{};
        WorkerPool pool(workers);
        for (size_t first = 0; first < all.size();)
        {
            const auto count = std::min(batchSize, all.size() - first);
            pool.run(count, [&](size_t i)
            {
                if (!runtime || !runtime->cancellationRequested())
                {
                    checks[i] = checkFile(all[first + i]);
                }
            });
            if (runtime)
            {
                runtime->checkCanceled();
            }
            for (size_t i = 0; i < count; ++i)
            {
                summarizeFile(all[first + i], checks[i]);
            }
            first += count;
        }
    }
    else
    {
        for (const auto &record : all)
        {
            if (runtime)
            {
                runtime->checkCanceled();
            }
            summarizeFile(record, checkFile(record));
        }
    }
    if (runtime)
    {
        runtime->stage("analyzing");
    }

    if (out.health.missingFiles > 0)
    {
        out.health.warnings.push_back("Missing image files: " + std::to_string(out.health.missingFiles));
        out.health.recommendations.push_back("Restore missing image files or run library purge");
    }
    out.health.darkPct = 100.0 * out.health.dark / out.health.total;
    out.health.midPct = 100.0 * out.health.mid / out.health.total;
    out.health.brightPct = 100.0 * out.health.bright / out.health.total;

    const auto coverage = libraryCoverage(out.health.darkPct, out.health.midPct, out.health.minA, out.health.maxA,
                                          out.health.minB, out.health.maxB);
    for (const auto &[missing, message] :
         std::vector<std::pair<bool, const char *>>{{coverage.dark, "Dark images severely underrepresented"},
                                                    {coverage.mid, "Mid-tone images underrepresented"},
                                                    {coverage.green, "Lacking green-toned images"},
                                                    {coverage.red, "Lacking red/warm-toned images"},
                                                    {coverage.blue, "Lacking blue/cool-toned images"},
                                                    {coverage.yellow, "Lacking yellow-toned images"}})
    {
        if (missing)
        {
            out.health.warnings.push_back(message);
        }
    }

    auto used = db.topUsedImages(0, true);
    out.health.usedCount = static_cast<int>(used.size());
    out.health.unusedCount = out.health.total - out.health.usedCount;
    out.health.usedPct = 100.0 * out.health.usedCount / out.health.total;
    out.health.unusedPct = 100.0 * out.health.unusedCount / out.health.total;
    if (out.health.unusedCount > out.health.total / 2)
        out.health.warnings.push_back(">50% images absent from recorded usage (historical usage may be incomplete)");

    if (!used.empty())
    {
        int64_t totalTiles = 0;
        for (const auto& item : used) totalTiles += std::get<2>(item);
        out.health.topHotspotCount = std::max(1, out.health.usedCount / 100);
        int64_t topTiles = 0;
        for (int i = 0; i < out.health.topHotspotCount && i < out.health.usedCount; ++i)
            topTiles += std::get<2>(used[i]);
        if (totalTiles > 0)
            out.health.topHotspotTilePct = 100.0 * topTiles / totalTiles;
        if (out.health.topHotspotTilePct > 20.0)
            out.health.warnings.push_back("Small subset dominates matching");
    }

    if (coverage.dark)
    {
        out.health.recommendations.push_back("Add night / indoor / low-light photos");
    }
    if (coverage.mid)
    {
        out.health.recommendations.push_back("Add overcast / shadow / twilight scenes");
    }
    if (coverage.green || coverage.red)
    {
        out.health.recommendations.push_back("Diversify green-red color range");
    }
    if (coverage.blue || coverage.yellow)
    {
        out.health.recommendations.push_back("Diversify blue-yellow color range");
    }
    if (out.health.unusedCount > out.health.total / 2)
        out.health.recommendations.push_back("Use library usage to inspect recorded targets and tile counts");

    const int failures = out.health.missingFiles + out.health.unreadableFiles + out.health.invalidFeatures + out.health.corruptImages;
    out.status = failures ? ServiceResult::failure(1, "library integrity check failed", "library_integrity_failed")
                          : ServiceResult::success("database health generated");
    return out;
}

static std::vector<ImageRecord> readMaintenanceRecords(Database &db, RuntimeContext *runtime)
{
    if (!runtime)
    {
        return db.metadataRecords();
    }
    const auto total = db.totalCount();
    runtime->stage("reading_metadata");
    const auto report = [&](size_t completed)
    {
        runtime->advance("reading_metadata", completed, total, "images", completed == size_t(total));
    };
    report(0);
    return db.metadataRecords(false, report);
}

DatabaseUsageResult DatabaseService::usage(const DatabaseUsageRequest& request, RuntimeContext *runtime) const
{
    DatabaseUsageResult out;
    Database db(resolveDbPathForService(request.dbPath), Database::OpenMode::Existing);
    if (!db.isOpen())
    {
        out.status = ServiceResult::failure(2, db.error(), db.errorCode(), "dbPath");
        return out;
    }

    auto all = readMaintenanceRecords(db, runtime);
    out.usage.total = static_cast<int>(all.size());
    if (runtime)
    {
        runtime->stage("summarizing_usage");
    }
    out.usage.assetKey = db.assetKey();
    std::unordered_map<int, const std::string *> paths;
    if (request.complete)
    {
        for (const auto &record : all)
        {
            paths.emplace(record.id, &record.filePath);
        }
    }
    auto top = db.topUsedImages(request.limit, request.sortByTiles);
    out.usage.empty = top.empty();
    for (const auto& item : top)
    {
        const auto [id, runs, tiles] = item;
        const auto path = paths.find(id);
        out.usage.top.push_back({id, runs, tiles, path == paths.end() ? std::string{} : *path->second});
    }

    if (request.showUnused)
    {
        auto used = db.topUsedImages(0, true);
        std::unordered_set<int> usedIds;
        for (const auto& item : used) usedIds.insert(std::get<0>(item));

        for (const auto& rec : all)
        {
            if (usedIds.count(rec.id)) continue;
            out.usage.unusedCount++;
            if (request.complete || out.usage.unusedPreview.size() < 50)
            {
                out.usage.unusedPreview.push_back({rec.id, rec.filePath});
            }
        }
    }

    out.status = ServiceResult::success(out.usage.empty
        ? "no usage data yet"
        : "database usage generated");
    return out;
}

DatabaseUsageExportResult DatabaseService::exportUsage(const DatabaseUsageExportRequest& request, RuntimeContext *runtime) const
{
    DatabaseUsageExportResult out;
    out.exportInfo.outputDir = request.outputDir;
    if (request.outputDir.empty())
    {
        out.status = ServiceResult::failure(1, "outputDir is required");
        return out;
    }
    if (!request.confirm)
    {
        out.status = ServiceResult::failure(1, "confirm is required to export used images");
        return out;
    }

    Database db(resolveDbPathForService(request.dbPath), Database::OpenMode::Existing);
    if (!db.isOpen())
    {
        out.status = ServiceResult::failure(2, db.error(), db.errorCode(), "dbPath");
        return out;
    }

    auto allRecs = readMaintenanceRecords(db, runtime);
    std::unordered_map<int, std::string> pathMap;
    for (const auto& rec : allRecs)
    {
        pathMap[rec.id] = rec.filePath;
    }

    if (request.selection != "used" && request.selection != "unused" && request.selection != "all")
    {
        out.status = ServiceResult::failure(1, "selection must be used, unused or all");
        return out;
    }
    auto allUsed = db.topUsedImages(0, true);
    if (request.selection != "used")
    {
        std::unordered_set<int> usedIds;
        for (const auto &entry : allUsed)
        {
            usedIds.insert(std::get<0>(entry));
        }
        if (request.selection == "unused")
        {
            allUsed.clear();
        }
        for (const auto &rec : allRecs)
        {
            if (!usedIds.count(rec.id))
            {
                allUsed.emplace_back(rec.id, 0, 0);
            }
        }
    }
    out.exportInfo.usedCount = static_cast<int>(allUsed.size());

    try
    {
        protectOutput(request.outputDir, {pathToUtf8(u8path(db.path()).parent_path())});
        std::filesystem::create_directories(u8path(request.outputDir));
    }
    catch (const std::exception& e)
    {
        out.status = ServiceResult::failure(1, "cannot create output directory: " + std::string(e.what()));
        return out;
    }

    if (runtime)
    {
        runtime->stage("exporting_assets");
        runtime->advance("exported_assets", 0, allUsed.size(), "images", true);
    }
    for (size_t i = 0; i < allUsed.size(); ++i)
    {
        // This counter measures examined records, including skipped files.
        const auto report = [&]()
        {
            if (runtime)
            {
                runtime->advance("exported_assets", i + 1, allUsed.size(), "images", i + 1 == allUsed.size());
            }
        };
        auto [id, runs, tiles] = allUsed[i];
        auto it = pathMap.find(id);
        if (it == pathMap.end())
        {
            out.exportInfo.skippedCount++;
            out.exportInfo.errors.push_back("missing database path for id=" + std::to_string(id));
            report();
            continue;
        }

        const std::string& srcPath = it->second;
        if (!std::filesystem::exists(u8path(srcPath)))
        {
            out.exportInfo.skippedCount++;
            out.exportInfo.errors.push_back("source file missing for id=" + std::to_string(id) + ": " + srcPath);
            report();
            continue;
        }

        auto dotPos = srcPath.find_last_of('.');
        std::string ext = (dotPos != std::string::npos) ? srcPath.substr(dotPos) : "";
        char fileName[512];
        std::snprintf(fileName, sizeof(fileName), "rank%04zu_%druns_%dtiles_id%d%s",
                      i + 1, runs, tiles, id, ext.c_str());

        auto dstPath = u8path(request.outputDir) / u8path(fileName);
        try
        {
            std::filesystem::copy_file(u8path(srcPath), dstPath,
                std::filesystem::copy_options::overwrite_existing);
            out.exportInfo.exportedCount++;
            if (out.exportInfo.exportedPreview.size() < 50)
            {
                out.exportInfo.exportedPreview.push_back({
                    id,
                    runs,
                    tiles,
                    srcPath,
                    pathToUtf8(dstPath)
                });
            }
        }
        catch (const std::exception& e)
        {
            out.exportInfo.failedCount++;
            out.exportInfo.errors.push_back("failed to export id=" + std::to_string(id) + ": " + e.what());
        }
        report();
    }

    if (out.exportInfo.failedCount > 0)
    {
        out.status = ServiceResult::failure(1, "usage export completed with errors");
        return out;
    }

    out.status = ServiceResult::success("used images exported");
    return out;
}

ServiceResult DatabaseService::removeMaterials(const std::string &dbPath, const std::string &assetKey,
                                               const std::vector<int> &ids, RuntimeContext &runtime) const
{
    Database db(resolveDbPathForService(dbPath), Database::OpenMode::ExclusiveExisting);
    if (!db.isOpen())
    {
        return ServiceResult::failure(2, db.error(), db.errorCode(), "dbPath");
    }
    if (assetKey.empty() || assetKey != db.assetKey())
    {
        return ServiceResult::failure(1, "The library changed. Refresh the material list and try again.");
    }
    runtime.checkCanceled();
    if (!db.removeImages(ids))
    {
        return ServiceResult::failure(2, "Could not remove library materials.");
    }
    return ServiceResult::success("Library materials removed.");
}

DatabasePurgeResult DatabaseService::purge(const DatabasePurgeRequest& request, RuntimeContext *runtime) const
{
    DatabasePurgeResult out;
    out.purge.dryRun = request.dryRun;

    Database db(resolveDbPathForService(request.dbPath),
                request.dryRun ? Database::OpenMode::ReadOnly : Database::OpenMode::ExclusiveExisting);
    if (!db.isOpen())
    {
        out.status = ServiceResult::failure(2, db.error(), db.errorCode(), "dbPath");
        return out;
    }

    auto all = readMaintenanceRecords(db, runtime);
    out.purge.total = static_cast<int>(all.size());
    out.purge.assetKey = db.assetKey();
    if (!request.assetKey.empty() && request.assetKey != out.purge.assetKey)
    {
        out.status = ServiceResult::failure(1, "The library changed. Scan for missing materials again.");
        return out;
    }
    const auto approved = request.approvedIds
        ? std::unordered_set<int>(request.approvedIds->begin(), request.approvedIds->end()) : std::unordered_set<int>{};

    std::vector<OrphanRecord> orphans;
    if (runtime)
    {
        runtime->stage("scanning_orphans");
        runtime->advance("checked_orphans", 0, all.size(), "images", true);
    }
    for (size_t i = 0; i < all.size(); ++i)
    {
        const auto &rec = all[i];
        if ((!request.approvedIds || approved.count(rec.id)) &&
            inspectLibraryFile(rec.filePath) == LibraryFileState::Missing)
        {
            orphans.push_back({rec.id, rec.filePath});
        }
        if (runtime && ((i + 1) % 64 == 0 || i + 1 == all.size()))
        {
            runtime->advance("checked_orphans", i + 1, all.size(), "images", i + 1 == all.size());
        }
    }

    out.purge.orphanCount = static_cast<int>(orphans.size());
    for (const auto& orphan : orphans)
    {
        if (!request.complete && out.purge.orphanPreview.size() >= 50)
        {
            break;
        }
        out.purge.orphanPreview.push_back(orphan);
    }

    if (orphans.empty())
    {
        out.status = ServiceResult::success("no orphan records found");
        return out;
    }

    out.purge.recommendations.push_back("Only confirmed missing image records are eligible for removal.");

    if (request.dryRun)
    {
        out.status = ServiceResult::success("orphan records found");
        return out;
    }

    if (!request.confirm)
    {
        out.status = ServiceResult::failure(1, "confirm is required to purge orphan records");
        return out;
    }

    std::vector<int> ids;
    for (const auto &orphan : orphans)
    {
        ids.push_back(orphan.id);
    }
    if (runtime)
    {
        runtime->checkCanceled();
        runtime->stage("committing_purge");
    }
    if (!db.removeImages(ids))
    {
        out.status = ServiceResult::failure(2, "purge transaction failed; files preserved");
        return out;
    }
    out.purge.removedCount = static_cast<int>(ids.size());
    if (out.purge.failedCount > 0)
    {
        out.status = ServiceResult::failure(1, "purge completed with errors");
        return out;
    }

    out.status = ServiceResult::success("orphan records purged");
    return out;
}

} // namespace mosaicraft
