#include "doctest.h"
#include "core/image/ImageSource.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/mosaic/MosaicSelection.h"
#include "core/output/MosaicOutput.h"
#include "core/output/MosaicRegionRenderer.h"
#include "core/output/avif/AvifContainer.h"
#include "core/output/avif/AvifGridPlanner.h"
#include "core/output/avif/AvifGridWriter.h"
#include "core/output/avif/AvifWriter.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <random>
#include <set>
#include <stdexcept>
#include <string_view>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("AVIF cropped references count missing materials only inside the visible region")
{
    MosaicRegionRenderer renderer({1, 1}, 3, 9, [](size_t)
    {
        return std::shared_ptr<const cv::Mat>();
    });
    cv::Mat rgb;
    renderer.render({0, 0, 2, 2}, rgb, 1);
    renderer.reuseFailures({0, 0, 2, 2}, {2, 2, 1, 1});
    CHECK(renderer.failures() == 5);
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
    options.deduplicate = false;
    CHECK(plan(256, 256, {64, 64}).equivalentMaterials == 65536);
    options.deduplicate = true;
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

TEST_CASE("AVIF Grid minimizes encoded area against exhaustive rectangular grouping")
{
    std::mt19937 random(42);
    AvifEncodingOptions options;
    options.maxBlocks = 6;
    for (int trial = 0; trial < 64; ++trial)
    {
        const unsigned w = 4 + random() % 8, h = 3 + random() % 7;
        std::vector<int64_t> ids(w * h);
        for (auto &id : ids)
        {
            id = random() % 4 ? int64_t(random() % (2 + trial % 5)) : INT64_MIN;
        }
        uint64_t minimum = UINT64_MAX;
        for (unsigned a = 1; a <= w; ++a)
        {
            for (unsigned b = 1; b <= h; ++b)
            {
                if (((w + a - 1) / a) * ((h + b - 1) / b) > options.maxBlocks)
                {
                    continue;
                }
                // 独立穷举每个可见矩形的全部来源，同尺寸只保留最早出现的一份。
                std::vector<cv::Rect> blocks;
                for (unsigned y = 0; y < h; y += b)
                {
                    for (unsigned x = 0; x < w; x += a)
                    {
                        blocks.emplace_back(x, y, std::min(a, w - x), std::min(b, h - y));
                    }
                }
                uint64_t unique = 0;
                for (const auto &dst : blocks)
                {
                    const auto covered = std::any_of(blocks.begin(), blocks.end(), [&](const cv::Rect &src)
                    {
                        if (src.width < dst.width || src.height < dst.height ||
                            (src.size() == dst.size() && src.y * w + src.x >= dst.y * w + dst.x))
                        {
                            return false;
                        }
                        for (int y = 0; y < dst.height; ++y)
                        {
                            const auto row = ids.begin() + (dst.y + y) * w + dst.x;
                            if (!std::equal(row, row + dst.width, ids.begin() + (src.y + y) * w + src.x))
                            {
                                return false;
                            }
                        }
                        return true;
                    });
                    unique += !covered;
                }
                minimum = std::min(minimum, unique * a * b);
            }
        }
        const auto at = [&](size_t i)
        {
            return ids.at(i);
        };
        const AvifMaterialLayout layout{true, true, at, std::set<int64_t>(ids.begin(), ids.end()).size()};
        const auto grid = planAvif({int(w * 64), int(h * 64)}, {64, 64}, options, "stream", 8, 512ULL << 20, layout);
        CHECK(grid.equivalentMaterials == minimum);
        CHECK(grid.count() <= options.maxBlocks);
        CHECK_FALSE(grid.exactSearch);
    }
}

TEST_CASE("AVIF edges can reference later full blocks and the corner can reference an edge")
{
    // 右上匹配下一行的完整块，右下只匹配右边块。底边第二块有不同的可见 ID。
    const std::array ids
    {
        1,  2,  3,  4,  5,
        6,  7,  8,  9, 10,
        5,  3,  1,  2, 11,
       10,  4,  6,  7, 12,
        3,  4,  3, 14, 11
    };
    const auto plan = planAvif({160, 160}, {32, 32}, {}, "stream", 8, 512ULL << 20, {true, true});
    const auto tasks = avifWriter::groupMaterials(plan, [&](size_t i) { return ids.at(i); }, nullptr);
    REQUIRE(tasks->encode == std::vector<unsigned>({0, 1, 3, 5, 7}));
    CHECK(tasks->nextBlock[3] == 2);
    CHECK(tasks->nextBlock[1] == 6);
    CHECK(tasks->nextBlock[5] == 8);
    CHECK(tasks->nextBlock[0] == 4);
}

TEST_CASE("AVIF search and writing share one full tile across all three cropped shapes")
{
    TempWorkspace workspace;
    const auto path = utf8(workspace.outputDir() / "edges.avif");
    const auto material = [](size_t i)
    {
        return int64_t(i % 5 % 2 + 2 * (i / 5 % 2));
    };
    cv::Mat tile(64, 64, CV_8UC3);
    cv::RNG(42).fill(tile, cv::RNG::UNIFORM, 0, 256);
    const auto render = [&](cv::Rect region, cv::Size, cv::Mat &rgb)
    {
        cv::copyMakeBorder(tile(cv::Rect({}, region.size())), rgb, 0, 64 - region.height, 0, 64 - region.width,
                           cv::BORDER_REPLICATE | cv::BORDER_ISOLATED);
    };
    for (bool lossless : {true, false})
    {
        AvifEncodingOptions options;
        options.lossless = lossless;
        options.speed = 9;
        const auto plan = planAvif({160, 160}, {32, 32}, options, "stream", 4, 512ULL << 20,
                                   {true, true, material, 4});
        REQUIRE(plan.equivalentMaterials == 4);
        CHECK_FALSE(plan.exactSearch);
        const auto stats = writeAvif(path, plan, options, 70, render, nullptr, material);
        CHECK(stats.actualEncodes == 1);
        CHECK(stats.materialReuseHits == 8);
        const auto image = openImageSource(path)->readRegion({0, 0, 160, 160});
        cv::Mat repeated;
        cv::repeat(image(cv::Rect(0, 0, 64, 64)), 3, 3, repeated);
        CHECK(cv::norm(image, repeated(cv::Rect(0, 0, 160, 160)), cv::NORM_INF) == 0);
    }
}

TEST_CASE("AVIF Grid verifies hash winners independently and revisits pruned candidates")
{
    AvifEncodingOptions options;
    options.maxBlocks = 6;
    // 仅构造前缀时把所有 ID 映射为同一个值，模拟大量碰撞；精确分组始终读真实布局。
    unsigned reads = 0;
    const auto at = [&](size_t i)
    {
        return ++reads <= 12 ? 0 : int(i % 6);
    };
    AvifMaterialLayout layout{true, true, at, 6};
    const auto grid = planAvif({384, 128}, {64, 64}, options, "stream", 8, 512ULL << 20, layout);
    REQUIRE(grid.exactSearch);
    CHECK(grid.equivalentMaterials == 6);
    CHECK(grid.materialsPerBlockY == 1);
    CHECK(grid.grouped != nullptr);

    std::atomic_bool canceled{false};
    RuntimeContext runtime(false, {}, [&](const ProgressSnapshot &progress)
    {
        if (progress.canCancelAvif())
        {
            canceled.store(true);
        }
    }, &canceled);
    layout.runtime = &runtime;
    CHECK_THROWS_WITH(planAvif({384, 128}, {64, 64}, options, "stream", 8, 512ULL << 20, layout), "task canceled");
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
    // 末格 ID 单独编码，保留对真实补边及相同码流去重的覆盖。
    const std::array material{1, 2, 1, 2, 2, 1, 3, 2, 1, 1, 4};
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
