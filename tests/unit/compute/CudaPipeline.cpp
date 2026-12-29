#include "doctest.h"
#include "compute/cuda/CudaBackend.h"
#include "compute/cuda/TemplateFeatureSizes.h"
#include "core/features/FeatureUtils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <stdexcept>
#include <vector>

using namespace mosaicraft;

TEST_CASE("CUDA pipeline preserves features and drains failed work")
{
    using namespace mosaicraft::cuda;
    if (!isCudaAvailable())
    {
        return;
    }
    for (const auto &size : templateFeatureSizes)
    {
        CAPTURE(size.width);
        CAPTURE(size.height);
        FeatureWorkspace legacy, pipeline;
        FeaturePipelineConfig config;
        config.maxTiles = 3;
        config.width = size.width;
        config.height = size.height;
        const size_t bytes = static_cast<size_t>(size.width) * size.height * 3 * config.maxTiles;
        std::vector<uint8_t> images(bytes), tiny(3 * 256), expectedTiny(3 * 256);
        for (size_t i = 0; i < bytes; ++i)
        {
            images[i] = static_cast<uint8_t>((i * 17 + i / 97) % 256);
        }
        const bool wide = size.width == 1024;
        if (wide)
        {
            // 白图的每个 Grid 单元都应为白色；只处理首组列时两条路径仍可能一致。
            std::fill_n(images.begin(), bytes / config.maxTiles, uint8_t{255});
        }
        std::vector<double> lab(9), expectedLab(9), edge(3), expectedEdge(3);
        std::vector<float> grid(3 * 192), expectedGrid(3 * 192), lbp(3 * 256), expectedLbp(3 * 256);
        REQUIRE(extractFeaturesRaw(images.data(), 3, size.width, size.height, expectedLab.data(),
                                   expectedGrid.data(), expectedTiny.data(), expectedEdge.data(),
                                   expectedLbp.data(), &legacy) == 0);
        GpuTimings timings;
        REQUIRE(pipeline.preparePipeline(config, &timings));
        CHECK(pipeline.pinnedBytes() == bytes + 3 * 2072);
        auto *input = pipeline.pipelineInput();
        std::copy(images.begin(), images.end(), input);
        pipeline.beginBatch(3);
        pipeline.extract(0, 3, lab.data(), grid.data(), tiny.data(), edge.data(), lbp.data(), &timings);
        CHECK(tiny == expectedTiny);
        CHECK(lbp == expectedLbp);
        CHECK(edge == expectedEdge);
        for (size_t i = 0; i < lab.size(); ++i)
        {
            CHECK(std::abs(lab[i] - expectedLab[i]) < 0.001);
        }
        for (size_t i = 0; i < grid.size(); ++i)
        {
            CHECK(std::abs(grid[i] - expectedGrid[i]) < 0.001f);
        }
        if (wide)
        {
            for (int cell = 0; cell < 64; ++cell)
            {
                CHECK(grid[cell * 3] == doctest::Approx(255.0).epsilon(0.00001));
            }
        }
        CHECK(timings.uploadBytes == bytes);
        CHECK(timings.downloadBytes == 3 * 2072);
        CHECK(timings.eventComputeMs > 0);
        pipeline.beginBatch(1);
        pipeline.extract(0, 1, lab.data(), grid.data(), tiny.data(), edge.data(), lbp.data());
        CHECK(pipeline.pipelineInput() == input);
        CHECK_THROWS_AS(pipeline.extract(0, 1, lab.data(), grid.data(), tiny.data(), edge.data(), lbp.data()),
                        std::invalid_argument);
        if (size.width == 180 && size.height == 320)
        {
            config.orderedGrid = true;
            REQUIRE(pipeline.preparePipeline(config));
            std::copy(images.begin(), images.end(), pipeline.pipelineInput());
            pipeline.beginBatch(3);
            pipeline.extract(0, 3, lab.data(), grid.data(), tiny.data(), edge.data(), lbp.data());
            const auto orderedGrid = grid;
            const auto orderedLab = lab;
            pipeline.beginBatch(3);
            pipeline.extract(0, 3, lab.data(), grid.data(), tiny.data(), edge.data(), lbp.data());
            CHECK(grid == orderedGrid);
            CHECK(lab == orderedLab);
            CHECK(edge == expectedEdge);
            CHECK(lbp == expectedLbp);
            CHECK(tiny == expectedTiny);
            for (size_t i = 0; i < grid.size(); ++i)
            {
                CHECK(std::abs(grid[i] - expectedGrid[i]) < 0.001f);
            }
            config.orderedGrid = false;
        }
        config.hostBudget = bytes;
        CHECK_FALSE(pipeline.preparePipeline(config));
        CHECK(pipeline.pinnedBytes() == 0);
        config.hostBudget = 256ULL * 1024 * 1024;
        config.downloadTiny = false;
        config.downloadLbp = false;
        REQUIRE(pipeline.preparePipeline(config));
        std::copy(images.begin(), images.end(), pipeline.pipelineInput());
        pipeline.beginBatch(3);
        // 普通模式只下载 LAB/Grid；CPU Canny 和驻留的 Tiny/LBP 仍照常计算。
        std::fill(tiny.begin(), tiny.end(), 77);
        std::fill(lbp.begin(), lbp.end(), -1.0f);
        pipeline.extract(0, 3, lab.data(), grid.data(), tiny.data(), edge.data(), lbp.data());
        CHECK(std::all_of(tiny.begin(), tiny.end(), [](uint8_t v)
                         {
                             return v == 77;
                         }));
        CHECK(std::all_of(lbp.begin(), lbp.end(), [](float v)
                         {
                             return v == -1.0f;
                         }));
        CHECK(edge == expectedEdge);
        CHECK(pipeline.pinnedBytes() == bytes + 3 * (24 + 768));
        config.downloadTiny = config.downloadLbp = true;
        for (auto fault : {PipelineFault::PinnedAllocation, PipelineFault::DeviceAllocation})
        {
            config.testFault = fault;
            CHECK_FALSE(pipeline.preparePipeline(config));
            CHECK(pipeline.pipelineInput() == nullptr);
            CHECK(pipeline.residentBytes() == 0);
            REQUIRE(extractFeaturesRaw(images.data(), 1, size.width, size.height, lab.data(), grid.data(),
                                       tiny.data(), edge.data(), lbp.data(), &pipeline) == 0);
            CHECK(edge[0] == expectedEdge[0]);
        }
        for (auto fault : {PipelineFault::AfterUpload, PipelineFault::CpuTask, PipelineFault::BeforeWait})
        {
            config.testFault = fault;
            REQUIRE(pipeline.preparePipeline(config));
            std::copy(images.begin(), images.end(), pipeline.pipelineInput());
            pipeline.beginBatch(3);
            CHECK_THROWS_AS(pipeline.extract(0, 3, lab.data(), grid.data(), tiny.data(), edge.data(), lbp.data()),
                            std::runtime_error);
            CHECK_THROWS_AS(pipeline.deviceView(0, 3), std::invalid_argument);
            pipeline.resetPipeline();
        }
    }
}

