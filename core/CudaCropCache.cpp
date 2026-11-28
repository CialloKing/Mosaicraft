#include "CudaCropCache.h"

#include "UnicodeIO.h"
#include "json.hpp"

#include <cmath>
#include <memory>
#include <sqlite3.h>
#include <utility>

namespace mosaicraft::detail
{
namespace
{
using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

Database open(const std::filesystem::path &path, int flags)
{
    sqlite3 *handle = nullptr;
    const int status = sqlite3_open_v2(pathToUtf8(path).c_str(), &handle, flags, nullptr);
    Database db(handle, sqlite3_close);
    if (status != SQLITE_OK)
    {
        db.reset();
    }
    else
    {
        sqlite3_busy_timeout(db.get(), 50);
    }
    return db;
}

Statement prepare(sqlite3 *db, const char *sql)
{
    sqlite3_stmt *handle = nullptr;
    sqlite3_prepare_v2(db, sql, -1, &handle, nullptr);
    return Statement(handle, sqlite3_finalize);
}
}

CudaCropCache::CudaCropCache(std::filesystem::path path, std::string key)
    : m_path(std::move(path)), m_key(std::move(key))
{
}

int CudaCropCache::hint(const CudaCropWorkload &workload, int limit) const noexcept
{
    try
    {
        auto db = open(m_path, SQLITE_OPEN_READONLY);
        if (!db)
        {
            return 0;
        }
        auto query = prepare(db.get(), "SELECT workload, sessions FROM cuda_crop_v1 WHERE key=?1 ORDER BY rowid DESC LIMIT 16");
        if (!query || sqlite3_bind_text(query.get(), 1, m_key.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK)
        {
            return 0;
        }
        while (sqlite3_step(query.get()) == SQLITE_ROW)
        {
            const auto *payload = reinterpret_cast<const char *>(sqlite3_column_text(query.get(), 0));
            const int sessions = sqlite3_column_int(query.get(), 1);
            if (!payload || sessions < 1 || sessions > limit)
            {
                continue;
            }
            try
            {
                const auto data = nlohmann::json::parse(payload);
                const CudaCropWorkload cached{data.at("sizes").get<decltype(workload.sizes)>(),
                                              data.at("pixels").get<double>(), data.at("png").get<std::size_t>()};
                if (std::isfinite(cached.pixels) && cached.pixels >= 0 && cached.png <= cached.count() && cached.comparable(workload))
                {
                    return sessions;
                }
            }
            catch (const nlohmann::json::exception &)
            {
                // A stale or malformed entry does not hide older valid candidates.
            }
        }
    }
    catch (...)
    {
        // An unavailable cache cannot stop normalization.
    }
    return 0;
}

void CudaCropCache::save(const CudaCropTuner::Result &result) const noexcept
{
    try
    {
        std::filesystem::create_directories(m_path.parent_path());
        auto db = open(m_path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        if (!db || sqlite3_exec(db.get(), "CREATE TABLE IF NOT EXISTS cuda_crop_v1 (key TEXT, workload TEXT,"
                                " sessions INTEGER, PRIMARY KEY(key, workload))", nullptr, nullptr, nullptr) != SQLITE_OK)
        {
            return;
        }
        auto insert = prepare(db.get(), "INSERT OR REPLACE INTO cuda_crop_v1 VALUES(?1, ?2, ?3)");
        const auto &shape = result.workload;
        const auto payload = nlohmann::json{{"sizes", shape.sizes}, {"pixels", shape.pixels}, {"png", shape.png}}.dump();
        if (insert && sqlite3_bind_text(insert.get(), 1, m_key.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
            sqlite3_bind_text(insert.get(), 2, payload.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
            sqlite3_bind_int(insert.get(), 3, result.sessions) == SQLITE_OK && sqlite3_step(insert.get()) == SQLITE_DONE)
        {
            sqlite3_exec(db.get(), "DELETE FROM cuda_crop_v1 WHERE rowid IN (SELECT rowid FROM cuda_crop_v1"
                                   " ORDER BY rowid DESC LIMIT -1 OFFSET 256)", nullptr, nullptr, nullptr);
        }
    }
    catch (...)
    {
        // Commits are advisory. A busy, unavailable or corrupt cache is safe to ignore.
    }
}
}
