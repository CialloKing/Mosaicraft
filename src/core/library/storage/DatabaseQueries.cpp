#include "Database.h"
#include "LibraryPaths.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/Version.h"
#include "FeatureIO.h"
#include "FeatureSql.h"

#include <sqlite3.h>
#include <iostream>
#include <stdexcept>
#include <string>
#include <algorithm>
#include <cstring>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace mosaicraft
{
bool Database::readTextures(const std::vector<int> &ids, std::unordered_map<int, TextureFeatures> &out)
{
    // 固定大小的 IN 批次复用同一语句；未使用的参数留为 NULL。
    constexpr size_t chunk = 128;
    if (!m_textureStatement)
    {
        std::string sql = "SELECT image_id,tiny,lbp FROM image_features WHERE image_id IN (?";
        for (size_t i = 1; i < chunk; ++i)
        {
            sql += ",?";
        }
        if (!prepareCached(m_textureStatement, (sql + ") ORDER BY image_id").c_str()))
        {
            m_error = sqlite3_errmsg(m_db);
            return false;
        }
    }
    auto *statement = m_textureStatement;
    for (size_t first = 0; first < ids.size(); first += chunk)
    {
        const auto count = std::min(chunk, ids.size() - first);
        sqlite3_clear_bindings(statement);
        for (size_t i = 0; i < count; ++i)
        {
            if (sqlite3_bind_int(statement, static_cast<int>(i + 1), ids[first + i]) != SQLITE_OK)
            {
                sqlite3_reset(statement);
                return false;
            }
        }
        int rc;
        while ((rc = sqlite3_step(statement)) == SQLITE_ROW)
        {
            const int id = sqlite3_column_int(statement, 0);
            if (!decodeTextures(statement, 1, out[id]))
            {
                out.erase(id);
                sqlite3_reset(statement);
                m_error = "invalid Tiny/LBP for image " + std::to_string(id);
                return false;
            }
        }
        sqlite3_reset(statement);
        if (rc != SQLITE_DONE)
        {
            m_error = sqlite3_errmsg(m_db);
            return false;
        }
        for (size_t i = 0; i < count; ++i)
        {
            if (!out.count(ids[first + i]))
            {
                m_error = "missing feature row for image " + std::to_string(ids[first + i]);
                return false;
            }
        }
    }
    return true;
}

std::vector<int> Database::invalidFeatureIds(const RecordReadProgress &progress)
{
    std::vector<int> invalid;
    sqlite3_stmt *statement = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT i.id,i.feature_version,i.avg_l,i.avg_a,i.avg_b,i.edge_density,"
        "f.grid_lab,f.tiny,f.lbp FROM images i LEFT JOIN image_features f ON f.image_id=i.id ORDER BY i.id",
        -1, &statement, nullptr) != SQLITE_OK)
    {
        throw std::runtime_error(sqlite3_errmsg(m_db));
    }
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> guard(statement, sqlite3_finalize);
    std::array<float, 192> grid{};
    TextureFeatures texture;
    size_t completed = 0;
    int rc;
    while ((rc = sqlite3_step(statement)) == SQLITE_ROW)
    {
        bool valid = sqlite3_column_int(statement, 1) == kFeatureVersion;
        for (int column = 2; column <= 5; ++column)
        {
            const int type = sqlite3_column_type(statement, column);
            valid = valid && (type == SQLITE_INTEGER || type == SQLITE_FLOAT) &&
                std::isfinite(sqlite3_column_double(statement, column));
        }
        if (!valid || !decodeFeatureBlob(statement, 6, grid.data(), grid.size()) || !decodeTextures(statement, 7, texture))
        {
            invalid.push_back(sqlite3_column_int(statement, 0));
        }
        if (progress && ++completed % 256 == 0)
        {
            progress(completed);
        }
    }
    if (rc != SQLITE_DONE)
    {
        throw std::runtime_error(sqlite3_errmsg(m_db));
    }
    if (progress && completed % 256 != 0)
    {
        progress(completed);
    }
    return invalid;
}

