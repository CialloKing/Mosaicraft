#include "CudaCropCache.h"

#include "core/runtime/platform/UnicodeIO.h"
#include "json.hpp"

#include <algorithm>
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

std::string workloadJson(const CudaCropWorkload &workload)
{
    return nlohmann::json{{"sizes", workload.sizes}, {"pixels", workload.pixels}, {"png", workload.png}}.dump();
}

bool comparable(const char *payload, const CudaCropWorkload &workload)
{
    const auto data = nlohmann::json::parse(payload);
    const CudaCropWorkload cached{data.at("sizes").get<decltype(workload.sizes)>(), data.at("pixels").get<double>(),
                                 data.at("png").get<std::size_t>()};
    return std::isfinite(cached.pixels) && cached.pixels >= 0 && cached.png <= cached.count() && cached.comparable(workload);
}

struct CachedPerformance
{
    sqlite3_int64 row = 0;
    CudaCropPerformance performance;
};

auto readPerformance(sqlite3 *db, const std::string &key, const CudaCropWorkload &workload)
{
    std::array<CachedPerformance, kCudaCropMaxSessions + 1> records{};
    auto query = prepare(db, "SELECT rowid, workload, sessions, runs, windows, rate, deviation, peak, throttles "
                            "FROM cuda_crop_v2 WHERE key=?1 ORDER BY rowid DESC LIMIT 32");
    if (!query || sqlite3_bind_text(query.get(), 1, key.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK)
    {
        return records;
    }
    while (sqlite3_step(query.get()) == SQLITE_ROW)
    {
        const int sessions = sqlite3_column_int(query.get(), 2);
        const auto *shape = reinterpret_cast<const char *>(sqlite3_column_text(query.get(), 1));
        if (sessions < 1 || sessions > kCudaCropMaxSessions || records[sessions].row || !shape)
        {
            continue;
        }
        const auto runs = sqlite3_column_int64(query.get(), 3), windows = sqlite3_column_int64(query.get(), 4);
        const auto rate = sqlite3_column_double(query.get(), 5), deviation = sqlite3_column_double(query.get(), 6);
        const auto peak = sqlite3_column_int64(query.get(), 7), throttles = sqlite3_column_int64(query.get(), 8);
        if (runs < 0 || windows < runs || windows > 1'000'000'000 || !std::isfinite(rate) ||
            (windows ? runs == 0 || rate <= 0 : rate != 0 || throttles == 0) ||
            !std::isfinite(deviation) || deviation < 0 || peak < 0 || throttles < 0 || throttles > 1'000'000'000)
        {
            continue;
        }
        try
        {
            if (comparable(shape, workload))
            {
                records[sessions] = {sqlite3_column_int64(query.get(), 0), {sessions, static_cast<std::size_t>(runs),
                    static_cast<std::size_t>(windows), static_cast<std::size_t>(throttles), rate, deviation,
                    static_cast<std::uint64_t>(peak)}};
            }
        }
        catch (const nlohmann::json::exception &)
        {
        }
    }
    return records;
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
                if (comparable(payload, workload))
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

std::optional<CudaCropPerformance> CudaCropCache::trusted(const CudaCropWorkload &workload, int limit) const noexcept
{
    try
    {
        auto db = open(m_path, SQLITE_OPEN_READONLY);
        if (db)
        {
            const auto records = readPerformance(db.get(), m_key, workload);
            double highest = 0;
            for (int sessions = 1; sessions <= std::min(limit, kCudaCropMaxSessions); ++sessions)
            {
                if (const auto &perf = records[sessions].performance; perf.trusted())
                {
                    highest = std::max(highest, perf.throughput);
                }
            }
            for (int sessions = 1; sessions <= std::min(limit, kCudaCropMaxSessions); ++sessions)
            {
                if (const auto &perf = records[sessions].performance; perf.trusted() && perf.throughput >= 0.97 * highest)
                {
                    return perf;
                }
            }
        }
    }
    catch (...)
    {
    }
    return std::nullopt;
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
        const auto payload = workloadJson(result.workload);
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

void CudaCropCache::save(const CudaCropWorkload &workload,
                        const std::array<CudaCropPerformance, kCudaCropMaxSessions + 1> &performance,
                        bool healthy, bool separateMemoryLimits) const noexcept
{
    if (std::none_of(performance.begin(), performance.end(), [healthy](const auto &sample)
    {
        return (healthy && sample.windows != 0) || sample.memoryLimits != 0;
    }))
    {
        return;
    }
    try
    {
        std::filesystem::create_directories(m_path.parent_path());
        auto db = open(m_path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        if (!db || sqlite3_exec(db.get(), "CREATE TABLE IF NOT EXISTS cuda_crop_v2 (key TEXT, workload TEXT,"
            " sessions INTEGER, runs INTEGER, windows INTEGER, rate REAL, deviation REAL, peak INTEGER, throttles INTEGER);"
            "CREATE INDEX IF NOT EXISTS cuda_crop_v2_key ON cuda_crop_v2(key); BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK)
        {
            return;
        }
        auto records = readPerformance(db.get(), m_key, workload);
        const auto shape = workloadJson(workload);
        auto erase = prepare(db.get(), "DELETE FROM cuda_crop_v2 WHERE rowid=?1");
        auto insert = prepare(db.get(), "INSERT INTO cuda_crop_v2 VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)");
        if (!erase || !insert)
        {
            return;
        }
        for (const auto &sample : performance)
        {
            if ((!healthy || !sample.windows) && !sample.memoryLimits)
            {
                continue;
            }
            auto &[row, combined] = records[sample.sessions];
            if (separateMemoryLimits && (!healthy || !sample.windows) && combined.windows)
            {
                // A resource-limited run says nothing about the tier's measured speed.
                combined.memoryLimits += sample.memoryLimits;
                combined.peakDeviceBytes = std::max(combined.peakDeviceBytes, sample.peakDeviceBytes);
            }
            else
            {
                combined.merge(healthy ? sample : CudaCropPerformance{sample.sessions, 0, 0, sample.memoryLimits,
                                                                      0, 0, sample.peakDeviceBytes});
            }
            if (row)
            {
                sqlite3_bind_int64(erase.get(), 1, row);
                if (sqlite3_step(erase.get()) != SQLITE_DONE)
                {
                    return;
                }
                sqlite3_reset(erase.get());
            }
            sqlite3_bind_text(insert.get(), 1, m_key.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(insert.get(), 2, shape.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(insert.get(), 3, sample.sessions);
            sqlite3_bind_int64(insert.get(), 4, combined.runs);
            sqlite3_bind_int64(insert.get(), 5, combined.windows);
            sqlite3_bind_double(insert.get(), 6, combined.throughput);
            sqlite3_bind_double(insert.get(), 7, combined.squaredDeviation);
            sqlite3_bind_int64(insert.get(), 8, combined.peakDeviceBytes);
            sqlite3_bind_int64(insert.get(), 9, combined.memoryLimits);
            if (sqlite3_step(insert.get()) != SQLITE_DONE)
            {
                return; // 关闭连接时回滚整轮档案，避免留下部分档位。
            }
            sqlite3_reset(insert.get());
        }
        sqlite3_exec(db.get(), "DELETE FROM cuda_crop_v2 WHERE rowid IN (SELECT rowid FROM cuda_crop_v2"
                     " ORDER BY rowid DESC LIMIT -1 OFFSET 256); COMMIT", nullptr, nullptr, nullptr);
    }
    catch (...)
    {
    }
}
}
