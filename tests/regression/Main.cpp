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

TEST_CASE("AVIF Grid selects field widths at the exact BMFF boundaries")
{
    using namespace avifContainer;
    constexpr uint64_t limit = UINT32_MAX;
    for (const uint64_t offset : {limit, limit + 1})
    {
        for (const uint64_t length : {limit, limit + 1})
        {
            bmff::Boxes b;
            writeLocations(b, {{offset, length}}, 0, offset + length);
            bmff::Reader r{bmff::findBox(b, "iloc")};
            CHECK(r.number(4) == 0);
            const auto widths = unsigned(r.number(1));
            CHECK(widths == ((offset == limit ? 0x40 : 0x80) | (length == limit ? 4 : 8)));
            r.take(9);
            CHECK(r.number(widths >> 4) == offset);
            CHECK(r.number(widths & 15) == length);
            CHECK(r.bytes.empty());
        }
    }
    bmff::Boxes b;
    CHECK_THROWS(writeLocations(b, {{UINT64_MAX, 1}}, 0, UINT64_MAX));
    CHECK_THROWS(b.number(limit + 1, 4));
    const auto shortHeader = mediaHeader(limit - 8), extendedHeader = mediaHeader(limit - 7);
    CHECK(shortHeader.size() == 8);
    CHECK(bmff::Reader{shortHeader}.number(4) == limit);
    CHECK(extendedHeader.size() == 16);
    CHECK(bmff::Reader{AvifBytes(extendedHeader).subspan(8)}.number(8) == limit + 9);
    AvifGridPlan plan;
    plan.size = {65535, 65535};
    CHECK(gridPayload(plan).size() == 8);
    plan.size.height++;
    CHECK(gridPayload(plan).size() == 12);
    plan.columns = plan.rows = 256;
    CHECK_THROWS(gridPayload(plan));
}

TEST_CASE("AVIF Grid expands property indices independently of item IDs")
{
    using namespace avifContainer;
    for (const unsigned index : {127u, 128u, maxPropertyIndex})
    {
        bmff::Boxes b;
        writeAssociations(b, {{}, {0, 0, index}}, index);
        bmff::Reader r{bmff::findBox(b, "ipma")};
        const unsigned width = index == 127 ? 1 : 2;
        CHECK(r.number(4) == width - 1);
        CHECK(r.number(4) == 2);
        r.take(3 + 3 * width);
        CHECK(r.number(2) == 2);
        CHECK(r.number(1) == 4);
        CHECK(r.number(width) == 2);
        CHECK(r.number(width) == 3);
        CHECK(r.number(width) == 4);
        CHECK(r.number(width) == (index | (width == 1 ? 0x80 : 0x8000)));
        CHECK(r.bytes.empty());
    }
    bmff::Boxes b;
    CHECK_THROWS(writeAssociations(b, {}, maxPropertyIndex + 1));
}

TEST_CASE("AVIF compatible brands follow the coded item's profile and level")
{
    using avifContainer::profileBrand;
    CHECK(profileBrand(0x0d4c, {4096, 2160}) == "MA1B");
    CHECK(profileBrand(0x0e0c, {4096, 2160}).empty());
    CHECK(profileBrand(0x100c, {4096, 4608}).empty());
    CHECK(profileBrand(0x3040, {8192, 4320}) == "MA1A");
    CHECK(profileBrand(0x3100, {8192, 4320}).empty());
    CHECK(profileBrand(0x406c, {64, 64}).empty());
    CHECK(profileBrand(0x020c, {64, 64}).empty());
}

TEST_CASE("AVIF Grid compares all nine av1C fields, not the entire record")
{
    const std::array<uint8_t, 4> record{0x81, 0x08, 0x0c, 0};
    const auto key = bmff::av1DecoderConfig(record);
    for (unsigned bit = 0; bit < 16; ++bit)
    {
        auto changed = record;
        changed[1 + bit / 8] ^= uint8_t(1u << (bit % 8));
        CHECK(bmff::av1DecoderConfig(changed) != key);
    }
    const std::array<uint8_t, 7> extra{0x81, 0x08, 0x0c, 0x10, 0x7a, 1, 0x80};
    CHECK(bmff::av1DecoderConfig(extra) == key);
    CHECK_THROWS(bmff::av1DecoderConfig(AvifBytes(record).first(3)));
    auto invalid = record;
    for (const auto header : {0x01, 0x82})
    {
        invalid[0] = uint8_t(header);
        CHECK_THROWS(bmff::av1DecoderConfig(invalid));
    }
    invalid = record;
    for (const auto reserved : {0x01, 0x30})
    {
        invalid[3] = uint8_t(reserved);
        CHECK_THROWS(bmff::av1DecoderConfig(invalid));
    }
}

