#include "doctest.h"
#include "compute/cuda/CudaBackend.h"
#include "compute/cuda/TemplateFeatureSizes.h"
#include "core/features/FeatureUtils.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <stdexcept>
#include <vector>

using namespace mosaicraft;

TEST_CASE("CUDA scoring rejects an invalid library")
{
    mosaicraft::cuda::GpuLibrary library;
    double score = 123.0;
    int index = 0;
    CHECK_FALSE(mosaicraft::cuda::scoreBatch(1, nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, nullptr, &index, 1, library,
        nullptr, nullptr, nullptr, nullptr, nullptr, 0.0, &score));
    double scores[2] = {123.0, 456.0};
    mosaicraft::cuda::scoreIndices(0, 0, 0, nullptr, nullptr, 0, nullptr, library, nullptr, 2, 0, 0, 0, 0, 0, 0,
                                   scores);
    CHECK(scores[0] == std::numeric_limits<double>::max());
    CHECK(scores[1] == std::numeric_limits<double>::max());
}

TEST_CASE("CUDA resident scoring replays fixed features exactly across batch boundaries")
{
    using namespace mosaicraft::cuda;
    if (!isCudaAvailable())
    {
        return;
    }
    FeatureWorkspace features;
    FeaturePipelineConfig config;
    config.maxTiles = 1024;
    REQUIRE(features.preparePipeline(config));
    std::vector<double> lab(1024 * 3), edge(1024), l(1024), a(1024), b(1024), weight(1024, 0.2);
    std::vector<float> grid(1024 * 192), lbp(1024 * 256);
    std::vector<uint8_t> tiny(1024 * 256);
    std::vector<int> indices(1024 * 3);
    for (int count : {256, 257, 1024, 7})
    {
        features.beginBatch(count);
        for (int first = 0; first < count; first += 256)
        {
            const int rows = std::min(256, count - first);
            for (size_t i = 0; i < static_cast<size_t>(rows) * 180 * 320 * 3; ++i)
            {
                features.pipelineInput()[i] = static_cast<uint8_t>((i * 17 + i / 97 + first) % 256);
            }
            features.extract(first, rows, lab.data() + first * 3, grid.data() + first * 192,
                              tiny.data() + first * 256, edge.data() + first, lbp.data() + first * 256);
        }
        GpuLibrary library;
        struct Cleanup
        {
            GpuLibrary &library;
            ~Cleanup()
            {
                freeLibrary(library);
            }
        } cleanup{library};
        int use[] = {1, 2, 3, 4};
        uint8_t valid[] = {1, 0, 1, 1};
        REQUIRE(uploadLibrary(library, lab.data(), grid.data(), tiny.data(), edge.data(), lbp.data(), use, 4,
                              nullptr, valid, valid));
        for (int i = 0; i < count; ++i)
        {
            l[i] = lab[i * 3];
            a[i] = lab[i * 3 + 1];
            b[i] = lab[i * 3 + 2];
            indices[i * 3] = i % 4;
            indices[i * 3 + 1] = (i + 1) % 4;
            indices[i * 3 + 2] = -1;
        }
        std::vector<double> expected(count * 3), actual(count * 3);
        // 只提取一次：旧评分上传同一份张量，新评分引用原显存，必须逐位相同。
        REQUIRE(scoreBatch(count, l.data(), a.data(), b.data(), grid.data(), tiny.data(), edge.data(),
                            lbp.data(), indices.data(), 3, library, weight.data(), weight.data(), weight.data(),
                            weight.data(), weight.data(), 0.01, expected.data()));
        ScoreWorkspace scores;
        const auto view = features.deviceView(0, count);
        auto replay = [&](const DeviceFeatureView &input)
        {
            return scoreDeviceBatch(input, l.data(), a.data(), b.data(), edge.data(), indices.data(), 3, library,
                                     weight.data(), weight.data(), weight.data(), weight.data(), weight.data(),
                                     0.01, actual.data(), scores);
        };
        for (int rows : {1024, 256, 1})
        {
            const size_t bytes = rows * (9 * sizeof(double) + 3 * (sizeof(int) + sizeof(double)));
            REQUIRE(scores.preparePipeline(count, 3, bytes, features.residentBytes(),
                                            features.residentBytes() + bytes));
            REQUIRE(replay(view));
            CHECK(std::memcmp(actual.data(), expected.data(), expected.size() * sizeof(double)) == 0);
            CHECK(scores.pinnedBytes() <= bytes);
        }
        CHECK_FALSE(scores.preparePipeline(count, 3, 1, features.residentBytes()));
        REQUIRE(scores.preparePipeline(count, 3, 1024 * 108, features.residentBytes(), 256ULL * 1024 * 1024,
                                        PipelineFault::FreeMemoryAtScoreCapacity));
        REQUIRE(replay(view));
        CHECK(std::memcmp(actual.data(), expected.data(), expected.size() * sizeof(double)) == 0);
        REQUIRE(scores.preparePipeline(count, 3, 1024 * 108, features.residentBytes(), 256ULL * 1024 * 1024,
                                        PipelineFault::FreeMemoryBelowScoreCapacity));
        CHECK_FALSE(replay(view));
        for (auto fault : {PipelineFault::PinnedAllocation, PipelineFault::DeviceAllocation})
        {
            CHECK_FALSE(scores.preparePipeline(count, 3, 1024 * 108, features.residentBytes(),
                                                256ULL * 1024 * 1024, fault));
            CHECK(scores.pinnedBytes() == 0);
        }
        for (auto fault : {PipelineFault::AfterUpload, PipelineFault::BeforeWait})
        {
            REQUIRE(scores.preparePipeline(count, 3, 1024 * 108, features.residentBytes(),
                                            256ULL * 1024 * 1024, fault));
            CHECK_THROWS_AS(replay(view), std::runtime_error);
            scores.resetPipeline();
        }
        REQUIRE(scores.preparePipeline(count, 3, 1024 * 108, features.residentBytes()));
        const int tail = count - 3;
        REQUIRE(scoreDeviceBatch(features.deviceView(tail, 3), l.data() + tail, a.data() + tail,
                                  b.data() + tail, edge.data() + tail, indices.data() + tail * 3, 3, library,
                                  weight.data() + tail, weight.data() + tail, weight.data() + tail,
                                  weight.data() + tail, weight.data() + tail, 0.01, actual.data(), scores));
        CHECK(std::memcmp(actual.data(), expected.data() + tail * 3, 9 * sizeof(double)) == 0);
        CHECK_FALSE(scoreDeviceBatch(view, l.data(), a.data(), b.data(), edge.data(), indices.data(), 3, library,
                                    weight.data(), weight.data(), weight.data(), weight.data(), weight.data(),
                                    0.01, actual.data(), scores, nullptr, features.residentBytes()));
        auto invalid = view;
        invalid.count = count + 1;
        CHECK_FALSE(replay(invalid));
        invalid = view;
        invalid.first = -1;
        CHECK_FALSE(replay(invalid));
        features.beginBatch(1);
        CHECK_FALSE(replay(view));
        if (count == 7)
        {
            features.resetPipeline();
            CHECK(view.state.expired());
            CHECK_FALSE(replay(view));
        }
    }
}

