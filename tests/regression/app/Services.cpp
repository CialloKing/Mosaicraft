#include "doctest.h"
#include "compute/ComputeBackend.h"
#include "core/library/DatabaseService.h"
#include "core/library/InspectService.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <fstream>
#include <limits>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <sqlite3.h>
#include <string>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("regression: build, inspect, and render a small mosaic")
{
    TempWorkspace workspace;
    REQUIRE_FALSE(workspace.root.empty());

    writeLibraryImages(workspace.inputDir());
    writeTargetImage(workspace.targetPath());

    const auto build = BuildService().run(makeBuildRequest(workspace));
    REQUIRE(build.ok);

    const auto stats = DatabaseService().stats({utf8(workspace.dbPath())});
    REQUIRE(stats.status.ok);
    CHECK(stats.stats.total == 10);
    CHECK_FALSE(stats.stats.empty);
    CHECK(stats.stats.featureWidth == "36");
    CHECK(stats.stats.featureHeight == "64");
    CHECK(stats.stats.gridDim == 192);

    const auto health = DatabaseService().health({utf8(workspace.dbPath())});
    REQUIRE(health.status.ok);
    CHECK(health.health.total == 10);
    CHECK_FALSE(health.health.empty);

    const auto inspect = InspectService().inspect({utf8(workspace.targetPath()), utf8(workspace.dbPath())});
    REQUIRE(inspect.status.ok);
    CHECK(inspect.width == 36);
    CHECK(inspect.height == 64);
    CHECK(inspect.databaseAvailable);
    CHECK(inspect.databaseTotal == 10);

    const auto mosaic = MosaicService().run(makeMosaicRequest(workspace));
    REQUIRE(mosaic.ok);
    CHECK(fs::exists(workspace.mosaicPath()));

    const cv::Mat output = imreadUnicode(utf8(workspace.mosaicPath()), cv::IMREAD_COLOR);
    REQUIRE_FALSE(output.empty());
    CHECK(output.cols == 36);
    CHECK(output.rows == 64);

    const auto usage = DatabaseService().usage({utf8(workspace.dbPath()), 10, true});
    REQUIRE(usage.status.ok);
    CHECK(usage.usage.total == 10);
}

TEST_CASE("successful output records usage independently of analysis")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    writeTargetImage(workspace.targetPath());
    REQUIRE(BuildService().run(makeBuildRequest(workspace)).ok);
    auto request = makeMosaicRequest(workspace);
    request.config.lRange = 255;
    request.config.analyze = true;
    const auto reportDir = workspace.outputDir() / "mosaic_analysis";
    bool commits = true;
    bool succeeds = true;
    std::string failureCode;

    SUBCASE("analysis disabled")
    {
        request.config.analyze = false;
    }
    SUBCASE("report directory blocked")
    {
        std::ofstream(reportDir).put('x');
    }
    SUBCASE("frequency directory blocked")
    {
        fs::create_directories(reportDir);
        std::ofstream(reportDir / "freq_rank").put('x');
    }
    SUBCASE("HTML cannot open but usage still commits")
    {
        fs::create_directories(reportDir / "report.html");
    }
    SUBCASE("preview fails after the main file closes")
    {
        request.config.generatePreview = true;
        fs::create_directory(workspace.outputDir() / "mosaic_preview.jpg");
        commits = succeeds = false;
        failureCode = "preview_write_failed";
    }
    SUBCASE("usage transaction fails after output is saved")
    {
        sqlite3 *connection = nullptr;
        REQUIRE(sqlite3_open(request.dbPath.c_str(), &connection) == SQLITE_OK);
        const auto result = sqlite3_exec(connection,
                                         "CREATE TRIGGER reject_usage BEFORE INSERT ON usage_stats "
                                         "BEGIN SELECT RAISE(ABORT, 'blocked usage'); END",
                                         nullptr, nullptr, nullptr);
        sqlite3_close(connection);
        REQUIRE(result == SQLITE_OK);
        commits = false;
        succeeds = false;
        failureCode = "usage_commit_failed";
    }

    const auto result = MosaicService().run(request);
    CHECK(result.ok == succeeds);
    CHECK(fs::exists(workspace.mosaicPath()));
    REQUIRE_FALSE(result.runtime.artifacts.empty());
    CHECK(result.runtime.artifacts.front().id == "main");
    if (fs::is_directory(reportDir / "report.html"))
    {
        CHECK(result.runtime.warnings.count("analysis_write_failed") == 1);
    }
    int used = 0;
    for (const auto &[id, runs, tiles] : Database(request.dbPath).topUsedImages(100))
    {
        used += tiles;
    }
    CHECK(used == (commits ? 4 : 0));
    if (!succeeds)
    {
        CHECK(result.runtime.diagnostic.code == failureCode);
    }
}