TEST_CASE("AVIF material Grid respects geometry, position effects and memory")
{
    constexpr uint64_t budget = 512ULL * 1024 * 1024;
    AvifEncodingOptions options;
    options.gridPolicy = AvifGridPolicy::Material;
    const auto plan = [&](int columns, int rows, cv::Size tile, AvifMaterialLayout layout = {})
    {
        return planAvif({columns * tile.width, rows * tile.height}, tile, options, "stream", 8, budget, layout);
    };
    auto grid = plan(256, 255, {64, 64});
    CHECK(grid.singleMaterialGrid);
    CHECK(grid.count() == 65280);
    CHECK(grid.threads == 1);
    CHECK(grid.workers == 8);
    CHECK(grid.bytes <= budget);
    const auto single = planAvif({1536, 1536}, {}, {}, "batch", 8, budget);
    CHECK(single.threads == 8);
    CHECK(single.bytes <= budget);
    const auto limited = planAvif({1536, 1536}, {}, {}, "batch", 8, 164ULL * 1024 * 1024);
    CHECK(limited.threads == 3);
    const auto wide = planAvif({2048, 2048}, {}, {}, "batch", 32, budget);
    CHECK(wide.threads == 32);
    CHECK(wide.bytes <= budget);
    grid = plan(256, 256, {64, 64});
    CHECK(grid.materialAligned);
    CHECK(grid.materialsPerBlockX * grid.materialsPerBlockY == 2);
    CHECK(grid.count() == 32768);
    grid = plan(257, 513, {64, 64});
    CHECK(grid.materialsPerBlockX == 2);
    CHECK(grid.materialsPerBlockY == 3);
    CHECK(grid.region(grid.count() - 1).width == 64);
    grid = plan(6, 6, {65, 65});
    CHECK(grid.materialAligned);
    CHECK(grid.tile == cv::Size(130, 130));
    grid = plan(6, 6, {65, 65}, {false, true});
    CHECK_FALSE(grid.materialAligned);
    CHECK_FALSE(grid.materialReuseEnabled);
    CHECK(grid.payloadDedupEnabled);
    CHECK(std::string_view(grid.fallbackReason) == "position_dependent_pixels");
    const auto regular = planAvif({5760, 5120}, {180, 320}, {}, "stream", 16, budget, {true, false});
    CHECK(regular.threads == 2);
    CHECK(regular.workers == 8);
    options.workers = 3;
    options.threadsPerWorker = 2;
    grid = plan(8, 8, {64, 64});
    CHECK(grid.workers == 3);
    CHECK(grid.threads == 2);
    options.tileWidth = 64;
    options.tileHeight = 64;
    CHECK_THROWS(plan(4, 2, {64, 64}, {false, true}));
    CHECK_THROWS(planAvif({256, 256}, {64, 64}, options, "stream", 8, 32 * 1024 * 1024));
    options = {};
    CHECK_FALSE(planAvif({256, 256}, {64, 64}, options, "auto", 8, budget, {true, false}).grid);
    CHECK(planAvif({256, 256}, {64, 64}, options, "auto", 8, budget, {true, true}).singleMaterialGrid);
}

