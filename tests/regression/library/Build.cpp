#include "doctest.h"
#include "core/library/DatabaseService.h"
#include "core/library/LibraryMaintenance.h"
#include "core/normalize/crop/SmartCrop.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <opencv2/core.hpp>
#include <sqlite3.h>
#include <string>
#include <utility>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("new libraries reject incompatible structures and remain portable")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    writeTargetImage(workspace.targetPath());
    auto build = makeBuildRequest(workspace);
    REQUIRE(BuildService().run(build).ok);
    bool incompatible = false;
    SUBCASE("a corrupt row excluded by the matching luminance range")
    {
        REQUIRE(fixtureSql(workspace.dbPath(), "UPDATE images SET avg_l=NULL WHERE id=(SELECT min(id) FROM images)") == SQLITE_OK);
        incompatible = true;
    }
    SUBCASE("unversioned old library")
    {
        REQUIRE(fixtureSql(workspace.dbPath(), "PRAGMA user_version=0") == SQLITE_OK);
        incompatible = true;
    }
    SUBCASE("future library")
    {
        REQUIRE(fixtureSql(workspace.dbPath(), "PRAGMA user_version=99") == SQLITE_OK);
        incompatible = true;
    }
    SUBCASE("missing required table")
    {
        REQUIRE(fixtureSql(workspace.dbPath(), "DROP TABLE target_runs") == SQLITE_OK);
        incompatible = true;
    }
    SUBCASE("desktop maintenance rejects a version-1 library without image_features")
    {
        REQUIRE(fixtureSql(workspace.dbPath(), "DROP TABLE image_features") == SQLITE_OK);
        RuntimeContext runtime(false);
        BuildRequest request;
        request.outputDir = utf8(workspace.libraryDir());
        const auto result = runDesktopLibrary({DesktopLibraryOperation::Maintain, std::move(request)}, runtime);
        REQUIRE_FALSE(result.status.ok);
        CHECK(result.status.runtime.diagnostic.code == "library_incompatible");
        incompatible = true;
    }
    SUBCASE("missing required column")
    {
        REQUIRE(fixtureSql(workspace.dbPath(), "ALTER TABLE images DROP COLUMN contrast") == SQLITE_OK);
        incompatible = true;
    }
    SUBCASE("metadata without a primary key")
    {
        REQUIRE(fixtureSql(workspace.dbPath(), "ALTER TABLE meta RENAME TO prior_meta;"
            "CREATE TABLE meta(key TEXT,value TEXT NOT NULL);"
            "INSERT INTO meta SELECT * FROM prior_meta;DROP TABLE prior_meta;") == SQLITE_OK);
        incompatible = true;
    }
    if (incompatible)
    {
        for (auto mode : {Database::OpenMode::Existing, Database::OpenMode::Build})
        {
            Database blocked(build.dbPath, mode);
            const bool damagedRow = blocked.isOpen() && !blocked.invalidFeatureIds().empty();
            CHECK((!blocked.isOpen() || damagedRow));
            if (!blocked.isOpen())
            {
                CHECK(std::string(blocked.errorCode()) == "library_incompatible");
            }
        }
        std::vector<ImageRecord> rows;
        Database matching(build.dbPath, Database::OpenMode::ReadOnly, &rows);
        CHECK_FALSE(matching.isOpen());
        CHECK(std::string(matching.errorCode()) == "library_incompatible");
        build.forceMode = true;
        CHECK_FALSE(BuildService().run(build).ok);
        CHECK_FALSE(fs::exists(workspace.libraryDir() / ".mosaicraft-backups"));
        return;
    }
    const auto moved = workspace.root / fs::u8path("移动 后图库");
    fs::rename(workspace.libraryDir(), moved);
    const auto previous = fs::current_path();
    struct RestoreCwd
    {
        fs::path path;
        ~RestoreCwd()
        {
            fs::current_path(path);
        }
    } restore{previous};
    fs::current_path(workspace.outputDir());
    const auto database = utf8(moved / "mosaicraft.db");
    REQUIRE(DatabaseService().health({database}).status.ok);
    auto mosaic = makeMosaicRequest(workspace);
    mosaic.dbPath = database;
    mosaic.config.lRange = 255;
    REQUIRE(MosaicService().run(mosaic).ok);
    DatabaseUsageExportRequest exportRequest;
    exportRequest.dbPath = database;
    exportRequest.outputDir = utf8(workspace.root / "export");
    REQUIRE(DatabaseService().exportUsage(exportRequest).status.ok);
    build.dbPath = database;
    build.outputDir = utf8(moved);
    build.appendMode = true;
    REQUIRE(BuildService().run(build).ok);
}