TEST_CASE("CUDA compact target honors stride, tile boundaries and one-row budgets")
{
    using namespace mosaicraft::cuda;
    if (!isCudaAvailable())
    {
        return;
    }
    cv::Mat parent(32, 24, CV_8UC3);
    const auto roi = parent(cv::Rect(2, 0, 18, 32));
    FeaturePipelineConfig cfg;
    cfg.maxTiles = 2;
    cfg.cols = roi.cols;
    cfg.rows = roi.rows;
    cfg.target = roi.data;
    cfg.targetStep = roi.step;
    cfg.tileW = 9;
    cfg.tileH = 16;
    // 输入暂存、常驻特征和单条带恰好装下；第二次调用必须切换条带。
    cfg.deviceBudget = 2 * (180 * 320 * 3 + 448 * sizeof(float) + 256 + 6 * sizeof(double)) + 18 * 16 * 3;
    FeatureWorkspace pipeline;
    GpuTimings timings;
    REQUIRE(pipeline.preparePipeline(cfg, &timings));
    CHECK(pipeline.pieceSize(1, 2) == 1);
    for (int i = 0; i < 4; ++i)
    {
        roi(cv::Rect(i % 2 * 9, i / 2 * 16, 9, 16)).setTo(cv::Scalar::all(i * 40));
    }
    for (int i = 0; i < 4; ++i)
    {
        std::fill_n(pipeline.pipelineInput(), 180 * 320 * 3, static_cast<uint8_t>(i * 40));
        std::array<uint8_t, 256> tiny;
        std::array<float, 192> grid;
        std::array<float, 256> lbp;
        double lab[3], edge;
        pipeline.beginBatch(1, i);
        pipeline.extract(0, 1, lab, grid.data(), tiny.data(), &edge, lbp.data(), &timings);
        CHECK(std::all_of(tiny.begin(), tiny.end(), [i](int v) { return std::abs(v - i * 40) <= 1; }));
        CHECK(edge == 0);
    }
    CHECK(timings.uploadBytes == 18 * 32 * 3);
}