TEST_CASE("AVIF sampling plans from the selection and counts shared payloads only once")
{
    TempWorkspace workspace;
    writeTargetImage(workspace.inputDir() / "only.png");
    writeTargetImage(workspace.targetPath());
    REQUIRE(BuildService().run(makeBuildRequest(workspace)).ok);
    auto request = makeMosaicRequest(workspace);
    request.outputPath = utf8(workspace.outputDir() / "sample.avif");
    request.config.outputFormat = "avif";
    request.config.outW = 72;
    request.config.outH = 128;
    request.config.nativeTileW = 72;
    request.config.nativeTileH = 128;
    request.config.lRange = 255;
    request.config.avif.speed = 9;
    PreviewWorkspace cache;
    MosaicSelection selection;
    std::atomic_bool canceled{false};
    REQUIRE(MosaicService().preview(request, 77, cache, canceled, selection).ok);
    FileSizeSample sample;
    REQUIRE(sampleMosaicSize(request, selection, sample).ok);
    CHECK(sample.regions == 1);
    CHECK(sample.pixels == 72 * 128);
    CHECK_FALSE(fs::exists(u8path(request.outputPath)));
    RuntimeContext runtime(false);
    REQUIRE(MosaicService().run(request, runtime, &selection).ok);
    const auto bytes = fs::file_size(u8path(request.outputPath));
    CHECK(sample.bytes.low <= bytes);
    CHECK(sample.bytes.high >= bytes);
}

TEST_CASE("AVIF shares material and exact payload extents without changing pixels")
{
    TempWorkspace workspace;
    const auto compactPath = workspace.outputDir() / "compact.avif";
    const auto separatePath = workspace.outputDir() / "separate.avif";
    const std::array material{1, 2, 1, 2, 2, 1, 3, 2, 1, 1, 1};
    cv::Mat rgb(64, int(material.size() * 32), CV_8UC3);
    for (int i = 0; i < int(material.size()); ++i)
    {
        rgb(cv::Rect(i * 32, 0, 32, 64)).setTo(material[i] == 2 ? cv::Scalar(192, 25, 230) : cv::Scalar(21, 90, 12));
    }
    const auto render = [&](cv::Rect region, cv::Size padded, cv::Mat &output)
    {
        cv::copyMakeBorder(rgb(region), output, 0, padded.height - region.height, 0, padded.width - region.width,
                           cv::BORDER_REPLICATE | cv::BORDER_ISOLATED);
    };
    AvifEncodingOptions options;
    options.gridPolicy = AvifGridPolicy::Material;
    options.speed = 9;
    const auto plan = [&]
    {
        return planAvif(rgb.size(), {32, 64}, options, "stream", 4, 512ULL * 1024 * 1024, {true, true});
    };
    const auto materialAt = [&](size_t index) { return material.at(index); };
    for (bool lossless : {true, false})
    {
        options.lossless = lossless;
        options.deduplicate = true;
        const auto compact = writeAvif(utf8(compactPath), plan(), options, 75, render, nullptr, materialAt);
        const auto sample = measureAvifGrid(plan(), options, 75, render, nullptr, materialAt, 4000000);
        CHECK(sample.regions == compact.uniqueEncodeTasks);
        CHECK(sample.bytes == fs::file_size(compactPath));
        options.deduplicate = false;
        const auto separate = writeAvif(utf8(separatePath), plan(), options, 75, render, nullptr, materialAt);
        CHECK(compact.gridCells == 6);
        CHECK(compact.uniqueEncodeTasks == 5);
        CHECK(compact.actualEncodes == 5);
        CHECK(compact.materialReuseHits == 1);
        CHECK(compact.payloadDedupHits == 2);
        CHECK(separate.actualEncodes == 6);
        CHECK(std::filesystem::file_size(separatePath) - std::filesystem::file_size(compactPath) == compact.dedupSavedBytes);
        auto source = openImageSource(utf8(compactPath));
        REQUIRE(source->metadata().supportsEfficientRegionRead);
        ImageRead stopped;
        stopped.check = []
        {
            throw std::runtime_error("canceled");
        };
        CHECK_THROWS_WITH(source->readOverview(rgb.size(), stopped), "canceled");
        CHECK(source->decodeCount() == 0);
        const auto edge = source->readRegion({320, 2, 32, 60});
        CHECK(source->decodeCount() == 1);
        CHECK_THROWS(source->readRegion({320, 2, INT64_MAX, 60}));
        const auto decoded = source->readRegion({{}, rgb.size()});
        CHECK(cv::norm(source->readOverview(rgb.size()), decoded, cv::NORM_INF) == 0);
        CHECK(source->decodeCount() == 3);
        CHECK(cv::norm(edge, decoded(cv::Rect(320, 2, 32, 60)), cv::NORM_INF) == 0);
        CHECK(previewPathVersion(utf8(compactPath)) == previewFileVersion(readBytesUnicode(utf8(compactPath))));
        REQUIRE(decoded.size() == rgb.size());
        const auto separateSource = openImageSource(utf8(separatePath));
        CHECK(cv::norm(decoded, separateSource->readOverview(rgb.size()), cv::NORM_INF) == 0);
        CHECK(separateSource->decodeCount() < separate.gridCells);
        if (lossless)
        {
            cv::Mat expected;
            cv::cvtColor(rgb, expected, cv::COLOR_RGB2BGR);
            CHECK(cv::norm(decoded, expected, cv::NORM_INF) == 0);
        }
    }
    options.deduplicate = true;
    const auto original = readBytesUnicode(utf8(compactPath));
    const auto unpadded = [&](cv::Rect region, cv::Size, cv::Mat &output)
    {
        output = rgb(region);
    };
    CHECK_THROWS_WITH(writeAvif(utf8(compactPath), plan(), options, 75, unpadded, nullptr, materialAt),
                      "invalid RGB dimensions or format for AVIF encoding");
    CHECK(readBytesUnicode(utf8(compactPath)) == original);
    const auto partialPath = workspace.outputDir() / "canceled.avif";
    std::atomic_bool canceled{false};
    RuntimeContext runtime(false, {}, [&](const ProgressSnapshot &progress)
    {
        for (const auto &item : progress.activities)
        {
            if (item.id == "avif_encodes" && item.completed > 0)
            {
                canceled.store(true);
            }
        }
    }, &canceled);
    CHECK_THROWS(writeAvif(utf8(partialPath), plan(), options, 75, render, &runtime, materialAt));
    CHECK_FALSE(std::filesystem::exists(partialPath));
    for (const auto &item : std::filesystem::directory_iterator(workspace.outputDir()))
    {
        CHECK_FALSE(item.is_directory());
    }
}