TEST_CASE("empty managed source cannot create or replace a library")
{
    using Op = DesktopLibraryOperation;
    TempWorkspace workspace;
    auto request = makeBuildRequest(workspace);
    request.backend = BackendPolicy::Cpu;
    const auto run = [&](Op operation)
    {
        RuntimeContext runtime(false);
        return runDesktopLibrary({operation, request}, runtime);
    };

    const auto empty = run(Op::CreateManaged);
    CHECK_FALSE(empty.status.ok);
    CHECK(empty.status.runtime.diagnostic.code == "input_unreadable");
    REQUIRE_FALSE(fs::exists(workspace.libraryDir()));

    const auto image = workspace.inputDir() / "tile.png";
    requireWriteImage(image, cv::Mat(64, 36, CV_8UC3, cv::Scalar(12, 34, 56)));
    const auto built = run(Op::CreateManaged);
    REQUIRE(built.status.ok);
    fs::rename(image, workspace.emptyInputDir() / image.filename());
    const auto sync = run(Op::Maintain);
    CHECK_FALSE(sync.status.ok);
    CHECK(sync.status.runtime.diagnostic.path == request.inputDir);

    request.inputDir.clear();
    const auto active = run(Op::Maintain);
    REQUIRE(active.status.ok);
    CHECK_FALSE(active.empty);
    CHECK(fs::equivalent(u8path(active.database), u8path(built.database)));
}

TEST_CASE("desktop smart crop build reports missing models without publishing a library")
{
    std::string expectedCode;
    try
    {
        (void)loadSmartCropModelPair(CropMode::SmartReal);
        return;
    }
    catch (const SmartCropError &error)
    {
        expectedCode = error.code();
    }
    using Op = DesktopLibraryOperation;
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    auto request = makeBuildRequest(workspace);
    const auto run = [&](Op operation)
    {
        RuntimeContext runtime(false);
        return runDesktopLibrary({operation, request}, runtime);
    };

    request.cropMode = CropMode::SmartReal;
    request.cropDevice = CropDevice::Cpu;
    const auto independent = run(Op::Build);
    REQUIRE_FALSE(independent.status.ok);
    const auto &diagnostic = independent.status.runtime.diagnostic;
    CHECK(diagnostic.code == expectedCode);
    CHECK(diagnostic.field == "cropMode");
    const auto managed = run(Op::CreateManaged);
    CHECK_FALSE(managed.status.ok);
    CHECK(managed.status.runtime.diagnostic.code == diagnostic.code);
    CHECK_FALSE(fs::exists(workspace.libraryDir()));

    request.cropMode = CropMode::Center;
    request.cropDevice.reset();
    const auto existing = run(Op::CreateManaged);
    REQUIRE(existing.status.ok);
    request.cropMode = CropMode::SmartReal;
    request.cropDevice = CropDevice::Cpu;
    const auto sync = run(Op::Maintain);
    CHECK_FALSE(sync.status.ok);
    CHECK(sync.status.runtime.diagnostic.code == diagnostic.code);
    request.inputDir.clear();
    const auto verified = run(Op::Maintain);
    CHECK(verified.status.ok);
    CHECK(fs::weakly_canonical(verified.database) == fs::weakly_canonical(existing.database));
}