TEST_CASE("rebuilding preserves indexed files and source files")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    auto request = makeBuildRequest(workspace);
    REQUIRE(BuildService().run(request).ok);
    REQUIRE(BuildService().run(request).ok);
    Database database(request.dbPath);
    REQUIRE(database.totalCount() == 10);
    for (const auto& record : database.allRecords())
    {
        CHECK(fs::exists(u8path(record.filePath)));
    }
    request.outputDir = request.inputDir;
    request.dbPath = utf8(workspace.root / "same.db");
    request.normalizeWidth = 72;
    request.normalizeHeight = 128;
    const auto nested = workspace.inputDir() / u8path("递归子目录");
    fs::create_directory(nested);
    fs::rename(workspace.inputDir() / "tile_00.png", nested / "tile_00.png");
    request.recursive = true;
    REQUIRE(BuildService().run(request).ok);
    REQUIRE(BuildService().run(request).ok);
    CHECK_FALSE(fs::exists(workspace.inputDir() / "tile_00.png"));
    CHECK(fs::exists(workspace.inputDir() / "000000.png"));
    Database sourceDatabase(request.dbPath);
    CHECK(sourceDatabase.totalCount() == 10);
    for (const auto& record : sourceDatabase.allRecords())
    {
        // Windows 临时目录可能使用 8.3 短路径；验证目录身份而非路径拼写。
        CHECK(fs::equivalent(u8path(record.filePath).parent_path(), workspace.inputDir()));
    }
}

TEST_CASE("mosaic validates dimensions formats and legacy grids before processing")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    writeTargetImage(workspace.targetPath());
    REQUIRE(BuildService().run(makeBuildRequest(workspace)).ok);
    auto request = makeMosaicRequest(workspace);
    request.config.outW = 1000001;
    CHECK_FALSE(MosaicService().run(request).ok);
    request.config.outW = 18;
    request.config.outputFormat = "PNG";
    REQUIRE(MosaicService().run(request).ok);
    request.config.outW = 0;
    request.config.outH = 32;
    REQUIRE(MosaicService().run(request).ok);
    CHECK(imreadUnicode(request.outputPath).cols > 1);
    request.config.usePenalty = std::numeric_limits<double>::quiet_NaN();
    CHECK_FALSE(MosaicService().run(request).ok);
    request.config.usePenalty = 0.01;
    Database database(request.dbPath);
    database.setMeta("feature_w", "2147483647");
    CHECK_FALSE(MosaicService().run(request).ok);
    database.setMeta("feature_w", "180broken");
    CHECK_FALSE(MosaicService().run(request).ok);
}

TEST_CASE("regression: service errors stay stable for invalid paths")
{
    TempWorkspace workspace;

    BuildRequest emptyBuild;
    emptyBuild.inputDir = utf8(workspace.emptyInputDir());
    emptyBuild.outputDir = utf8(workspace.libraryDir());
    emptyBuild.dbPath = utf8(workspace.dbPath());
    emptyBuild.forceMode = true;
    emptyBuild.allowPrompt = false;

    const auto build = BuildService().run(emptyBuild);
    CHECK_FALSE(build.ok);
    CHECK(build.message.find("no supported images found") != std::string::npos);

    MosaicRequest badMosaic;
    badMosaic.inputPath = utf8(workspace.targetPath());
    badMosaic.dbPath = utf8(workspace.dbPath());
    badMosaic.outputPath = utf8(workspace.outputDir());

    const auto mosaic = MosaicService().run(badMosaic);
    CHECK_FALSE(mosaic.ok);
    CHECK(mosaic.message.find("outputPath is a directory") != std::string::npos);
}