TEST_CASE("JXL and AVIF lossless output preserves mosaic pixels")
{
    TempWorkspace workspace;
    cv::Mat material(17, 11, CV_8UC3);
    cv::RNG(1849).fill(material, cv::RNG::UNIFORM, 0, 256);
    cv::Mat target(18, 22, CV_8UC3);
    cv::RNG(3841).fill(target, cv::RNG::UNIFORM, 0, 256);
    ImageRecord tile;
    tile.id = 1;
    tile.filePath = utf8(workspace.outputDir() / "tile.png");
    REQUIRE(imwriteUnicode(tile.filePath, material));
    std::vector<int> selected(22, 0);
    selected[9] = -1;
    MosaicEngine::Config config;
    config.formatExplicit = true;
    config.overlayStrength = 0.25;
    config.threads = 2;
    OutputStats stats;
    config.outputFormat = "png";
    const auto png = utf8(workspace.outputDir() / "result.png");
    REQUIRE(writeIndexedMosaicOutput(config, png, 11, 2, 197, 31, {tile}, selected, stats, target));
    const auto expected = imreadUnicode(png);
    config.outputFormat = "avif";
    config.jpegQuality = 100;
    const auto avif = utf8(workspace.outputDir() / "result.avif");
    REQUIRE(writeIndexedMosaicOutput(config, avif, 11, 2, 197, 31, {tile}, selected, stats, target));
    CHECK(cv::norm(expected, imreadUnicode(avif), cv::NORM_INF) == 0);
    detail::OutputPlan plan;
    std::string error;
    REQUIRE(detail::makeOutputPlan({"avif", "output_extension"}, avif, 11, 2, 197, 31, true, plan, error));
    CHECK_THROWS_AS(outputBudget(config, plan, 0, 0, 0, {1ULL << 30, 1ULL << 20}), std::invalid_argument);
    REQUIRE(detail::makeOutputPlan({"avif", "explicit"}, avif, 50, 50, 2000, 2000, true, plan, error));
    const auto large = outputBudget(config, plan, 0, 0, 0, {8 * hostGiB, 4 * hostGiB});
    CHECK(large.avif.grid);
    CHECK(large.avif.size == cv::Size(100000, 100000));
    CHECK(large.avif.count() > 1);
    config.avif.lossless = true;
    config.avif.tileWidth = 128;
    config.avif.tileHeight = 64;
    config.writeMode = "stream";
    REQUIRE(writeIndexedMosaicOutput(config, avif, 11, 2, 197, 31, {tile}, selected, stats, target));
    const auto decoded = imreadUnicode(avif);
    REQUIRE(decoded.size() == expected.size());
    CHECK(cv::norm(expected, decoded, cv::NORM_INF) == 0);
    auto grid = openImageSource(avif);
    for (const auto work : {cv::Size(541, 27), cv::Size(541, 119), cv::Size(2309, 117)})
    {
        INFO("Working size " << work.width << "x" << work.height);
        cv::Mat resized;
        cv::resize(expected, resized, work, 0, 0, cv::INTER_AREA);
        const cv::Rect middle(17, 2, work.width - 17, work.height - 2);
        CHECK(cv::norm(grid->scaledWindow(work, middle), resized(middle), cv::NORM_INF) == 0);
    }
    TargetImage lazy(grid, expected.size());
    const cv::Size padded(2170, 64);
    lazy.pad(padded);
    cv::Mat reflected;
    cv::copyMakeBorder(expected, reflected, 0, 2, 0, 3, cv::BORDER_REFLECT);
    cv::Mat window, baseline;
    ImageRead stop;
    stop.check = []
    {
        throw std::runtime_error("canceled");
    };
    CHECK_THROWS_AS(lazy.readTile(19, {10, 2}, stop), std::runtime_error);
    CHECK(cv::norm(lazy.readTile(19, {10, 2}, {}), reflected(cv::Rect(1953, 32, 217, 32)), cv::NORM_INF) == 0);
    TileCompositor(lazy, 10, 2, {300, 75}).sample(19, window);
    TileCompositor(reflected, 10, 2, {300, 75}).sample(19, baseline);
    CHECK(cv::norm(window, baseline, cv::NORM_INF) == 0);
    config.writeMode = "auto";
    config.outputFormat = "jxl";
    const auto jxl = utf8(workspace.outputDir() / "result.jxl");
    REQUIRE(detail::makeOutputPlan({"jxl", "explicit"}, jxl, 1, 1, 3072, 4096, true, plan, error));
    const auto oneTile = outputBudget(config, plan, 0, 0, 0, {8 * hostGiB, 4 * hostGiB});
    CHECK(oneTile.jxlThreads == outputThreadLimit(config, plan));
    REQUIRE(detail::makeOutputPlan({"jxl", "explicit"}, jxl, 80, 20, 1000, 1000, true, plan, error));
    const auto constrained = outputBudget(config, plan, 0, 0, 0, {8 * hostGiB, 4 * hostGiB});
    const auto spacious = outputBudget(config, plan, 0, 0, 0, {96 * hostGiB, 64 * hostGiB});
    CHECK(constrained.fits);
    CHECK(constrained.stream);
    CHECK_FALSE(spacious.stream);
    CHECK(spacious.jxlBytes > constrained.jxlBytes);
    for (bool seek : {false, true})
    {
        config.writeMode = seek ? "stream" : "batch";
        config.jxlEffort = seek ? 3 : 4;
        uint64_t covered = 0;
        RuntimeContext runtime(false, {}, [&](const ProgressSnapshot &progress)
        {
            for (const auto &activity : progress.activities)
            {
                if (activity.id == "jxl_blocks")
                {
                    covered = activity.completed;
                }
            }
        });
        runtime.requestOutputPreview();
        REQUIRE(writeIndexedMosaicOutput(config, jxl, 11, 2, 197, 31, {tile}, selected, stats, target, &runtime));
        auto source = openImageSource(jxl);
        CHECK(source->metadata().size() == expected.size());
        ImageRead task;
        task.cacheLimit = 0;
        task.progress = [](const char *, uint64_t done, uint64_t)
        {
            if (done)
            {
                throw std::runtime_error("cancel");
            }
        };
        CHECK_THROWS(source->readRegion({0, 0, 1, 1}, task));
        CHECK(source->diskBytes() == 0);
        task.progress = {};
        const cv::Rect region(504, 3, 1050, 55);
        const cv::Rect edge(1554, 4, 613, 57);
        auto right = std::async(std::launch::async, [&] { return source->readRegion(edge, task); });
        const auto left = source->readRegion(region, task);
        const auto pixels = right.get();
        task.check = []
        {
            throw std::runtime_error("canceled");
        };
        CHECK_THROWS_WITH(source->readOverview(expected.size(), task), "canceled");
        task.check = {};
        CHECK(cv::norm(source->readOverview(expected.size(), task), expected, cv::NORM_INF) == 0);
        CHECK(source->decodeCount() == 2); // 一次取消，两次并发读取共享下一次成功解码。
        CHECK(source->diskBytes() == expected.total() * 3);
        source.reset();
        CHECK(cv::norm(left, expected(region), cv::NORM_INF) == 0);
        CHECK(cv::norm(pixels, expected(edge), cv::NORM_INF) == 0);
        CHECK(covered == 271 * 8);
        CHECK(stats.failed == 1);
        CHECK(runtime.snapshot().outputPreview);
        CHECK(stats.previewPath.empty());
        std::ifstream stream(u8path(jxl), std::ios::binary);
        const std::vector<uint8_t> bytes(std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{});
        const std::unique_ptr<JxlDecoder, decltype(&JxlDecoderDestroy)> decoder(JxlDecoderCreate(nullptr), JxlDecoderDestroy);
        REQUIRE(decoder);
        REQUIRE(JxlDecoderSubscribeEvents(decoder.get(), JXL_DEC_FULL_IMAGE) == JXL_DEC_SUCCESS);
        REQUIRE(JxlDecoderSetInput(decoder.get(), bytes.data(), bytes.size()) == JXL_DEC_SUCCESS);
        JxlDecoderCloseInput(decoder.get());
        REQUIRE(JxlDecoderProcessInput(decoder.get()) == JXL_DEC_NEED_IMAGE_OUT_BUFFER);
        const JxlPixelFormat format{3, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0};
        cv::Mat rgb(expected.size(), CV_8UC3);
        REQUIRE(JxlDecoderSetImageOutBuffer(decoder.get(), &format, rgb.data, rgb.total() * rgb.elemSize()) == JXL_DEC_SUCCESS);
        REQUIRE(JxlDecoderProcessInput(decoder.get()) == JXL_DEC_FULL_IMAGE);
        cv::cvtColor(rgb, rgb, cv::COLOR_RGB2BGR);
        CHECK(cv::norm(expected, rgb, cv::NORM_INF) == 0);
        CHECK(measureJxl(expected.size(), 100, config.jxlEffort, seek, [&](cv::Rect rect, cv::Mat &pixels)
        {
            cv::cvtColor(expected(rect), pixels, cv::COLOR_BGR2RGB);
        }, nullptr) == bytes.size());
    }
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

TEST_CASE("PNG multirow writing preserves refresh boundaries and encoded bytes")
{
    TempWorkspace workspace;
    cv::Mat rgb(2017, 37, CV_8UC3);
    cv::randu(rgb, 0, 255);
    const auto oldPath = utf8(workspace.outputDir() / "rows.png");
    const auto newPath = utf8(workspace.outputDir() / "blocks.png");
    PngStreamWriter rows(oldPath, rgb.cols, rgb.rows, 1);
    PngStreamWriter blocks(newPath, rgb.cols, rgb.rows, 1);
    for (int y = 0; y < rgb.rows; ++y)
    {
        REQUIRE(rows.writeRow(rgb.ptr<uint8_t>(y)));
    }
    for (int y = 0; y < rgb.rows; y += 64)
    {
        REQUIRE(blocks.writeRows(rgb.ptr<uint8_t>(y), rgb.step, std::min(64, rgb.rows - y)));
    }
    REQUIRE(rows.close());
    REQUIRE(blocks.close());
    PngStreamWriter partial(utf8(workspace.outputDir() / "partial.png"), rgb.cols, rgb.rows, 1);
    REQUIRE(partial.writeRows(rgb.ptr<uint8_t>(), rgb.step, rgb.rows - 1));
    CHECK_FALSE(partial.close());
    CHECK_FALSE(partial.close());
    std::ifstream a(u8path(oldPath), std::ios::binary), b(u8path(newPath), std::ios::binary);
    CHECK(std::string(std::istreambuf_iterator<char>(a), {}) == std::string(std::istreambuf_iterator<char>(b), {}));
}

TEST_CASE("Parallel PNG round-trips all compression levels across row and block boundaries")
{
    TempWorkspace workspace;
    cv::Mat padded(197, 261, CV_8UC3);
    cv::Mat rgb = padded.colRange(0, 257); // 给编码器带填充的跨行步幅。
    cv::RNG(123).fill(rgb, cv::RNG::UNIFORM, 0, 256);
    for (int y = 1; y < rgb.rows; y += 3)
    {
        rgb.row(y - 1).copyTo(rgb.row(y));
    }
    cv::Mat expected;
    cv::cvtColor(rgb, expected, cv::COLOR_RGB2BGR);

    const ParallelPngPlan plan{3, 47, 0};
    WorkerPool pool(3);
    const auto path = utf8(workspace.outputDir() / "并行.png");
    for (int level = 1; level <= 9; ++level)
    {
        CAPTURE(level);
        ParallelPngWriter writer(path, rgb.cols, rgb.rows, level, level == 1, plan, pool);
        for (int y = 0; y < rgb.rows; y += 13)
        {
            writer.writeRows(rgb.ptr<uint8_t>(y), rgb.step, std::min(13, rgb.rows - y));
        }
        REQUIRE(writer.close());
        const auto decoded = imreadUnicode(path);
        REQUIRE(decoded.size() == expected.size());
        CHECK(cv::norm(decoded, expected, cv::NORM_INF) == 0);
    }

    ParallelPngWriter partial(path, rgb.cols, rgb.rows, 6, false, plan, pool);
    partial.writeRows(rgb.data, rgb.step, rgb.rows - 1);
    CHECK_FALSE(partial.close());
    CHECK_FALSE(partial.close());
}

TEST_CASE("PNG planner fills worker slots before increasing block size")
{
    constexpr uint64_t MiB = 1024 * 1024;
    const auto medium = planParallelPng(1024, 768, 32, 64 * MiB);
    CHECK(medium.workers == 32);
    CHECK(medium.blockRows == 24);
    CHECK(planParallelPng(1024, 768, 4, 64 * MiB).workers == 4);
    const auto limited = planParallelPng(1024, 768, 32, 2 * MiB);
    CHECK(limited.workers == 3);
    CHECK(limited.bufferBytes <= 2 * MiB);
    CHECK(planParallelPng(64, 64, 32, 64 * MiB).workers == 0);
    const auto wide = planParallelPng(2000000, 4, 32, 64 * MiB);
    CHECK(wide.workers == 4);
    CHECK(wide.blockRows == 1);
}

TEST_CASE("PNG output uses the same pixels in serial, stream and batch modes")
{
    TempWorkspace workspace;
    const cv::Mat tile(256, 256, CV_8UC3, cv::Scalar(20, 90, 210));
    const auto source = workspace.inputDir() / "tile.png";
    requireWriteImage(source, tile);
    ImageRecord record;
    record.id = 1;
    record.filePath = utf8(source);
    const std::vector<int> selected(12, 0);
    MosaicEngine::Config config;
    config.outputFormat = "png";
    config.formatExplicit = true;
    OutputStats stats;
    cv::Mat expected;
    for (int threads : {1, 2, 0})
    {
        CAPTURE(threads);
        config.threads = threads;
        config.writeMode = threads == 0 ? "batch" : "stream";
        config.pngCompressionLevel = threads == 2 ? 9 : 6;
        const auto path = utf8(workspace.outputDir() / (std::to_string(threads) + ".png"));
        detail::OutputPlan plan;
        std::string error;
        REQUIRE(detail::makeOutputPlan({"png", "explicit"}, path, 4, 3, tile.cols, tile.rows, true, plan, error));
        const auto expectedWorkers = std::max<size_t>(1, outputBudget(config, plan, 0, 0).png.workers);
        REQUIRE(writeIndexedMosaicOutput(config, plan, {record}, selected, stats));
        CHECK(stats.pngWorkerSlots == expectedWorkers);
        CHECK(stats.pngWorkerSlots <= stats.workerSlots);
        CHECK((stats.pngBufferBytes != 0) == (stats.pngWorkerSlots > 1));
        if (threads > 0)
        {
            CHECK(stats.pngWorkerSlots <= static_cast<size_t>(threads));
        }
        const auto decoded = imreadUnicode(path);
        REQUIRE(decoded.size() == cv::Size(1024, 768));
        if (threads == 1)
        {
            expected = decoded;
            CHECK(decoded.at<cv::Vec3b>(0, 0) == tile.at<cv::Vec3b>(0, 0));
        }
        CHECK(cv::norm(decoded, expected, cv::NORM_INF) == 0);
    }
}
