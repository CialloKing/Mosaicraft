#include "doctest.h"
#include "core/image/ImageSource.h"
#include "core/output/MosaicOutput.h"
#include "core/output/OutputPlan.h"
#include "core/output/TileCompositor.h"
#include "core/output/writers/JxlWriter.h"
#include "core/runtime/HostMemory.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <cstdint>
#include <fstream>
#include <future>
#include <ios>
#include <iterator>
#include <jxl/decode.h>
#include <memory>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <stdexcept>
#include <string>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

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
