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
// ============================================================
// 插入
// ============================================================

bool Database::insertImage(const ImageRecord &rec, const TextureFeatures &texture)
{
    const auto finite = [](double value)
    {
        return std::isfinite(value);
    };
    const std::array scalars{rec.avgL, rec.avgA, rec.avgB, rec.edgeDensity, rec.meanBrightness,
                             rec.stdBrightness, rec.contrast, rec.saturation, rec.colorVariance, rec.aspectRatio};
    if (!inTransaction() || rec.featureVersion != kFeatureVersion || rec.gridLab.size() != 192 ||
        !std::all_of(rec.gridLab.begin(), rec.gridLab.end(), finite) ||
        !std::all_of(texture.lbp.begin(), texture.lbp.end(), finite) ||
        !std::all_of(scalars.begin(), scalars.end(), finite))
    {
        m_error = "invalid feature record or missing write transaction";
        return false;
    }
    std::string file;
    try
    {
        file = m_paths->store(rec.filePath);
    }
    catch (const std::exception &error)
    {
        m_error = error.what();
        return false;
    }
    const char *sql = R"SQL(
        INSERT INTO images(file_path,file_hash,format,src_width,src_height,aspect_ratio,file_size,
             avg_l,avg_a,avg_b,mean_brightness,std_brightness,contrast,saturation,color_variance,
             edge_density,feature_version)
        VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)
    )SQL";
    auto *stmt = prepareCached(m_insertStatement, sql);
    auto *features = prepareCached(m_featureStatement,
        "INSERT INTO image_features(image_id,grid_lab,tiny,lbp) VALUES(?,?,?,?)");
    if (!stmt || !features)
    {
        return false;
    }
    const bool bound = sqlite3_bind_text(stmt, 1, file.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 2, rec.fileHash.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_text(stmt, 3, rec.format.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_int(stmt, 4, rec.srcWidth) == SQLITE_OK && sqlite3_bind_int(stmt, 5, rec.srcHeight) == SQLITE_OK &&
        sqlite3_bind_double(stmt, 6, rec.aspectRatio) == SQLITE_OK && sqlite3_bind_int64(stmt, 7, rec.fileSize) == SQLITE_OK &&
        sqlite3_bind_double(stmt, 8, rec.avgL) == SQLITE_OK && sqlite3_bind_double(stmt, 9, rec.avgA) == SQLITE_OK &&
        sqlite3_bind_double(stmt, 10, rec.avgB) == SQLITE_OK &&
        sqlite3_bind_double(stmt, 11, rec.meanBrightness) == SQLITE_OK &&
        sqlite3_bind_double(stmt, 12, rec.stdBrightness) == SQLITE_OK &&
        sqlite3_bind_double(stmt, 13, rec.contrast) == SQLITE_OK && sqlite3_bind_double(stmt, 14, rec.saturation) == SQLITE_OK &&
        sqlite3_bind_double(stmt, 15, rec.colorVariance) == SQLITE_OK && sqlite3_bind_double(stmt, 16, rec.edgeDensity) == SQLITE_OK &&
        sqlite3_bind_int(stmt, 17, rec.featureVersion) == SQLITE_OK;
    const bool inserted = bound && sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_reset(stmt);
    if (!inserted)
    {
        m_error = sqlite3_errmsg(m_db);
        return false;
    }
    std::array<uint8_t, 768> grid{};
    std::array<uint8_t, 1024> lbp{};
    encodeFloats(rec.gridLab.data(), rec.gridLab.size(), grid.data());
    encodeFloats(texture.lbp.data(), texture.lbp.size(), lbp.data());
    const bool ok = sqlite3_bind_int64(features, 1, sqlite3_last_insert_rowid(m_db)) == SQLITE_OK &&
        sqlite3_bind_blob(features, 2, grid.data(), static_cast<int>(grid.size()), SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_blob(features, 3, texture.tiny.data(), static_cast<int>(texture.tiny.size()), SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_bind_blob(features, 4, lbp.data(), static_cast<int>(lbp.size()), SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_step(features) == SQLITE_DONE;
    if (!ok)
    {
        m_error = sqlite3_errmsg(m_db);
    }
    sqlite3_reset(features);
    return ok;
}

std::unordered_map<int, ImageColorOrder> Database::imageColorOrders()
{
    std::unordered_map<int, ImageColorOrder> colors;
    sqlite3_stmt* statement = nullptr;
    if (!m_db || sqlite3_prepare_v2(m_db,
        "SELECT image_id,file_hash,version,sort_key,source_l,source_a,source_b FROM image_color_order",
        -1, &statement, nullptr) != SQLITE_OK)
    {
        return colors;
    }
    while (sqlite3_step(statement) == SQLITE_ROW)
    {
        ImageColorOrder color
        {
            reinterpret_cast<const char*>(sqlite3_column_text(statement, 1)),
            sqlite3_column_int(statement, 2), sqlite3_column_int64(statement, 3)
        };
        auto sourceMean = [&](int column)
        {
            return sqlite3_column_type(statement, column) == SQLITE_NULL
                ? std::numeric_limits<double>::quiet_NaN() : sqlite3_column_double(statement, column);
        };
        color.sourceL = sourceMean(4);
        color.sourceA = sourceMean(5);
        color.sourceB = sourceMean(6);
        colors.emplace(sqlite3_column_int(statement, 0), std::move(color));
    }
    sqlite3_finalize(statement);
    return colors;
}

bool Database::saveImageColorOrder(int id, const ImageColorOrder& color)
{
    auto *statement =
        prepareCached(m_colorStatement,
                      "INSERT INTO image_color_order(image_id,file_hash,version,sort_key,source_l,source_a,source_b) "
                      "VALUES(?,?,?,?,?,?,?) "
                      "ON CONFLICT(image_id) DO UPDATE SET file_hash=excluded.file_hash,"
                      "version=excluded.version,sort_key=excluded.sort_key,source_l=excluded.source_l,"
                      "source_a=excluded.source_a,source_b=excluded.source_b");
    if (!statement)
    {
        return false;
    }
    sqlite3_bind_int(statement, 1, id);
    sqlite3_bind_text(statement, 2, color.fileHash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(statement, 3, color.version);
    sqlite3_bind_int64(statement, 4, color.key);
    sqlite3_bind_double(statement, 5, color.sourceL);
    sqlite3_bind_double(statement, 6, color.sourceA);
    sqlite3_bind_double(statement, 7, color.sourceB);
    const bool ok = sqlite3_step(statement) == SQLITE_DONE;
    sqlite3_reset(statement);
    return ok;
}

bool Database::updateImagePath(int id, const std::string& oldPath, const std::string& newPath)
{
    std::string oldValue = oldPath, newValue = newPath;
    try
    {
        if (m_db)
        {
            // The connection already holds the canonical library root.
            oldValue = m_paths->store(oldPath);
            newValue = m_paths->store(newPath);
        }
    }
    catch (const std::exception &error)
    {
        m_error = error.what();
        return false;
    }
    auto *statement = prepareCached(m_pathStatement, "UPDATE images SET file_path=? WHERE id=? AND file_path=?");
    if (!statement)
    {
        return false;
    }
    sqlite3_bind_text(statement, 1, newValue.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(statement, 2, id);
    sqlite3_bind_text(statement, 3, oldValue.c_str(), -1, SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(statement) == SQLITE_DONE && sqlite3_changes(m_db) == 1;
    sqlite3_reset(statement);
    return ok;
}

bool Database::removeImage(int id)
{
    return removeImages({id});
}

bool Database::removeImages(const std::vector<int> &ids)
{
    if (!m_db || !beginImmediateTransaction())
    {
        return false;
    }
    sqlite3_stmt *statement = nullptr;
    bool ok = sqlite3_prepare_v2(m_db, "DELETE FROM images WHERE id=?", -1, &statement, nullptr) == SQLITE_OK;
    bool removed = false;
    for (int id : ids)
    {
        if (!ok || sqlite3_bind_int(statement, 1, id) != SQLITE_OK || sqlite3_step(statement) != SQLITE_DONE)
        {
            ok = false;
            break;
        }
        removed = removed || sqlite3_changes(m_db) != 0;
        ok = sqlite3_reset(statement) == SQLITE_OK;
    }
    sqlite3_finalize(statement);
    if (ok && (!removed || advanceRevisions(true)) && exec("COMMIT"))
    {
        return true;
    }
    exec("ROLLBACK");
    return false;
}
} // namespace mosaicraft
