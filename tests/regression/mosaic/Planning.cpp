#include "doctest.h"
#include "compute/cuda/CudaBackend.h"
#include "core/api/ApiJson.h"
#include "core/api/ApiRequestParser.h"
#include "core/library/DatabaseService.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/mosaic/matching/MatchingAccess.h"
#include "core/mosaic/matching/MatchingBatch.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "json.hpp"
#include "tests/support/RegressionFixtures.h"

#include <algorithm>
#include <fstream>
#include <opencv2/core.hpp>
#include <string>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("oversized single images use the planned format tile and actual path")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    requireWriteImage(workspace.targetPath(), cv::Mat(4, 8, CV_8UC3, cv::Scalar(70, 110, 150)));
    REQUIRE(BuildService().run(makeBuildRequest(workspace)).ok);
    for (const auto &format : {std::string("jpg"), std::string("webp")})
    {
        for (bool explicitFormat : {false, true})
        {
            auto request = makeMosaicRequest(workspace);
            request.config.outW = request.config.outH = 0;
            request.config.tileW = request.config.tileH = 4;
            request.config.nativeTileW = format == "jpg" ? 33000 : 8200;
            request.config.nativeTileH = 1;
            request.config.outputFormat = format;
            request.config.formatExplicit = explicitFormat;
            request.config.generatePreview = true;
            request.config.overlayStrength = 0.25;
            request.config.analyze = true;
            const auto stem = workspace.outputDir() / (format + (explicitFormat ? "-explicit" : "-auto"));
            request.outputPath = utf8(stem) + "." + format;
            RuntimeContext runtime(false);
            REQUIRE(MosaicService().run(request, runtime).ok);
            const auto snapshot = runtime.snapshot();
            const std::string actualFormat = explicitFormat ? format : "png";
            REQUIRE(snapshot.outputPlan.has_value());
            CHECK(snapshot.outputPlan->formatSource == (explicitFormat ? "explicit" : "output_extension"));
            CHECK(snapshot.outputPlan->requestedFormat == format);
            CHECK(snapshot.outputPlan->format == actualFormat);
            CHECK(snapshot.warnings.at(explicitFormat ? "output_scaled" : "output_format_changed").count == 1);
            const auto actual = utf8(stem) + "." + actualFormat;
            CHECK(snapshot.format == actualFormat);
            CHECK(snapshot.width == (explicitFormat ? (format == "jpg" ? 65500 : 16382)
                                                   : 2 * request.config.nativeTileW));
            CHECK(snapshot.height == 1);
            const auto image = imreadUnicode(actual);
            REQUIRE_FALSE(image.empty());
            CHECK(image.cols == snapshot.width);
            CHECK(image.rows == snapshot.height);
            CHECK(fs::exists(u8path(utf8(stem) + "_preview.jpg")));
            CHECK(fs::exists(u8path(utf8(stem) + "_analysis/report.html")));
            if (!explicitFormat)
            {
                CHECK_FALSE(fs::exists(u8path(request.outputPath)));
            }
            const auto main = std::find_if(snapshot.artifacts.begin(), snapshot.artifacts.end(),
                                          [](const Artifact &item)
                                          {
                                              return item.id == "main";
                                          });
            REQUIRE(main != snapshot.artifacts.end());
            CHECK(u8path(main->path).extension() == "." + actualFormat);
        }
    }
}

