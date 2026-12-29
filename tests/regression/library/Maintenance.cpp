#include "doctest.h"
#include "core/library/ColorOrder.h"
#include "core/library/DatabaseService.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <atomic>
#include <functional>
#include <sqlite3.h>
#include <thread>
#include <tuple>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("color cache rejects old structures and retains fractional LAB sources")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    REQUIRE(BuildService().run(makeBuildRequest(workspace)).ok);
    SUBCASE("incomplete cache structure is not upgraded")
    {
        REQUIRE(fixtureSql(workspace.dbPath(), "ALTER TABLE image_color_order DROP COLUMN source_l") == SQLITE_OK);
        Database blocked(utf8(workspace.dbPath()));
        CHECK_FALSE(blocked.isOpen());
        return;
    }
    Database database(utf8(workspace.dbPath()));
    REQUIRE(database.isOpen());
    const auto record = database.allRecords().front();
    ImageColorOrder color{record.fileHash, kColorOrderVersion, meanLabColorOrderKey(100.25,128.6,128.2),100.25,128.6,128.2};
    REQUIRE(database.saveImageColorOrder(record.id,color));
    const auto cached=database.imageColorOrders().at(record.id);
    CHECK(cached.version == kColorOrderVersion);
    CHECK(cached.key == color.key);
    CHECK(cached.sourceL == color.sourceL);
    CHECK(cached.sourceA == color.sourceA);
    CHECK(cached.sourceB == color.sourceB);
}

TEST_CASE("database maintenance rejects missing files and preserves usage integrity")
{
    TempWorkspace workspace;
    auto missing = utf8(workspace.root / "missing.db");
    CHECK_FALSE(DatabaseService().stats({missing}).status.ok);
    CHECK_FALSE(fs::exists(u8path(missing)));
    writeLibraryImages(workspace.inputDir());
    REQUIRE(BuildService().run(makeBuildRequest(workspace)).ok);
    std::vector<ImageRecord> records;
    {
        Database database(utf8(workspace.dbPath()));
        records = database.allRecords();
        REQUIRE(database.recordRunUsage({{records[0].id, 1}}, "one", "target"));
    }
    fs::remove(u8path(records[0].filePath));
    auto health = DatabaseService().health({utf8(workspace.dbPath())});
    CHECK(health.health.missingFiles == 1);
    REQUIRE(DatabaseService().purge({utf8(workspace.dbPath()), false, true}).status.ok);
    Database database(utf8(workspace.dbPath()));
    CHECK(database.topUsedImages().empty());
    CHECK(DatabaseService().health({utf8(workspace.dbPath())}).health.usedPct == 0);

    // 同一个目标同时提交时，累计两轮 tile，但独立目标数只增加一次。
    Database other(utf8(workspace.dbPath()), Database::OpenMode::Existing);
    std::atomic<int> ready{0};
    bool firstOk = false, secondOk = false;
    auto record = [&](Database& connection, bool& ok)
    {
        ++ready;
        while (ready.load() < 2)
        {
            std::this_thread::yield();
        }
        ok = connection.recordRunUsage({{records[1].id, 2}}, "same", "concurrent-target");
    };
    std::thread first(record, std::ref(database), std::ref(firstOk));
    std::thread second(record, std::ref(other), std::ref(secondOk));
    first.join();
    second.join();
    REQUIRE(firstOk);
    REQUIRE(secondOk);
    const auto usage = database.topUsedImages();
    REQUIRE(usage.size() == 1);
    CHECK(std::get<1>(usage[0]) == 1);
    CHECK(std::get<2>(usage[0]) == 4);
}
