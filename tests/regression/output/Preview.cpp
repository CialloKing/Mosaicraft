#include "doctest.h"
#include "core/library/LibraryStitch.h"
#include "core/output/MosaicOutput.h"
#include "core/output/OutputPublication.h"
#include "core/output/PreviewAccumulator.h"
#include "core/output/writers/DeepZoomWriter.h"
#include "core/runtime/WorkerPool.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <iostream>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("preview accumulator bounds dimensions and preserves small images")
{
    CHECK(PreviewAccumulator::outputSize({37, 19}) == cv::Size(37, 19));
    CHECK_THROWS_AS(PreviewAccumulator::outputSize({0, 1}), std::invalid_argument);
    for (const cv::Size source : {cv::Size(74880, 141760), cv::Size(115380, 160000),
                                  cv::Size(1400, 30000), cv::Size(1, INT_MAX), cv::Size(INT_MAX, INT_MAX)})
    {
        const auto size = PreviewAccumulator::outputSize(source);
        CHECK(size.width >= 1);
        CHECK(size.height >= 1);
        CHECK(size.width <= std::min(source.width, PreviewAccumulator::kMaxWidth));
        CHECK(size.height <= std::min(source.height, PreviewAccumulator::kJpegLimit));
        CHECK(static_cast<int64_t>(size.width) * size.height <= PreviewAccumulator::kMaxPixels);
    }
    cv::Mat smallImage(19, 37, CV_8UC3);
    cv::RNG(42).fill(smallImage, cv::RNG::UNIFORM, 0, 256);
    PreviewAccumulator preview(smallImage.size());
    CHECK_THROWS_AS(preview.image(), std::logic_error);
    CHECK_THROWS_AS(preview.append(smallImage, 1), std::invalid_argument);
    preview.append(smallImage, 0);
    CHECK(cv::norm(preview.image(), smallImage, cv::NORM_INF) == 0);
    CHECK_THROWS_AS(preview.append(smallImage.row(0), smallImage.rows), std::invalid_argument);
}

TEST_CASE("preview accumulator area averages independently of strip boundaries")
{
    cv::Mat storage(703, 1709, CV_8UC3);
    cv::Mat source = storage(cv::Rect(3, 1, 1703, 701)); // 同时覆盖非连续行和非整数缩放。
    cv::RNG(123).fill(source, cv::RNG::UNIFORM, 0, 256);
    const cv::Mat original = source.clone();
    PreviewAccumulator whole(source.size()), strips(source.size());
    whole.append(source, 0);
    for (int y = 0; y < source.rows;)
    {
        const int count = std::min(1 + y % 71, source.rows - y);
        strips.append(source.rowRange(y, y + count), y, 4);
        y += count;
    }
    cv::Mat expected;
    cv::resize(source, expected, PreviewAccumulator::outputSize(source.size()), 0, 0, cv::INTER_AREA);
    CHECK(cv::norm(whole.image(), expected, cv::NORM_INF) <= 1);
    CHECK(cv::norm(whole.image(), strips.image(), cv::NORM_INF) == 0);
    CHECK(cv::norm(source, original, cv::NORM_INF) == 0);
}

TEST_CASE("parallel Deep Zoom drains the failing level before discarding unpublished output")
{
    TempWorkspace workspace;
    const auto destination = workspace.outputDir() / "deepzoom";
    {
        OutputPublication publication(utf8(destination), true, false);
        const auto stage = u8path(publication.workPath());
        const auto source = stage / "index_files" / "0";
        REQUIRE(fs::create_directories(source));
        const cv::Mat image(257, 257, CV_8UC3, cv::Scalar(20, 60, 90));
        requireWriteImage(source / "0_0.jpg", image);
        WorkerPool pool(4);
        RuntimeContext runtime(false);
        // 4×4 切片达到并行门槛；模拟其中一个顶层文件不能写入。
        auto write = +[](const std::string &path, const cv::Mat &tile, const std::vector<int> &params)
        {
            return u8path(path).filename() != "0_0.jpg" && imwriteUnicode(path, tile, params);
        };
        CHECK_FALSE(DeepZoomWriter::buildPyramid(utf8(source), 257, 257, 3, 3, 95, pool, false, &runtime, write));
        const auto diagnostic = runtime.snapshot().diagnostic;
        CHECK(diagnostic.code == "output_write_failed");
        CHECK(u8path(diagnostic.path).filename() == "0_0.jpg");
        CHECK(fs::is_regular_file(stage / "index_files" / "_source_tiles" / "0_0.jpg"));
        CHECK_FALSE(fs::exists(stage / "index.dzi"));
        CHECK_FALSE(fs::exists(stage / "index.html"));
        CHECK_FALSE(fs::exists(destination));
    }
    CHECK_FALSE(fs::exists(destination));
}