TEST_CASE("target size resolves pixel and percentage requests before matching")
{
    using nlohmann::json;
    struct Case
    {
        const char *value;
        int width, height;
    };
    for (const auto &entry : {Case{"1200X800", 1200, 800}, Case{"1200xauto", 1200, 1789},
                              Case{"autox80", 54, 80}, Case{"50%", 27, 40}, Case{"200%", 106, 158},
                              Case{"12.5%", 7, 10}, Case{"0.001%", 1, 1}, Case{"100%", 53, 79}})
    {
        CAPTURE(entry.value);
        const json fields = {{"inputPath", "target.png"}, {"targetSize", entry.value}};
        MosaicRequest request, restored;
        RequestError error;
        REQUIRE(parseMosaicRequestJson(fields.dump(), request, error));
        const auto serialized = mosaicRequestToJson(request);
        CHECK_FALSE(serialized.contains("upscale"));
        REQUIRE(parseMosaicRequestJson(serialized.dump(), restored, error));
        TargetGeometry geometry;
        std::string detail;
        REQUIRE(resolveTargetGeometry(53, 79, restored.config, geometry, detail));
        CHECK(geometry.width == entry.width);
        CHECK(geometry.height == entry.height);
    }
    for (auto size : {"0%", "-50%", "1e2%", "12.5001%", "12.%", "autoXauto", "0x80", "50", "1x1x1",
                      "1000000000000000000%"})
    {
        CAPTURE(size);
        MosaicRequest request;
        RequestError error;
        const json fields = {{"inputPath", "target.png"}, {"targetSize", size}};
        CHECK_FALSE(parseMosaicRequestJson(fields.dump(), request, error));
        CHECK(error.field == "targetSize");
    }
    for (const auto &spec : {json{{"targetSize", "50%"}, {"outH", 0}}, json{{"upscale", 1}},
                             json{{"targetSize", 50}}})
    {
        auto fields = spec;
        fields["inputPath"] = "target.png";
        MosaicRequest request;
        RequestError error;
        CHECK_FALSE(parseMosaicRequestJson(fields.dump(), request, error));
    }
    MosaicEngine::Config config;
    TargetGeometry geometry;
    std::string detail;
    config.targetPercentMilli = 200000;
    CHECK_FALSE(resolveTargetGeometry(600000, 1, config, geometry, detail));
    REQUIRE(resolveTargetGeometry(6000, 6000, config, geometry, detail));
    CHECK(geometry.width == 12000);
    CHECK(geometry.height == 12000);
    REQUIRE(resolveTargetGeometry(10000, 10001, config, geometry, detail));
    CHECK(geometry.height == 20002);
    config.targetPercentMilli = 5000;
    REQUIRE(resolveTargetGeometry(100000, 100000, config, geometry, detail));
    CHECK(geometry.width == 5000);
    CHECK(geometry.height == 5000);
    CHECK_FALSE(resolveTargetGeometry(1000001, 32, config, geometry, detail));
    config.outputMode = OutputMode::Html;
    CHECK_FALSE(resolveTargetGeometry(100000, 100000, config, geometry, detail));
    config.outputMode = OutputMode::Image;

    config.targetPercentMilli = 1000000;
    REQUIRE(resolveTargetGeometry(10000, 10000, config, geometry, detail));
    CHECK(geometry.width == 100000);
    CHECK(geometry.height == 100000);
    config.targetPercentMilli = 1000010;
    CHECK_FALSE(resolveTargetGeometry(10000, 10000, config, geometry, detail));

    config.targetPercentMilli = 0;
    config.outW = config.outH = 100000;
    REQUIRE(resolveTargetGeometry(100, 100, config, geometry, detail));
    ++config.outH;
    CHECK_FALSE(resolveTargetGeometry(100, 100, config, geometry, detail));
}

