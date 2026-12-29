#include "doctest.h"
#include "core/library/DatabaseService.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <future>
#include <memory>
#include <sqlite3.h>
#include <string>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("concurrent readers reject an old WAL library without changing it")
{
    TempWorkspace workspace;
    const auto db = utf8(workspace.root / "old.db");
    const auto wal = db + "-wal";
    sqlite3 *raw = nullptr;
    const int rc = sqlite3_open(db.c_str(), &raw);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> writer(raw, sqlite3_close);
    REQUIRE(rc == SQLITE_OK);
    REQUIRE(sqlite3_exec(writer.get(), "PRAGMA journal_mode=WAL; CREATE TABLE images(use_count);"
        "INSERT INTO images VALUES (9)", nullptr, nullptr, nullptr) == SQLITE_OK);
    const auto databaseBytes = readBytesUnicode(db);
    const auto walBytes = readBytesUnicode(wal);
    REQUIRE_FALSE(walBytes.empty());
    std::vector<std::future<std::string>> readers;
    for (int i = 0; i < 4; ++i)
    {
        readers.push_back(std::async(std::launch::async, [&db]
        {
            return DatabaseService().stats({db}).status.runtime.diagnostic.code;
        }));
    }
    for (auto &reader : readers)
    {
        CHECK(reader.get() == "library_incompatible");
    }
    CHECK(readBytesUnicode(db) == databaseBytes);
    CHECK(readBytesUnicode(wal) == walBytes);
    CHECK_FALSE(fs::exists(workspace.root / ".mosaicraft-backups"));
}