// ============================================================
// 查询
// ============================================================

bool Database::existsByHash(const std::string& hash)
{
    if (!m_db)
    {
        return false;
    }

    const char* sql = "SELECT COUNT(*) FROM images WHERE file_hash = ?";
    auto *stmt = prepareCached(m_hashStatement, sql);
    if (!stmt)
    {
        return false;
    }
    sqlite3_bind_text(stmt, 1, hash.c_str(), -1, SQLITE_TRANSIENT);

    bool exists = false;
    if (sqlite3_step(stmt) == SQLITE_ROW)
    {
        exists = sqlite3_column_int(stmt, 0) > 0;
    }
    sqlite3_reset(stmt);
    return exists;
}

bool Database::readMatchingRows(std::vector<ImageRecord> &out, bool includeUseCounts, const MatchingReadProgress &progress)
{
    sqlite3_stmt *count = nullptr;
    const bool counted = sqlite3_prepare_v2(m_db, "SELECT COUNT(*) FROM images", -1, &count, nullptr) == SQLITE_OK &&
                         sqlite3_step(count) == SQLITE_ROW;
    const auto size = counted ? sqlite3_column_int64(count, 0) : -1;
    sqlite3_finalize(count);
    if (size < 0 || size >= std::numeric_limits<int>::max())
    {
        m_error = "cannot count library image rows";
        return false;
    }
    bool valid = false;
    RecordReadProgress report;
    if (progress)
    {
        report = [&](size_t completed)
        {
            progress(completed, size);
        };
        report(0);
    }
    // 计数覆盖被 BETWEEN 排除的 NULL、无穷或非法亮度。
    auto rows = readRange(std::numeric_limits<double>::lowest(), std::numeric_limits<double>::max(),
                          static_cast<int>(size) + 1, &valid, includeUseCounts, report);
    if (!valid || rows.size() != static_cast<size_t>(size))
    {
        return false;
    }
    out = std::move(rows);
    return true;
}

std::vector<ImageRecord> Database::queryByLRange(double minL, double maxL, int limit)
{
    return readRange(minL, maxL, limit, nullptr, true);
}

