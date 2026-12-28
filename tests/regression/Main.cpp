#include "compute/ComputeBackend.h"
#include "compute/cuda/CudaBackend.h"
#include "compute/cuda/scoring/CompatibleScoring.h"
#include "core/MatchingScore.h"
#include "core/NeighborhoodState.h"
#include "core/AnalysisTiles.h"
#include "core/AvifContainer.h"
#include "core/FeatureExtractor.h"
#include "core/FeatureUtils.h"
#include "core/FeatureIO.h"
#include "core/LibraryPaths.h"
#include "core/LibraryStitch.h"
#include "core/GridDuplicateCache.h"
#include "core/ImageCache.h"
#include "core/DesktopPreviewMemory.h"
#include "core/ImageNormalizer.h"
#include "core/JxlWriter.h"
#include "core/MatchingAccess.h"
#include "core/MosaicOutput.h"
#include "core/OutputCachePressure.h"
#include "core/MosaicSelection.h"
#include "core/ParallelPngWriter.h"
#include "core/PngStreamWriter.h"
#include "core/PreviewAccumulator.h"
#include "core/PreviewCandidates.h"
#include "core/PreviewEvaluation.h"
#include "core/TileCompositor.h"
#include "core/WorkerPool.h"
#include "core/CudaCropCache.h"
#include "core/CudaCropPipeline.h"
#include <deque>
#include <condition_variable>
#include <future>
#include <jxl/decode.h>
#include "core/ImageSource.h"
#include <limits>
#include <mutex>
#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest.h"
#include "tests/support/RegressionFixtures.h"
#include "tests/support/TestMemory.h"

#include "core/BuildService.h"
#include "core/ApiHandlers.h"
#include "core/ApiJson.h"
#include "core/ApiRequestParser.h"
#include "core/MosaicPlanning.h"
#include "core/DatabaseService.h"
#include "core/InspectService.h"
#include "core/MosaicService.h"
#include "core/UnicodeIO.h"
#include "core/ColorOrder.h"
#include "core/LibraryColorOrder.h"
#include "core/LibraryAccess.h"
#include "core/LibraryMaintenance.h"
#include "core/OutputPublication.h"
#include "core/SmartCrop.h"
#include "core/SmartCropSession.h"
#include "core/DeepZoomWriter.h"
#include "json.hpp"
#include <sqlite3.h>
#include <cmath>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/imgcodecs.hpp>
#include <cstdlib>
#include <string_view>

#include <chrono>
#include <cctype>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>
#include <unordered_map>

using namespace mosaicraft;

using namespace mosaicraft::test;

int main(int argc, char **argv)
{
    if (argc == 2 && (std::string_view(argv[1]) == "--ingest-crash-before-commit" ||
                      std::string_view(argv[1]) == "--ingest-crash-after-commit"))
    {
        const auto root = fs::current_path();
        Database db(utf8(root / "mosaicraft.db"), Database::OpenMode::Recover);
        if (!db.isOpen())
        {
            return 1;
        }
        LibraryIngest ingest(db, root);
        if (!publishIngestFixture(db, ingest) ||
            (std::string_view(argv[1]) == "--ingest-crash-after-commit" && !db.commitTransaction()))
        {
            return 1;
        }
        // 仅测试目标：跳过析构和 SQLite close，保留进程崩溃时的磁盘状态。
        std::_Exit(86);
    }
    mosaicraft::test::useNormalMemory();
    return doctest::Context(argc, argv).run();
}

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