TEST_CASE("optional preview uses final pixels and agrees across formats and output modes")
{
    TempWorkspace workspace;
    cv::Mat source(11, 17, CV_8UC3), target(6, 4, CV_8UC3);
    cv::RNG(42).fill(source, cv::RNG::UNIFORM, 0, 256);
    cv::RNG(123).fill(target, cv::RNG::UNIFORM, 0, 256);
    const auto sourcePath = workspace.inputDir() / "source.png";
    requireWriteImage(sourcePath, source);
    ImageRecord record;
    record.id = 1;
    record.filePath = utf8(sourcePath);
    const std::vector<int> selected{0, 0, 0, -1, 0, 0};
    MosaicEngine::Config config;
    config.formatExplicit = true;
    config.benchmark = true;
    config.overlayStrength = 0.25;
    cv::Mat referencePreview;
    for (const std::string format : {"png", "jpg", "tiff", "webp"})
    {
        for (const std::string mode : {"batch", "stream"})
        {
            config.outputFormat = format;
            config.writeMode = mode;
            config.generatePreview = false;
            OutputStats stats;
            const auto stem = std::string(u8"中文预览-") + format + "-" + mode;
            const auto path = utf8(workspace.outputDir() / u8path(stem + ".jpg"));
            const auto previewPath = workspace.outputDir() / u8path(stem + "_preview.jpg");
            REQUIRE(writeIndexedMosaicOutput(config, path, 2, 3, 851, 53, {record}, selected, stats, target));
            const cv::Mat baseline = imreadUnicode(stats.path);
            REQUIRE_FALSE(baseline.empty());
            CHECK(stats.previewPath.empty());
            CHECK(stats.previewMs == 0);
            CHECK_FALSE(fs::exists(previewPath));
            config.generatePreview = true;
            REQUIRE(writeIndexedMosaicOutput(config, path, 2, 3, 851, 53, {record}, selected, stats, target));
            CHECK(stats.previewPath == utf8(previewPath));
            CHECK(stats.previewMs > 0);
            CHECK(stats.previewMs <= stats.encodingMs);
            CHECK(u8path(stats.path).extension() == "." + format);
            CHECK(cv::norm(imreadUnicode(stats.path), baseline, cv::NORM_INF) == 0);
            const cv::Mat preview = imreadUnicode(stats.previewPath);
            REQUIRE_FALSE(preview.empty());
            CHECK(preview.size() == PreviewAccumulator::outputSize(baseline.size()));
            if (referencePreview.empty())
            {
                // 无损主图独立提供参考像素，检查合成效果进入预览且质量固定为 92。
                PreviewAccumulator expected(baseline.size());
                expected.append(baseline, 0);
                std::vector<uint8_t> encoded;
                REQUIRE(cv::imencode(".jpg", expected.image(), encoded, {cv::IMWRITE_JPEG_QUALITY, 92}));
                referencePreview = cv::imdecode(encoded, cv::IMREAD_COLOR);
            }
            CHECK(cv::norm(preview, referencePreview, cv::NORM_INF) == 0);
            config.generatePreview = false;
            const auto previewTime = fs::last_write_time(previewPath);
            REQUIRE(writeIndexedMosaicOutput(config, path, 2, 3, 851, 53, {record}, selected, stats, target));
            CHECK(fs::last_write_time(previewPath) == previewTime);
        }
    }
    CHECK(cv::norm(imreadUnicode(record.filePath), source, cv::NORM_INF) == 0);
}