TEST_CASE("CUDA device Canny returns CPU edge counts without host-side tile images")
{
    using namespace mosaicraft::cuda;
    if (!isCudaAvailable())
    {
        return;
    }
    cv::Mat parent(320, 545, CV_8UC3);
    auto roi = parent(cv::Rect(1, 0, 540, 320));
    roi.setTo(cv::Scalar::all(61));
    auto pattern = roi(cv::Rect(180, 0, 180, 320));
    cv::RNG(42).fill(pattern, cv::RNG::UNIFORM, 0, 256);
    cv::line(roi, {370, 2}, {537, 315}, cv::Scalar(12, 150, 230), 4);
    FeaturePipelineConfig cfg;
    cfg.maxTiles = 3;
    cfg.tileW = cfg.width;
    cfg.tileH = cfg.height;
    cfg.cols = roi.cols;
    cfg.rows = roi.rows;
    cfg.target = roi.data;
    cfg.targetStep = roi.step;
    cfg.deviceCanny = true;
    cfg.downloadTiny = cfg.downloadLbp = false;
    FeatureWorkspace pipeline;
    REQUIRE(pipeline.preparePipeline(cfg));
    REQUIRE_FALSE(pipeline.needsHostPixels());
    CHECK(pipeline.pipelineInput() == nullptr);
    pipeline.beginBatch(3, 0);
    double lab[9], edge[3];
    std::array<float, 3 * 192> grid;
    GpuTimings timings;
    pipeline.extract(0, 3, lab, grid.data(), nullptr, edge, nullptr, &timings);
    for (int i = 0; i < 3; ++i)
    {
        CHECK(edge[i] == mosaicraft::computeEdgeDensity(roi(cv::Rect(i * 180, 0, 180, 320))));
    }
    CHECK(timings.downloadBytes == 3 * (4 * sizeof(double) + 192 * sizeof(float)));
    CHECK_THROWS_AS(pipeline.beginBatch(1, 3), std::invalid_argument);
    for (auto fault : {PipelineFault::AfterUpload, PipelineFault::BeforeWait})
    {
        cfg.testFault = fault;
        REQUIRE(pipeline.preparePipeline(cfg));
        REQUIRE_FALSE(pipeline.needsHostPixels());
        pipeline.beginBatch(3);
        CHECK_THROWS_AS(pipeline.extract(0, 3, lab, grid.data(), nullptr, edge, nullptr), std::runtime_error);
        CHECK_THROWS_AS(pipeline.deviceView(0, 1), std::invalid_argument);
    }
}
