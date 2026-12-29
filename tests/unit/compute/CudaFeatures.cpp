#include "doctest.h"
#include "compute/cuda/CudaBackend.h"
#include "compute/cuda/features/CompatibleFeatures.h"
#include "core/features/FeatureExtractor.h"
#include "core/features/FeatureUtils.h"
#include "core/runtime/WorkerPool.h"

#include <algorithm>
#include <cstddef>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <stdexcept>
#include <vector>

using namespace mosaicraft;

TEST_CASE("dynamic CUDA features exactly reproduce CPU integers statistics and strided inputs")
{
    using namespace mosaicraft::cuda;
    CHECK(compatibleLbpCount((1u << 24) - 1) == 16777215.0f);
    CHECK(compatibleLbpCount((1u << 24) + 1) == 16777216.0f);
    CHECK(compatibleLbpCount(67108864) == 16777216.0f);
    if (!isCudaAvailable())
    {
        return;
    }
    WorkerPool workers(3);
    CompatibleFeatureWorkspace workspace;
    for (auto size : {cv::Size(1, 1), cv::Size(7, 9), cv::Size(8, 8), cv::Size(9, 17), cv::Size(16, 16),
                      cv::Size(72, 128), cv::Size(255, 257), cv::Size(256, 256), cv::Size(512, 512),
                      cv::Size(1537, 97), cv::Size(8192, 1), cv::Size(1, 8192)})
    {
        CAPTURE(size.width);
        CAPTURE(size.height);
        cv::Mat storage(size.height + 2, size.width + 3, CV_8UC3);
        cv::RNG random(134);
        random.fill(storage, cv::RNG::UNIFORM, 0, 256);
        auto image = storage(cv::Rect(1, 1, size.width, size.height));
        REQUIRE(workspace.prepare(size.width, size.height, 3, 64ULL * 1024 * 1024, true));
        std::vector<ImageRecord> records(3);
        std::vector<CompatibleFeature> features;
        CompatibleTimings timings;
        workspace.extract({image, image, image}, features, workers, {&records[0], &records[1], &records[2]}, &timings);
        REQUIRE(features.size() == 3);
        ImageRecord expected;
        FeatureExtractor().compute(image, expected);
        const auto tiny = computeTinyImage(image);
        const auto hist = computeLBPHistogram(image);
        for (size_t i = 0; i < features.size(); ++i)
        {
            CHECK(features[i].lab[0] == expected.avgL);
            CHECK(features[i].lab[1] == expected.avgA);
            CHECK(features[i].lab[2] == expected.avgB);
            CHECK(std::equal(features[i].grid.begin(), features[i].grid.end(), expected.gridLab.begin()));
            CHECK(std::equal(features[i].tiny.begin(), features[i].tiny.end(), tiny.begin()));
            CHECK(std::equal(features[i].lbp.begin(), features[i].lbp.end(), hist.begin()));
            CHECK(features[i].edge == expected.edgeDensity);
            CHECK(records[i].meanBrightness == expected.meanBrightness);
            CHECK(records[i].stdBrightness == expected.stdBrightness);
            CHECK(records[i].contrast == expected.contrast);
            CHECK(records[i].saturation == expected.saturation);
            CHECK(records[i].colorVariance == expected.colorVariance);
        }
        CHECK(timings.images == 3);
        CHECK(timings.gpu.eventComputeMs > 0);
        CHECK(timings.gpu.uploadBytes == static_cast<size_t>(size.area()) * 12);
        const auto before = features[0];
        workspace.extract({image}, features, workers);
        CHECK(features.size() == 1);
        CHECK(features[0].grid == before.grid);
        CHECK(features[0].lbp == before.lbp);
        CHECK(features[0].edge == before.edge);
        CHECK_THROWS_AS(workspace.extract({cv::Mat()}, features, workers), std::invalid_argument);
    }
    // A strided, asymmetric target; only one complete tile row fits alongside the OpenCV LUT.
    cv::Mat parent(34, 21, CV_8UC3);
    cv::RNG(71).fill(parent, cv::RNG::UNIFORM, 0, 256);
    const cv::Mat target = parent(cv::Rect(1, 1, 18, 32));
    const size_t oneStripe = 18 * 16 * 3, table = 3 * (1u << 24);
    REQUIRE(workspace.prepare(91, 163, 4, 16u << 20));
    CHECK_FALSE(workspace.prepareTarget(target, 9, 16, 1u << 20, table + oneStripe - 1));
    CompatibleTimings transfer;
    REQUIRE(workspace.prepareTarget(target, 9, 16, 1u << 20, table + oneStripe, &transfer));
    CHECK(workspace.targetBatchRows(1, 3) == 1);
    CompatibleFeatureWorkspace control;
    REQUIRE(control.prepare(91, 163, 2, 16u << 20));
    for (int y = 0; y < 2; ++y)
    {
        std::vector<cv::Mat> resized(2);
        for (int x = 0; x < 2; ++x)
        {
            cv::resize(target(cv::Rect(x * 9, y * 16, 9, 16)), resized[x], cv::Size(91, 163));
        }
        std::vector<CompatibleFeature> actual, expected;
        workspace.extract(resized, actual, workers, {}, &transfer, y * 2);
        control.extract(resized, expected, workers);
        for (size_t i = 0; i < expected.size(); ++i)
        {
            CHECK(actual[i].lab == expected[i].lab);
            CHECK(actual[i].grid == expected[i].grid);
            CHECK(actual[i].lbp == expected[i].lbp);
            CHECK(actual[i].tiny == expected[i].tiny);
            CHECK(actual[i].edge == expected[i].edge);
        }
    }
    CHECK(transfer.gpu.uploadBytes == table + 2 * oneStripe);
    // 同时越过 LAB uint32 总和与 LBP float += 1 的 2^24 边界。
    cv::Mat large(2060, 8192, CV_8UC3, cv::Scalar(255, 255, 255));
    cv::RNG random(42);
    auto corner = large(cv::Rect(0, 0, 128, 128));
    random.fill(corner, cv::RNG::UNIFORM, 0, 256);
    REQUIRE(workspace.prepare(large.cols, large.rows, 1, 256ULL * 1024 * 1024));
    std::vector<CompatibleFeature> features;
    workspace.extract({large}, features, workers);
    cv::Mat lab;
    cv::cvtColor(large, lab, cv::COLOR_BGR2Lab);
    CHECK(features[0].lab[0] == cv::mean(lab)[0]);
    const auto hist = computeLBPHistogram(large);
    CHECK(std::equal(features[0].lbp.begin(), features[0].lbp.end(), hist.begin()));
}

