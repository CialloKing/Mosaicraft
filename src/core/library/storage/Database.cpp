#include "Database.h"
#include "LibraryAccess.h"
#include "LibraryPaths.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/Version.h"
#include "FeatureSql.h"

#include <sqlite3.h>
#include <iostream>
#include <stdexcept>
#include <string>

namespace mosaicraft
{
// ============================================================
// 构造 / 析构
// ============================================================

Database::Database(const std::string &dbPath, OpenMode mode, std::vector<ImageRecord> *matchingRows,
                   double *readMs, bool includeUseCounts, const MatchingReadProgress &progress) : m_db(nullptr)
{
    std::error_code error;
    const auto databasePath = u8path(dbPath);
    const auto absolute = std::filesystem::absolute(databasePath, error);
    if (!error)
    {
        m_path = pathToUtf8(std::filesystem::weakly_canonical(absolute, error));
    }
    if (error)
    {
        m_errorCode = "library_path_resolve_failed";
        m_error = libraryFileError("cannot resolve the library database path", databasePath, error);
        return;
    }
    const bool allowCreate = mode == OpenMode::Create || mode == OpenMode::Build;
    m_new = !std::filesystem::exists(u8path(m_path), error);
    m_exclusive = mode == OpenMode::Build || mode == OpenMode::ExclusiveExisting || mode == OpenMode::Recover;
    if (error)
    {
        m_errorCode = "library_path_inspect_failed";
        m_error = libraryFileError("cannot inspect the library database path", u8path(m_path), error);
        return;
    }
    if (m_new && !allowCreate)
    {
        m_error = "database missing: " + dbPath;
        return;
    }
    m_paths = std::make_unique<LibraryPaths>(m_path);
    const bool exclusiveLock = m_exclusive || m_new;
    if (!acquireLibraryAccess(exclusiveLock))
    {
        return;
    }
    try
    {
        // 等锁期间另一个进程可能已经建库或开始重排，必须在锁内重新判断。
        m_new = !std::filesystem::exists(u8path(m_path));
        if (m_new && (!allowCreate || !exclusiveLock))
        {
            m_error = "database missing: " + dbPath;
        }
    }
    catch (const std::filesystem::filesystem_error &exception)
    {
        m_error = exception.what();
    }
    if (!m_error.empty())
    {
        m_access.reset();
        return;
    }
    // 先只读校验；旧库失败时不得执行 WAL 设置、DDL 或任何升级。
    if (!m_new && !preflightFeatureSchema())
    {
        m_access.reset();
        return;
    }
    bool valid = openConnection(m_new, !m_new);
    if (valid && !m_new)
    {
        // 在只读连接的同一快照内校验并取走匹配行；损坏库仍在打开可写连接前拒绝。
        valid = (!matchingRows || beginTransaction()) && validateSchema(matchingRows, readMs, includeUseCounts, progress) &&
                (!matchingRows || commitTransaction());
        if (valid && mode != OpenMode::Recover)
        {
            try
            {
                if (std::filesystem::exists(libraryJournalStatus(libraryIngestJournalPath(m_path))))
                {
                    m_error = "unfinished library ingestion; retain the journal and staging directory, then run "
                              "library add <input-directory> -l <library>: " + m_path;
                    valid = false;
                }
                else if (std::filesystem::exists(libraryJournalStatus(libraryJournalPath(m_path))))
                {
                    m_error = "unfinished color reorder; retain the journal and staging directory, then run "
                              "library add <input-directory> -l <library>: " + m_path;
                    valid = false;
                }
            }
            catch (const std::filesystem::filesystem_error &exception)
            {
                m_error = exception.what();
                valid = false;
            }
        }
        if (valid && mode != OpenMode::ReadOnly)
        {
            closeConnection();
            valid = openConnection(false);
        }
    }
    if (valid)
    {
        valid = exec("PRAGMA foreign_keys=ON");
        if (valid && !m_new && mode != OpenMode::ReadOnly)
        {
            // 只在新版结构校验通过后恢复正常 WAL 配置，拒绝旧库时不写入。
            valid = exec("PRAGMA journal_mode=WAL") && exec("PRAGMA synchronous=NORMAL");
        }
    }
    if (!valid)
    {
        closeConnection();
        m_access.reset();
    }
}

Database::~Database()
{
    closeConnection();
}

bool Database::isOpen() const
{
    return m_db != nullptr;
}

const char *Database::errorCode() const
{
    if (m_errorCode)
    {
        return m_errorCode;
    }
    return m_error.rfind("library_incompatible:", 0) == 0 ? "library_incompatible" : "library_unavailable";
}

bool Database::acquireLibraryAccess(bool exclusive)
{
    m_access = std::make_unique<LibraryAccess>(m_path, exclusive, 5000);
    m_errorCode = m_access->errorCode();
    if (m_access->acquired())
    {
        return true;
    }
    m_error = m_access->error();
    m_access.reset();
    return false;
}

// ============================================================
// 建表
// ============================================================

bool Database::createTables(int featureWidth, int featureHeight)
{
    if (!m_db)
    {
        return false;
    }

    if (!m_new)
    {
        return true;
    }
    // 完整结构与标记一次提交；已有库永远不补表或补列。
    if (!exec("PRAGMA page_size=8192") || !exec("BEGIN IMMEDIATE"))
    {
        return false;
    }
    const char* sql = R"SQL(
        CREATE TABLE images (
            -- 主键
            id              INTEGER PRIMARY KEY AUTOINCREMENT,

            -- 元数据
            file_path       TEXT NOT NULL UNIQUE,
            file_hash       TEXT NOT NULL,
            format          TEXT DEFAULT '',
            src_width       INTEGER DEFAULT 0,
            src_height      INTEGER DEFAULT 0,
            aspect_ratio    REAL DEFAULT 0.0,
            file_size       INTEGER DEFAULT 0,

            -- 全局颜色特征
            avg_l           REAL DEFAULT 0.0,
            avg_a           REAL DEFAULT 0.0,
            avg_b           REAL DEFAULT 0.0,

            -- 亮度统计
            mean_brightness REAL DEFAULT 0.0,
            std_brightness  REAL DEFAULT 0.0,
            contrast        REAL DEFAULT 0.0,

            -- 颜色统计
            saturation      REAL DEFAULT 0.0,
            color_variance  REAL DEFAULT 0.0,

            edge_density    REAL DEFAULT 0.0,

            -- 使用统计
            use_count       INTEGER DEFAULT 0,

            -- 版本标记
            feature_version INTEGER NOT NULL,

            -- 时间戳
            created_at      TEXT DEFAULT (datetime('now'))
        );

        CREATE INDEX idx_hash    ON images(file_hash);
        CREATE INDEX idx_avg_l   ON images(avg_l);
        CREATE INDEX idx_use     ON images(use_count);

        CREATE TABLE image_features (
            image_id INTEGER PRIMARY KEY REFERENCES images(id) ON DELETE CASCADE,
            grid_lab BLOB NOT NULL CHECK(typeof(grid_lab)='blob' AND length(grid_lab)=768),
            tiny BLOB NOT NULL CHECK(typeof(tiny)='blob' AND length(tiny)=256),
            lbp BLOB NOT NULL CHECK(typeof(lbp)='blob' AND length(lbp)=1024)
        );

        CREATE TABLE meta (
            key   TEXT PRIMARY KEY,
            value TEXT NOT NULL
        );

        CREATE TABLE image_color_order (
            image_id INTEGER PRIMARY KEY REFERENCES images(id) ON DELETE CASCADE,
            file_hash TEXT NOT NULL,
            version INTEGER NOT NULL,
            sort_key INTEGER NOT NULL,
            source_l REAL,
            source_a REAL,
            source_b REAL
        );
    )SQL";