TEST_CASE("CUDA reuses feature workspace and scoring batches preserve scores")
{
    using namespace mosaicraft::cuda;
    if (!isCudaAvailable())
    {
        return;
    }
    constexpr int count = 5, candidates = 2;
    std::vector<uint8_t> images(count * 180 * 320 * 3);
    for (size_t i = 0; i < images.size(); ++i)
    {
        images[i] = static_cast<uint8_t>((i * 17 + i / 97) % 256);
    }
    std::vector<double> lab(count * 3), edge(count);
    std::vector<float> grid(count * 192), lbp(count * 256);
    std::vector<uint8_t> tiny(count * 256);
    FeatureWorkspace workspace;
    REQUIRE(extractFeaturesRaw(images.data(), count, 180, 320, lab.data(), grid.data(), tiny.data(),
        edge.data(), lbp.data(), &workspace) == 0);
    const auto originalGrid = grid;
    const auto originalLbp = lbp;
    const auto originalTiny = tiny;
    for (int i = 0; i < count; ++i)
    {
        cv::Mat image(320, 180, CV_8UC3, images.data() + static_cast<size_t>(i) * 180 * 320 * 3);
        cv::Mat gray;
        cv::cvtColor(image, gray, cv::COLOR_BGR2GRAY);
        CHECK(edge[i] == mosaicraft::computeEdgeDensityFromGray(gray));
    }
    REQUIRE(extractFeaturesRaw(images.data(), 1, 180, 320, lab.data(), grid.data(), tiny.data(),
        edge.data(), lbp.data(), &workspace) == 0);
    // 原内核的浮点原子累加顺序不固定，工作区复用不能要求逐位一致。
    float maximumGridError = 0;
    for (size_t i = 0; i < grid.size(); ++i)
    {
        maximumGridError = std::max(maximumGridError, std::abs(grid[i] - originalGrid[i]));
    }
    CHECK(maximumGridError < 0.001f);
    CHECK(lbp == originalLbp);
    CHECK(tiny == originalTiny);
    GpuLibrary library;
    struct Cleanup
    {
        GpuLibrary& library;
        ~Cleanup()
        {
            freeLibrary(library);
        }
    } cleanup{library};
    int use[count] = {1, 2, 3, 4, 5};
    REQUIRE(uploadLibrary(library, lab.data(), grid.data(), tiny.data(), edge.data(), lbp.data(), use, count));
    double l[count], a[count], b[count], weights[count];
    int indices[count * candidates];
    for (int i = 0; i < count; ++i)
    {
        l[i] = lab[i * 3];
        a[i] = lab[i * 3 + 1];
        b[i] = lab[i * 3 + 2];
        weights[i] = 0.2;
        indices[i * 2] = i;
        indices[i * 2 + 1] = i == 4 ? -1 : (i + 1) % count;
    }
    std::vector<double> full(count * candidates), batched(count * candidates);
    ScoreWorkspace scoreWorkspace;
    auto score = [&](std::vector<double> &output, size_t budget)
    {
        return scoreBatch(count, l, a, b, grid.data(), tiny.data(), edge.data(), lbp.data(), indices, candidates,
                          library, weights, weights, weights, weights, weights, 0.01, output.data(), nullptr, budget,
                          &scoreWorkspace);
    };
    REQUIRE(score(full, 256 * 1024 * 1024));
    CHECK(full[0] == doctest::Approx(0.01));
    REQUIRE(score(batched, 2144 * 2)); // 两块一批，并覆盖最后不足一批的情况。
    CHECK(full == batched);
    CHECK_FALSE(score(batched, 1));
    // 缺失特征应各贡献距离 1，而不是把零向量作为真实特征评分。
    freeLibrary(library);
    uint8_t valid[count] = {0, 1, 1, 1, 1};
    REQUIRE(uploadLibrary(library, lab.data(), grid.data(), tiny.data(), edge.data(), lbp.data(), use, count,
                          nullptr, valid, valid));
    REQUIRE(score(batched, 256 * 1024 * 1024));
    CHECK(batched[0] == doctest::Approx(0.41));
}