TEST_CASE("output plans match explicit tiles and published directory files")
{
    TempWorkspace workspace;
    const cv::Mat pixels(16, 16, CV_8UC3, cv::Scalar(70, 110, 150));
    requireWriteImage(workspace.inputDir() / "asset.png", pixels);
    requireWriteImage(workspace.targetPath(), pixels);
    auto build = makeBuildRequest(workspace);
    build.backend = BackendPolicy::Cpu;
    build.normalizeWidth = 36;
    build.normalizeHeight = 24;
    REQUIRE(BuildService().run(build).ok);
    nlohmann::json fields = {{"inputPath", utf8(workspace.targetPath())}, {"dbPath", utf8(workspace.dbPath())},
                             {"tileW", 16}, {"tileH", 16}, {"backend", "cpu"}, {"threads", 1}, {"seed", 1}};
    for (bool explicitSize : {false, true})
    {
        const auto output = workspace.outputDir() / (explicitSize ? "explicit.png" : "default.png");
        fields["outputPath"] = utf8(output);
        fields["outputMode"] = "image";
        if (explicitSize)
        {
            fields["nativeTileW"] = 180;
            fields["nativeTileH"] = 320;
        }
        MosaicRequest request;
        RequestError error;
        REQUIRE(parseMosaicRequestJson(fields.dump(), request, error));
        CHECK(mosaicRequestToJson(request).contains("nativeTileW") == explicitSize);
        MosaicPlan plan;
        REQUIRE(planMosaic(request, plan).ok);
        const auto size = explicitSize ? cv::Size(180, 320) : cv::Size(320, 180);
        CHECK(cv::Size(plan.output.width, plan.output.height) == size);
        REQUIRE(MosaicService().run(request).ok);
        CHECK(imreadUnicode(utf8(output)).size() == size);
    }
    for (const std::string mode : {"deepzoom", "tiles"})
    {
        const auto output = workspace.outputDir() / mode;
        fields["outputPath"] = utf8(output);
        fields["outputMode"] = mode;
        fields["nativeTileW"] = 24;
        fields["nativeTileH"] = 16;
        MosaicRequest request;
        RequestError error;
        REQUIRE(parseMosaicRequestJson(fields.dump(), request, error));
        MosaicPlan plan;
        REQUIRE(planMosaic(request, plan).ok);
        CHECK(u8path(plan.output.path) == output / (mode == "deepzoom" ? "index.dzi" : "index_files/0"));
        REQUIRE(MosaicService().run(request).ok);
        CHECK(fs::exists(u8path(plan.output.path)));
        CHECK(fs::exists(output / ".mosaicraft-output.json"));
        const auto files = std::count_if(fs::recursive_directory_iterator(output), fs::recursive_directory_iterator(),
                                         [](const auto &entry)
                                         {
                                             return entry.is_regular_file();
                                         });
        CHECK(plan.files == files);
        request.directoryOutput = request.atomicOutput = false;
        request.outputPath = utf8(workspace.outputDir() / "legacy");
        MosaicPlan legacy;
        REQUIRE(planMosaic(request, legacy).ok);
        CHECK(u8path(legacy.output.path).filename() == (mode == "deepzoom" ? "legacy.dzi" : "0"));
        CHECK(legacy.files + 1 == plan.files);
    }
}

TEST_CASE("output adaptation preserves fixed seed selections and committed usage")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    requireWriteImage(workspace.targetPath(), cv::Mat(4, 8, CV_8UC3, cv::Scalar(70, 110, 150)));
    REQUIRE(BuildService().run(makeBuildRequest(workspace)).ok);
    const auto snapshot = workspace.root / "snapshot.db";
    fs::copy_file(workspace.dbPath(), snapshot);
    for (bool gpu : {false, true})
    {
        if (gpu && !cuda::isCudaAvailable())
        {
            continue;
        }
        std::vector<int> reference, referenceUsage;
        for (const auto &format : {std::string("png"), std::string("jpg"), std::string("webp")})
        {
            fs::copy_file(snapshot, workspace.dbPath(), fs::copy_options::overwrite_existing);
            auto request = makeMosaicRequest(workspace);
            request.outputPath = utf8(workspace.outputDir() / (format + "." + format));
            request.config.outputFormat = format;
            request.config.useGpu = gpu;
            request.config.outW = request.config.outH = 0;
            request.config.tileW = request.config.tileH = 4;
            request.config.nativeTileW = 33000;
            request.config.nativeTileH = 1;
            request.config.topNRandom = 3;
            request.config.lRange = 255;
            request.config.analyze = true;
            MosaicEngine engine;
            MatchingAccess::configure(engine, MatchingLimits{}, true, 123);
            std::vector<int> selected, usage;
            MatchingAccess::captureSelections(engine, selected);
            RuntimeContext runtime(false);
            REQUIRE(engine.generate(request.inputPath, request.dbPath, request.outputPath, request.config, runtime));
            for (const auto &record : Database(request.dbPath).allRecords())
            {
                usage.push_back(record.useCount);
            }
            for (const auto &item : DatabaseService().usage({request.dbPath}).usage.top)
            {
                usage.insert(usage.end(), {item.id, item.runs, item.tiles});
            }
            if (format == "png")
            {
                reference = selected;
                referenceUsage = usage;
            }
            else
            {
                CHECK(selected == reference);
                CHECK(usage == referenceUsage);
            }
        }
    }
    auto failed = makeMosaicRequest(workspace);
    const auto blocker = workspace.root / "blocked";
    std::ofstream(blocker) << "not a directory";
    failed.outputPath = utf8(blocker / "result.jpg");
    RuntimeContext runtime(false);
    CHECK_FALSE(MosaicService().run(failed, runtime).ok);
    const auto result = runtime.snapshot();
    REQUIRE(result.outputPlan.has_value());
    CHECK(result.outputPlan->format == "png");
    CHECK(result.format.empty());
    CHECK(result.artifacts.empty());
    CHECK(result.diagnostic.code == "output_write_failed");
}
