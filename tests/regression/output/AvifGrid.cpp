#include "doctest.h"
#include "core/image/ImageSource.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/mosaic/MosaicSelection.h"
#include "core/output/MosaicOutput.h"
#include "core/output/avif/AvifContainer.h"
#include "core/output/avif/AvifGridPlanner.h"
#include "core/output/avif/AvifWriter.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <stdexcept>
#include <string_view>

using namespace mosaicraft;
using namespace mosaicraft::test;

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
    CHECK(plan(255, 256, {64, 64}).singleMaterialGrid);
    options.maxBlocks = 65279;
    CHECK_FALSE(plan(256, 255, {64, 64}).singleMaterialGrid);
    options.maxBlocks = 65281;
    CHECK_THROWS_AS(plan(2, 2, {64, 64}), std::invalid_argument);
    options.maxBlocks = 65280;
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