    char* errMsg = nullptr;
    int rc = sqlite3_exec(m_db, sql, nullptr, nullptr, &errMsg);
    if (rc != SQLITE_OK)
    {
        std::cerr << "Create tables error: " << errMsg << std::endl;
        sqlite3_free(errMsg);
        exec("ROLLBACK");
        return false;
    }

    if (!exec("CREATE TABLE usage_stats(image_id INTEGER PRIMARY KEY REFERENCES images(id) ON DELETE CASCADE,"
              "total_runs INTEGER DEFAULT 0,total_tiles INTEGER DEFAULT 0,last_used TEXT);") ||
        !exec("CREATE TABLE target_runs(target_hash TEXT PRIMARY KEY,first_path TEXT,"
              "run_count INTEGER DEFAULT 0,last_used TEXT);") ||
        !exec("CREATE TABLE image_target_runs (image_id INTEGER NOT NULL REFERENCES images(id) ON DELETE CASCADE, "
              "target_hash TEXT NOT NULL REFERENCES target_runs(target_hash), "
              "PRIMARY KEY(image_id, target_hash)) WITHOUT ROWID") ||
        !exec("INSERT INTO meta VALUES('library_uuid', lower(hex(randomblob(16))))") ||
        !setMeta("feature_revision", "0") || !setMeta("asset_revision", "0") ||
        !setMeta("path_format", portablePathFormat) ||
        !setMeta("feature_version", std::to_string(kFeatureVersion)) ||
        !setMeta("feature_w", std::to_string(featureWidth)) ||
        !setMeta("feature_h", std::to_string(featureHeight)) ||
        !exec("PRAGMA user_version=" + std::to_string(kLibraryVersion)) || !exec("COMMIT"))
    {
        exec("ROLLBACK");
        return false;
    }
    m_new = false;
    if (!exec("PRAGMA journal_mode=WAL") || !exec("PRAGMA synchronous=NORMAL"))
    {
        return false;
    }
    if (!m_exclusive)
    {
        m_access.reset();
        if (!acquireLibraryAccess(false))
        {
            return false;
        }
    }
    return true;
}