TEST_CASE("dynamic CUDA budgets and faults never publish partial features")
{
    using namespace mosaicraft::cuda;
    if (!isCudaAvailable())
    {
        return;
    }
    CompatibleFeatureWorkspace workspace;
    REQUIRE(workspace.prepare(256, 256, 256, 64ULL * 1024 * 1024, true));
    CHECK(workspace.capacity() > 1);
    CHECK(workspace.capacity() < 256);
    CHECK(workspace.hostBytes() <= 64ULL * 1024 * 1024);
    CHECK(workspace.deviceBytes() <= 256ULL * 1024 * 1024);
    CHECK_FALSE(workspace.prepare(8192, 8192, 1, 64ULL * 1024 * 1024));
    CHECK_FALSE(workspace.prepare(32, 32, 1, 1));
    CHECK(workspace.capacity() == 0);
    CHECK_THROWS_AS(workspace.prepare(8193, 1, 1, 1), std::invalid_argument);
    for (auto fault : {PipelineFault::PinnedAllocation, PipelineFault::DeviceAllocation})
    {
        CHECK_FALSE(workspace.prepare(32, 32, 1, 1024 * 1024, false, 1024 * 1024, fault));
        CHECK(workspace.hostBytes() == 0);
        CHECK(workspace.deviceBytes() == 0);
    }
    WorkerPool workers(2);
    cv::Mat image(32, 32, CV_8UC3, cv::Scalar(25, 60, 128));
    std::vector<CompatibleFeature> features;
    for (auto fault : {PipelineFault::AfterUpload, PipelineFault::CpuTask, PipelineFault::BeforeWait})
    {
        REQUIRE(workspace.prepare(32, 32, 1, 1024 * 1024, false, 1024 * 1024, fault));
        CHECK_THROWS_AS(workspace.extract({image}, features, workers), std::runtime_error);
        CHECK(features.empty());
    }
    REQUIRE(workspace.prepare(32, 32, 1, 1024 * 1024));
    workspace.extract({image}, features, workers);
    CHECK(features.size() == 1);
    const auto reference = features.front();
    REQUIRE(workspace.prepare(32, 32, 256, 64ULL * 1024 * 1024));
    REQUIRE(workspace.capacity() == 256);
    for (size_t count : {size_t(256), size_t(1), size_t(7)})
    {
        workspace.extract(std::vector<cv::Mat>(count, image), features, workers);
        REQUIRE(features.size() == count);
        for (const auto &feature : features)
        {
            CHECK(feature.lab == reference.lab);
            CHECK(feature.grid == reference.grid);
            CHECK(feature.lbp == reference.lbp);
        }
    }
    CHECK_THROWS_AS(workspace.extract(std::vector<cv::Mat>(257, image), features, workers), std::invalid_argument);
}