TEST_CASE("library stitch preserves ordered native tiles and publishes the result together")
{
    TempWorkspace workspace;
    auto build = makeBuildRequest(workspace);
    build.normalizeWidth = 24;
    build.normalizeHeight = 32;
    for (int i = 0; i < 5; ++i)
    {
        requireWriteImage(workspace.inputDir() / (std::to_string(i) + ".png"),
            cv::Mat(32, 24, CV_8UC3, cv::Scalar(i * 40, i * 20, 255 - i * 30)));
    }
    REQUIRE(BuildService().run(build).ok);
    LibraryStitchRequest request;
    request.dbPath = build.dbPath;
    request.outputPath = utf8(workspace.mosaicPath());
    request.layout.columns = 3;
    request.thumbnail = true;
    RuntimeContext runtime(false);
    LibraryStitchLayout layout;
    REQUIRE(exportLibraryStitch(request, runtime, &layout).ok);
    REQUIRE(layout.ordered.size() == 5);
    REQUIRE(runtime.snapshot().artifacts.size() == 2);
    const auto main = imreadUnicode(request.outputPath);
    REQUIRE(main.size() == cv::Size(72, 64));
    for (int i = 0; i < 5; ++i)
    {
        const auto material = imreadUnicode(layout.ordered[i].filePath);
        CHECK(cv::norm(main(cv::Rect(i % 3 * 24, i / 3 * 32, 24, 32)), material, cv::NORM_INF) == 0);
    }
    CHECK(cv::norm(main(cv::Rect(48, 32, 24, 32)),
        cv::Mat(32, 24, CV_8UC3, cv::Scalar::all(kLibraryStitchBackground)), cv::NORM_INF) == 0);
    REQUIRE(fs::remove(u8path(layout.ordered.back().filePath)));
    request.overwrite = true;
    RuntimeContext failed(false);
    CHECK_FALSE(exportLibraryStitch(request, failed).ok);
    CHECK(failed.snapshot().artifacts.empty());
    CHECK(cv::norm(imreadUnicode(request.outputPath), main, cv::NORM_INF) == 0);
}

TEST_CASE("preview write failures preserve the closed main image")
{
    TempWorkspace workspace;
    const cv::Mat source(4, 6, CV_8UC3, cv::Scalar(20, 80, 160));
    const auto sourcePath = workspace.inputDir() / "source.png";
    requireWriteImage(sourcePath, source);
    ImageRecord record;
    record.id = 1;
    record.filePath = utf8(sourcePath);
    MosaicEngine::Config config;
    config.outputFormat = "png";
    config.formatExplicit = true;
    config.generatePreview = true;
    const auto path = utf8(workspace.outputDir() / u8path(u8"保存失败.png"));
    const auto previewPath = workspace.outputDir() / u8path(u8"保存失败_preview.jpg");
    fs::create_directory(previewPath); // 用目录模拟预览文件无法写入。
    OutputStats stats;
    std::ostringstream errors;
    auto *previous = std::cerr.rdbuf(errors.rdbuf());
    const bool ok = writeIndexedMosaicOutput(config, path, 1, 1, 6, 4, {record}, {0}, stats);
    std::cerr.rdbuf(previous);
    CHECK_FALSE(ok);
    CHECK(errors.str().find("preview write failed") != std::string::npos);
    CHECK(errors.str().find("main image saved: " + path) != std::string::npos);
    CHECK(stats.previewPath.empty());
    CHECK(cv::norm(imreadUnicode(path), source, cv::NORM_INF) == 0);
    config.generatePreview = false;
    REQUIRE(writeIndexedMosaicOutput(config, path, 1, 1, 6, 4, {record}, {0}, stats));
    CHECK(fs::is_directory(previewPath));
    for (bool deepZoom : {false, true})
    {
        config.generatePreview = true;
        config.outputMode = deepZoom ? OutputMode::DeepZoom : OutputMode::Tiles;
        config.outputMode = deepZoom ? OutputMode::DeepZoom : OutputMode::Tiles;
        CHECK_FALSE(writeIndexedMosaicOutput(config, path, 1, 1, 6, 4, {record}, {0}, stats));
    }
}