std::vector<ImageRecord> Database::readRange(double minL, double maxL, int limit, bool *validated,
                                             bool includeUseCounts, const RecordReadProgress &progress, bool withGrid)
{
    std::vector<ImageRecord> results;
    if (!m_db)
    {
        return results;
    }
    std::string sql = "SELECT i.id,i.file_path,i.file_hash,i.avg_l,i.avg_a,i.avg_b,i.edge_density,i.feature_version";
    sql += includeUseCounts ? ",i.use_count" : ",0";
    sql += !validated ? ",i.format,i.src_width,i.src_height,i.aspect_ratio,i.file_size,i.mean_brightness,"
                        "i.std_brightness,i.contrast,i.saturation,i.color_variance" : "";
    sql += withGrid ? ",f.grid_lab FROM images i LEFT JOIN image_features f ON f.image_id=i.id" : " FROM images i";
    sql += withGrid ? " WHERE i.avg_l BETWEEN ? AND ?" : "";
    sql += includeUseCounts ? " ORDER BY i.use_count,i.id LIMIT ?" : " ORDER BY i.id LIMIT ?";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
    {
        return {};
    }
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> guard(stmt, sqlite3_finalize);
    if (withGrid)
    {
        sqlite3_bind_double(stmt, 1, minL);
        sqlite3_bind_double(stmt, 2, maxL);
    }
    sqlite3_bind_int(stmt, withGrid ? 3 : 1, limit);
    const LibraryPaths paths(m_path);
    if (validated)
    {
        results.reserve(static_cast<size_t>(limit - 1));
    }
    const auto progressBatch = static_cast<size_t>(std::max(1, limit / 100));
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        ImageRecord rec;
        const auto text = [&](int column)
        {
            const auto *value = reinterpret_cast<const char *>(sqlite3_column_text(stmt, column));
            return value ? value : "";
        };
        rec.id = sqlite3_column_int(stmt, 0);
        rec.filePath = text(1);
        if (rec.filePath.empty() || !LibraryPaths::relative(rec.filePath))
        {
            m_error = "library_incompatible: invalid stored path for image " + std::to_string(rec.id);
            return {};
        }
        rec.filePath = paths.resolve(rec.filePath);
        rec.fileHash = text(2);
        const auto number = [&](int column)
        {
            const auto type = sqlite3_column_type(stmt, column);
            return type == SQLITE_INTEGER || type == SQLITE_FLOAT ? sqlite3_column_double(stmt, column)
                : std::numeric_limits<double>::quiet_NaN();
        };
        rec.avgL = number(3);
        rec.avgA = number(4);
        rec.avgB = number(5);
        rec.edgeDensity = number(6);
        rec.featureVersion = sqlite3_column_int(stmt, 7);
        rec.useCount = sqlite3_column_int(stmt, 8);
        if (!validated)
        {
            rec.format = text(9);
            rec.srcWidth = sqlite3_column_int(stmt, 10);
            rec.srcHeight = sqlite3_column_int(stmt, 11);
            rec.aspectRatio = sqlite3_column_double(stmt, 12);
            rec.fileSize = sqlite3_column_int64(stmt, 13);
            rec.meanBrightness = sqlite3_column_double(stmt, 14);
            rec.stdBrightness = sqlite3_column_double(stmt, 15);
            rec.contrast = sqlite3_column_double(stmt, 16);
            rec.saturation = sqlite3_column_double(stmt, 17);
            rec.colorVariance = sqlite3_column_double(stmt, 18);
        }
        if (withGrid)
        {
            const int column = sqlite3_column_count(stmt) - 1;
            rec.gridLab.resize(192);
            bool scalars = rec.featureVersion == kFeatureVersion;
            for (int i = 3; i <= 6; ++i)
            {
                const int type = sqlite3_column_type(stmt, i);
                scalars = scalars && (type == SQLITE_FLOAT || type == SQLITE_INTEGER) && std::isfinite(sqlite3_column_double(stmt, i));
            }
            if (!scalars || !decodeFeatureBlob(stmt, column, rec.gridLab.data(), rec.gridLab.size()))
            {
                m_error = "library_incompatible: invalid Grid or scalar features for image " + std::to_string(rec.id);
                return {};
            }
        }
        results.emplace_back(std::move(rec));
        if (progress && results.size() % progressBatch == 0)
        {
            progress(results.size());
        }
    }
    if (progress && rc == SQLITE_DONE && results.size() % progressBatch != 0)
    {
        progress(results.size());
    }
    if (validated)
    {
        *validated = rc == SQLITE_DONE;
    }
    return rc == SQLITE_DONE ? std::move(results) : std::vector<ImageRecord>{};
}

std::vector<int> Database::queryIdsByLRange(double minL, double maxL, int limit,
                                              bool sortByUse)
{
    std::vector<int> results;
    if (!m_db)
    {
        return results;
    }

    // 只取 id 列，跳过 BLOB/长文本，避免不必要的数据传输
    // GPU 路径无需排序（GPU 端会重新评分），去掉 ORDER BY 可节省 ~40% 查询时间
    const char* sql = sortByUse
        ? R"SQL(
            SELECT id FROM images WHERE avg_l BETWEEN ? AND ?
            ORDER BY use_count ASC LIMIT ?
        )SQL"
        : R"SQL(
            SELECT id FROM images WHERE avg_l BETWEEN ? AND ? LIMIT ?
        )SQL";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) return results;
    sqlite3_bind_double(stmt, 1, minL);
    sqlite3_bind_double(stmt, 2, maxL);
    sqlite3_bind_int(stmt, 3, limit);

    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        results.push_back(sqlite3_column_int(stmt, 0));
    }
    sqlite3_finalize(stmt);
    return results;
}
} // namespace mosaicraft