// ============================================================
// Meta
// ============================================================

bool Database::setMeta(const std::string& key, const std::string& value)
{
    if (!m_db) return false;
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(m_db,
        "INSERT OR REPLACE INTO meta(key, value) VALUES(?, ?)",
        -1, &stmt, nullptr);
    if (!stmt) return false;
    sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, value.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

std::string Database::getMeta(const std::string& key, const std::string& defaultVal)
{
    if (!m_db) return defaultVal;
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(m_db,
        "SELECT value FROM meta WHERE key = ?",
        -1, &stmt, nullptr);
    if (!stmt) return defaultVal;
    sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_STATIC);
    std::string result = defaultVal;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const char* val = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        if (val) result = val;
    }
    sqlite3_finalize(stmt);
    return result;
}

bool Database::inTransaction() const
{
    return m_db && !sqlite3_get_autocommit(m_db);
}

bool Database::advanceRevisions(bool features)
{
    return exec(features
        ? "UPDATE meta SET value=CAST(value AS INTEGER)+1 WHERE key IN ('feature_revision','asset_revision')"
        : "UPDATE meta SET value=CAST(value AS INTEGER)+1 WHERE key='asset_revision'");
}

std::string Database::featureKey()
{
    return m_path + ':' + getMeta("library_uuid") + ':' + getMeta("feature_revision");
}

std::string Database::assetKey()
{
    return featureKey() + ':' + getMeta("asset_revision");
}

bool Database::checkIntegrity()
{
    sqlite3_stmt *statement = nullptr;
    const bool quick = sqlite3_prepare_v2(m_db, "PRAGMA quick_check(1)", -1, &statement, nullptr) == SQLITE_OK &&
        sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_text(statement, 0) &&
        std::string(reinterpret_cast<const char *>(sqlite3_column_text(statement, 0))) == "ok";
    sqlite3_finalize(statement);
    statement = nullptr;
    const bool references = sqlite3_prepare_v2(m_db, "PRAGMA foreign_key_check", -1, &statement, nullptr) == SQLITE_OK &&
        sqlite3_step(statement) == SQLITE_DONE;
    sqlite3_finalize(statement);
    return quick && references;
}

sqlite3_stmt *Database::prepareCached(sqlite3_stmt *&statement, const char *sql)
{
    if (!m_db || (!statement && sqlite3_prepare_v2(m_db, sql, -1, &statement, nullptr) != SQLITE_OK))
    {
        return nullptr;
    }
    sqlite3_reset(statement);
    sqlite3_clear_bindings(statement);
    return statement;
}

int Database::totalCount()
{
    if (!m_db)
    {
        return 0;
    }

    const char* sql = "SELECT COUNT(*) FROM images";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) return 0;

    int count = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
    {
        count = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return count;
}

// ============================================================
// 工具
// ============================================================

bool Database::exec(const std::string& sql)
{
    if (!m_db) return false;
    char* errMsg = nullptr;
    int rc = sqlite3_exec(m_db, sql.c_str(), nullptr, nullptr, &errMsg);
    if (rc != SQLITE_OK)
    {
        std::cerr << "SQL error: " << errMsg << std::endl;
        sqlite3_free(errMsg);
        return false;
    }
    return true;
}
} // namespace mosaicraft