TEST_CASE("job artifacts preserve requested paths and reject changed files")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    writeTargetImage(workspace.targetPath());
    REQUIRE(BuildService().run(makeBuildRequest(workspace)).ok);
    auto request = makeMosaicRequest(workspace);
    request.outputPath = utf8(workspace.outputDir() / "changed-extension.jpg");
    request.config.generatePreview = true;
    JobManager jobs;
    const auto id = jobs.submitMosaic(request);
    JobSnapshot job;
    REQUIRE(jobs.waitJob(id, job));
    REQUIRE(job.state == JobState::Succeeded);
    CHECK(job.outputPath == request.outputPath);
    CHECK(job.result.runtime.progress.stage == "finalizing");
    REQUIRE(job.result.runtime.artifacts.size() == 2);
    auto artifactRequest = apiJobRequest(ApiOperation::GetJobArtifact, id);
    artifactRequest.artifactId = "main";
    const auto response = handleApiRequest(artifactRequest, jobs);
    REQUIRE(response.status == 200);
    REQUIRE(response.file.has_value());
    CHECK(u8path(response.file->path).extension() == ".png");
    EventPage events;
    REQUIRE(jobs.getEvents(id, 0, 100, events));
    CHECK_FALSE(events.events.empty());
    std::ofstream(u8path(response.file->path), std::ios::app).put('x');
    CHECK(handleApiRequest(artifactRequest, jobs).status == 409);
    fs::remove(u8path(response.file->path));
    CHECK(handleApiRequest(artifactRequest, jobs).status == 404);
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

TEST_CASE("a canceled publication preserves an existing export")
{
    TempWorkspace workspace;
    const auto destination = workspace.mosaicPath();
    std::ofstream(destination, std::ios::binary) << "existing";
    std::atomic_bool canceled{false};
    RuntimeContext runtime(false, {}, {}, &canceled);
    fs::path staging;
    {
        OutputPublication publication(utf8(destination), false, true);
        const auto unpublished = u8path(publication.workPath());
        staging = unpublished.parent_path();
        std::ofstream(unpublished, std::ios::binary) << "replacement";
        canceled.store(true);
        CHECK_THROWS_WITH(publication.commit(runtime), "task canceled");
        CHECK(runtime.snapshot().diagnostic.code == "task_canceled");
    }
    CHECK_FALSE(fs::exists(staging));
    const auto data = readBytesUnicode(utf8(destination));
    CHECK(std::string(data.begin(), data.end()) == "existing");
}

#ifndef _WIN32
TEST_CASE("published artifacts remain accessible through directory aliases")
{
    TempWorkspace workspace;
    const auto alias = workspace.root / "output-alias";
    fs::create_directory_symlink(workspace.outputDir(), alias);
    const auto destination = alias / "project.zip";
    RuntimeContext runtime;
    {
        OutputPublication publication(utf8(destination), false, false);
        std::ofstream(u8path(publication.workPath()), std::ios::binary) << "archive";
        runtime.artifact("archive", "project-archive", publication.workPath(), "application/zip");
        publication.commit(runtime);
    }
    const auto artifacts = runtime.snapshot().artifacts;
    REQUIRE(artifacts.size() == 1);
    CHECK(artifacts[0].path == utf8(fs::canonical(destination)));
    REQUIRE(fs::is_regular_file(u8path(artifacts[0].path)));
    CHECK(fs::file_size(u8path(artifacts[0].path)) == artifacts[0].bytes);
    CHECK(fs::last_write_time(u8path(artifacts[0].path)) == artifacts[0].modified);
}
#endif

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

TEST_CASE("output reports incomplete PNG and DeepZoom while empty tiles remain load failures")
{
    TempWorkspace workspace;
    std::ofstream empty(workspace.inputDir() / "empty.jpg");
    empty.close();
    CHECK(imreadUnicode(utf8(workspace.inputDir() / "empty.jpg")).empty());
    cv::Mat image(32, 18, CV_8UC3, cv::Scalar(30, 100, 180));
    requireWriteImage(workspace.inputDir() / "tile.png", image);
    ImageRecord record;
    record.id = 1;
    record.filePath = utf8(workspace.inputDir() / "tile.png");
    auto prefix = utf8(workspace.outputDir() / "pyramid");
    fs::create_directories(u8path(prefix + ".dzi"));
    MosaicEngine::Config config;
    config.outputMode = OutputMode::DeepZoom;
    OutputStats stats;
    CHECK_FALSE(writeMosaicOutput(config, prefix, 1, 1, 18, 32, {record}, {0}, stats));
    CHECK(fs::exists(u8path(prefix + "_files/_source_tiles/0_0.jpg")));
}
