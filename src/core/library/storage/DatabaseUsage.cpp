#include "Database.h"
#include "LibraryPaths.h"
#include "core/runtime/platform/UnicodeIO.h"

#include <sqlite3.h>
#include <iostream>
#include <stdexcept>
#include <string>
#include <algorithm>
#include <array>
#include <vector>

namespace mosaicraft
{
// ============================================================
// 使用统计
// ============================================================

std::vector<std::array<double, 3>> Database::averageColors(const RecordReadProgress &progress)
{
    sqlite3_stmt *statement = nullptr;
    if (!m_db || sqlite3_prepare_v2(m_db, "SELECT avg_l, avg_a, avg_b FROM images", -1, &statement, nullptr) != SQLITE_OK)
    {
        return {};
    }
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> cleanup(statement, sqlite3_finalize);
    std::vector<std::array<double, 3>> result;
    while (sqlite3_step(statement) == SQLITE_ROW)
    {
        result.push_back({sqlite3_column_double(statement, 0), sqlite3_column_double(statement, 1),
                          sqlite3_column_double(statement, 2)});
        if (progress && result.size() % 256 == 0)
        {
            progress(result.size());
        }
    }
    if (progress && result.size() % 256 != 0)
    {
        progress(result.size());
    }
    return result;
}

bool Database::recordRunUsage(const std::unordered_map<int, int> &imageUseCount,
                              const std::string &targetHash, const std::string &targetPath)
{
    if (imageUseCount.empty())
    {
        return true;
    }
    if (!m_db || targetHash.empty() || !beginImmediateTransaction())
    {
        return false;
    }

    const bool wrote = [&]()
    {
        const auto prepare = [&](const char *sql)
        {
            sqlite3_stmt *statement = nullptr;
            sqlite3_prepare_v2(m_db, sql, -1, &statement, nullptr);
            return std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>(statement, sqlite3_finalize);
        };
        const auto target = prepare("INSERT INTO target_runs(target_hash,first_path,run_count,last_used) "
                                    "VALUES(?1,?2,1,datetime('now')) ON CONFLICT(target_hash) DO UPDATE SET "
                                    "run_count=run_count+1,last_used=datetime('now')");
        const auto pair = prepare("INSERT INTO image_target_runs(image_id,target_hash) VALUES(?1,?2) "
                                  "ON CONFLICT(image_id,target_hash) DO NOTHING");
        const auto usage = prepare("INSERT INTO usage_stats(image_id,total_tiles,last_used) "
                                   "VALUES(?1,?2,datetime('now')) ON CONFLICT(image_id) DO UPDATE SET "
                                   "total_tiles=total_tiles+?2,last_used=datetime('now')");
        const auto bindHash = [&](sqlite3_stmt *stmt, int index)
        {
            return sqlite3_bind_text(stmt, index, targetHash.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK;
        };
        if (!target || !pair || !usage || !bindHash(target.get(), 1) || !bindHash(pair.get(), 2) ||
            sqlite3_bind_text(target.get(), 2, targetPath.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK ||
            sqlite3_step(target.get()) != SQLITE_DONE)
        {
            return false;
        }
        for (const auto &[id, tiles] : imageUseCount)
        {
            if (sqlite3_bind_int(pair.get(), 1, id) != SQLITE_OK || sqlite3_step(pair.get()) != SQLITE_DONE ||
                sqlite3_reset(pair.get()) != SQLITE_OK || sqlite3_bind_int(usage.get(), 1, id) != SQLITE_OK ||
                sqlite3_bind_int(usage.get(), 2, tiles) != SQLITE_OK || sqlite3_step(usage.get()) != SQLITE_DONE ||
                sqlite3_reset(usage.get()) != SQLITE_OK)
            {
                return false;
            }
        }
        return true;
    }();
    if (wrote && commitTransaction())
    {
        return true;
    }
    rollbackTransaction();
    return false;
}

std::vector<std::tuple<int, int, int>> Database::topUsedImages(int limit, bool sortByTiles)
{
    std::vector<std::tuple<int, int, int>> result;
    if (!m_db || !beginTransaction())
    {
        return result;
    }
    const std::string sql = std::string("SELECT usage_stats.image_id, (SELECT count(*) FROM image_target_runs "
                            "WHERE image_id=usage_stats.image_id) AS tracked_runs,total_tiles "
                            "FROM usage_stats JOIN images ON images.id=usage_stats.image_id ORDER BY " ) +
                            (sortByTiles ? "total_tiles DESC, tracked_runs DESC" : "tracked_runs DESC, total_tiles DESC") +
                            ", usage_stats.image_id ASC" + (limit > 0 ? " LIMIT " + std::to_string(limit) : "");
    const auto append = [](void *data, int, char **values, char **)
    {
        auto &rows = *static_cast<std::vector<std::tuple<int, int, int>> *>(data);
        rows.emplace_back(std::atoi(values[0]), std::atoi(values[1]), values[2] ? std::atoi(values[2]) : 0);
        return 0;
    };
    if (sqlite3_exec(m_db, sql.c_str(), append, &result, nullptr) != SQLITE_OK || !commitTransaction())
    {
        rollbackTransaction();
        result.clear();
    }
    return result;
}
} // namespace mosaicraft
