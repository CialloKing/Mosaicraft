#include "doctest.h"
#include "core/library/storage/FeatureIO.h"
#include "core/library/storage/LibraryFeatureStore.h"
#include "tests/support/RegressionFixtures.h"

#include <cstddef>
#include <sqlite3.h>
#include <string>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("SQLite features reject malformed or absent payloads without failing metadata reads")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    auto build = makeBuildRequest(workspace);
    build.backend = BackendPolicy::Cpu;
    REQUIRE(BuildService().run(build).ok);
    const auto path = workspace.dbPath();
    SUBCASE("length constraint")
    {
        CHECK(fixtureSql(path, "UPDATE image_features SET tiny=zeroblob(255) WHERE image_id=1") == SQLITE_CONSTRAINT);
    }
    SUBCASE("non-finite float")
    {
        REQUIRE(fixtureSql(path, "UPDATE image_features SET lbp=CAST(x'0000807f'||zeroblob(1020) AS BLOB) WHERE image_id=1") == SQLITE_OK);
    }
    SUBCASE("missing row")
    {
        REQUIRE(fixtureSql(path, "DELETE FROM image_features WHERE image_id=1") == SQLITE_OK);
    }
    Database db(build.dbPath, Database::OpenMode::ReadOnly);
    REQUIRE(db.isOpen());
    const auto rows = db.metadataRecords();
    REQUIRE(rows.size() == 10);
    LibraryFeatureStore::Reader reader(db, rows, LibraryFeatureStore::Reader::rowBytes);
    if (db.invalidFeatureIds().empty())
    {
        reader.prepare({0});
        CHECK(reader.preparedRow(0));
        reader.prepare({1});
        CHECK_FALSE(reader.preparedRow(0));
        const std::vector<int> candidates{2, -1, 0, 3, 2};
        std::vector<int> scored;
        reader.scoreBatches(candidates.data(), candidates.size(), false,
            [&](size_t, int index, const TextureFeatures &) { scored.push_back(index); });
        CHECK(scored == std::vector<int>{2, 0, 3, 2});
        CHECK(reader.stats().peakBytes == LibraryFeatureStore::Reader::rowBytes);
    }
    else
    {
        CHECK(db.invalidFeatureIds() == std::vector<int>{1});
        CHECK_THROWS_AS(reader.prepare({0}), InvalidLibraryFeatures);
    }
}

TEST_CASE("library ingest recovery preserves only the committed batch")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    const auto build = makeBuildRequest(workspace);
    REQUIRE(BuildService().run(build).ok);
    bool commit = false;
    SUBCASE("before SQLite commit")
    {
        commit = false;
    }
    SUBCASE("after SQLite commit")
    {
        commit = true;
    }
    const auto published = workspace.libraryDir() / ingestFixtureName;
    {
        Database db(build.dbPath, Database::OpenMode::Recover);
        REQUIRE(db.isOpen());
        LibraryIngest ingest(db, workspace.libraryDir());
        REQUIRE(publishIngestFixture(db, ingest));
        if (commit)
        {
            REQUIRE(db.commitTransaction());
            REQUIRE(db.beginTransaction()); // 模拟提交完成但恢复对象尚未清理的进程退出。
        }
    }
    REQUIRE(fs::exists(published));
    {
        Database blocked(build.dbPath, Database::OpenMode::ReadOnly);
        CHECK_FALSE(blocked.isOpen());
    }
    Database restored(build.dbPath, Database::OpenMode::Recover);
    REQUIRE(restored.isOpen());
    std::string error;
    REQUIRE_MESSAGE(recoverLibraryIngest(restored, error), error);
    CHECK(fs::exists(published) == commit);
    CHECK(restored.totalCount() == (commit ? 11 : 10));
    CHECK(recoverLibraryIngest(restored, error));
}

TEST_CASE("CPU build rolls back a failing ordered batch")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    fs::create_directories(workspace.libraryDir());
    {
        Database database(utf8(workspace.dbPath()));
        REQUIRE(database.createTables());
    }
    sqlite3 *connection = nullptr;
    REQUIRE(sqlite3_open(utf8(workspace.dbPath()).c_str(), &connection) == SQLITE_OK);
    const int triggerResult =
        sqlite3_exec(connection,
                     "CREATE TRIGGER fail_second BEFORE INSERT ON images "
                     "WHEN NEW.file_path LIKE '%000001%' BEGIN SELECT RAISE(ABORT,'batch fault'); END;",
                     nullptr, nullptr, nullptr);
    sqlite3_close(connection);
    REQUIRE(triggerResult == SQLITE_OK);
    auto request = makeBuildRequest(workspace);
    request.normalizeWidth = 72;
    request.normalizeHeight = 128; // 自定义尺寸保留顺序事务，CUDA 提取也必须整批回滚。
    request.threads = 4;
    CHECK_FALSE(BuildService().run(request).ok);
    Database database(utf8(workspace.dbPath()), Database::OpenMode::Existing);
    REQUIRE(database.isOpen());
    CHECK(database.totalCount() == 0);
}
