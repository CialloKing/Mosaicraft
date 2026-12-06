#if MOSAICRAFT_SMART_CROP_CUDA
#include "core/SmartCropCudaRecovery.h"
#endif
#include "../core/FeatureIndex.h"
#include "../compute/CudaBackend.h"
#include "../compute/CompatibleFeatures.h"
#include "../compute/TemplateFeatureSizes.h"
#include "../core/FeatureExtractor.h"
// ============================================================
// Mosaicraft 核心单元测试 (doctest)
// 跨平台：Windows / Linux / macOS
// 构建与运行步骤见 README 的安装与构建章节。
// ============================================================

#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest.h"

#include "../core/ApiHandlers.h"
#include "../core/ApiJson.h"
#include "../core/ApiMetadata.h"
#include "../core/ApiRequestParser.h"
#include "../core/BrightnessAdjustment.h"
#include "../core/ColorOrder.h"
#include "../core/ExecutablePath.h"
#include "../core/FeatureUtils.h"
#include "../core/TileFeatures.h"
#include "../core/JobManager.h"
#include "../core/LibraryPaths.h"
#include "../core/NeighborhoodState.h"
#include "../core/MosaicSelection.h"
#include "../core/MosaicCudaTarget.h"
#include "../cmake/ports/opencv5/cutlass_crop_precision.hpp"
#include "../core/OutputPlan.h"
#include "../core/RequestValidation.h"
#include "../core/SelectionPolicy.h"
#include "../core/Version.h"
#include "../third_party/miniz/miniz.h"
#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <opencv2/imgproc.hpp>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

TEST_CASE("CUDA target Canny respects template and workload boundaries")
{
    mosaicraft::MosaicEngine::Config config;
    config.outputMode = mosaicraft::OutputMode::Image;
    config.tileW = 9;
    config.tileH = 16;
    using mosaicraft::detail::useDeviceTargetCanny;
    CHECK_FALSE(useDeviceTargetCanny(config, 180, 320, 14399, ""));
    CHECK(useDeviceTargetCanny(config, 180, 320, 14400, ""));
    CHECK_FALSE(useDeviceTargetCanny(config, 180, 320, 57600, "legacy"));
    CHECK_FALSE(useDeviceTargetCanny(config, 270, 480, 57600, ""));
    CHECK(useDeviceTargetCanny(config, 270, 480, 57600, "templates"));
    config.adaptiveWeights = true;
    CHECK_FALSE(useDeviceTargetCanny(config, 180, 320, 14400, ""));
}

TEST_CASE("CUDA crop precision is opt-in and matches the active device")
{
    using mosaicraft::crop::ConvPrecision;
    using mosaicraft::crop::devicePrecision;
    using mosaicraft::crop::parsePrecision;
    CHECK(parsePrecision("") == ConvPrecision::Fp32);
    CHECK(parsePrecision("unknown") == ConvPrecision::Fp32);
    CHECK(parsePrecision("fp16") == ConvPrecision::Fp16);
    CHECK(parsePrecision("tf32") == ConvPrecision::Tf32);
    CHECK(devicePrecision(ConvPrecision::Fp16, 7, 5, "NVIDIA GeForce RTX 2060") == ConvPrecision::Fp16);
    CHECK(devicePrecision(ConvPrecision::Fp16, 7, 5, "NVIDIA GeForce GTX 1660 Ti") == ConvPrecision::Fp32);
    CHECK(devicePrecision(ConvPrecision::Fp16, 8, 6, "NVIDIA GeForce RTX 3060") == ConvPrecision::Fp16);
    CHECK(devicePrecision(ConvPrecision::Tf32, 7, 5, "NVIDIA GeForce RTX 2060") == ConvPrecision::Fp32);
    for (const auto major : {8, 9, 10, 12})
    {
        CHECK(devicePrecision(ConvPrecision::Fp16, major, 0, "") == ConvPrecision::Fp16);
        CHECK(devicePrecision(ConvPrecision::Tf32, major, 0, "") == ConvPrecision::Tf32);
    }
    CHECK(devicePrecision(ConvPrecision::Fp32, 12, 0, "NVIDIA GeForce RTX 5090") == ConvPrecision::Fp32);
}

int main(int argc, char** argv)
{
    const char* required = std::getenv("MOSAICRAFT_REQUIRE_CUDA");
    const bool probe = argc == 2 && std::string(argv[1]) == "--require-cuda";
    if (probe || (required != nullptr && std::string(required) == "1"))
    {
        const auto status = mosaicraft::cuda::queryCudaAvailability();
        if (!status.available)
        {
            std::cerr << "GPU validation requires an available CUDA device: " << status.reason << std::endl;
            return 1;
        }
        if (probe)
        {
            std::cout << "GPU validation passed\nGpuValidationDevice: " << status.deviceName
                      << "\nGpuValidationComputeCapability: sm_" << status.major << status.minor
                      << "\nGpuValidationDriver: " << status.driverVersion
                      << "\nGpuValidationRuntime: " << status.runtimeVersion << std::endl;
            return 0;
        }
    }
    return doctest::Context(argc, argv).run();
}

TEST_CASE("job session history is bounded without removing queued jobs")
{
    using namespace mosaicraft;
    JobManager jobs(false), another(false);
    CHECK(jobs.sessionId() != another.sessionId());
    const auto queued = jobs.submitMosaic(MosaicRequest{});
    CHECK(apiGetJob(queued, jobs).body["job"]["diagnostic"].is_null());
    std::string first;
    for (int i = 0; i < 53; ++i)
    {
        const auto id = jobs.submitMosaic(MosaicRequest{});
        if (i == 0)
        {
            first = id;
        }
        JobSnapshot canceled;
        REQUIRE(jobs.cancelQueuedJob(id, canceled));
    }
    JobSnapshot snapshot;
    CHECK(jobs.getJob(queued, snapshot));
    CHECK_FALSE(jobs.getJob(first, snapshot));
    CHECK(jobs.listJobs().size() == 51);
    auto request = apiJobRequest(ApiOperation::GetJobEvents, queued);
    request.query["limit"] = "-1";
    const auto response = handleApiRequest(request, jobs);
    CHECK(response.status == 400);
    CHECK(response.body["diagnostic"]["field"] == "limit");
}

TEST_CASE("automatic preview cache uses the largest affordable tier")
{
    using namespace mosaicraft;
    constexpr size_t MiB = PreviewCachePolicy::MiB;
    constexpr size_t reserved = (256 + 512) * MiB;
    const auto full = PreviewCachePolicy::select(reserved + 1664 * MiB, 256 * MiB, true);
    CHECK(full.tier == PreviewCachePolicy::Tier::Full);
    CHECK(full.limits[0] == 1024 * MiB);
    CHECK(full.limits[1] == 256 * MiB);
    CHECK(full.limits[2] == 384 * MiB);
    CHECK(full.totalLimit == 1664 * MiB);
    CHECK(PreviewCachePolicy::select(reserved + 1664 * MiB - 1, 256 * MiB, true).totalLimit == 832 * MiB);
    CHECK(PreviewCachePolicy::select(reserved + 832 * MiB - 1, 256 * MiB, true).totalLimit == 448 * MiB);
    CHECK(PreviewCachePolicy::select(reserved + 448 * MiB - 1, 256 * MiB, true).totalLimit == 256 * MiB);
    CHECK(PreviewCachePolicy::select(reserved + 1664 * MiB, 256 * MiB, false).totalLimit == 256 * MiB);
    CHECK(PreviewCachePolicy::select(reserved + 32 * MiB, 256 * MiB, true).totalLimit == 32 * MiB);
}

TEST_CASE("preview cache budgets include live owners and return failed reservations")
{
    using namespace mosaicraft;
    constexpr size_t MiB = PreviewCachePolicy::MiB;
    const auto standard = PreviewCachePolicy::select(0, 256 * MiB, true);
    const auto disabled = PreviewCachePolicy::select(768 * MiB, 256 * MiB, true);
    const auto full = PreviewCachePolicy::select((768 + 448) * MiB, 256 * MiB, true);
    CHECK(standard.tier == PreviewCachePolicy::Tier::Standard);
    CHECK(disabled.tier == PreviewCachePolicy::Tier::Disabled);
    CHECK(full.tier == PreviewCachePolicy::Tier::Full);
    CHECK(full.totalLimit == 448 * MiB);
    const auto before = PreviewCacheReservation::totalBytes();
    PreviewCacheMiss miss{};
    {
        auto old = std::make_shared<PreviewCacheReservation>(PreviewCacheKind::Scores);
        CHECK_FALSE(old->grow(140 * MiB, standard, miss));
        CHECK(miss == PreviewCacheMiss::Size);
        CHECK_FALSE(old->grow(MiB, disabled, miss));
        CHECK(miss == PreviewCacheMiss::Memory);
        REQUIRE(old->grow(140 * MiB, full, miss));
        auto pinned = old;
        old.reset();
        PreviewCacheReservation next(PreviewCacheKind::Scores);
        CHECK_FALSE(next.grow(140 * MiB, full, miss));
        CHECK(miss == PreviewCacheMiss::ProcessBudget);
        CHECK(PreviewCacheReservation::totalBytes() == before + 140 * MiB);
        pinned.reset();
        REQUIRE(next.grow(140 * MiB, full, miss));
        auto rows = PreviewCacheRows<int>::create(1024, PreviewCacheKind::Candidates, full, miss);
        REQUIRE(rows);
        CHECK(PreviewCacheReservation::totalBytes() == before + next.bytes() + rows->storage.bytes());
    }
    CHECK(PreviewCacheReservation::totalBytes() == before);
}

TEST_CASE("preview snapshots expose queued progress")
{
    using namespace mosaicraft;
    JobManager jobs(false);
    const auto id = jobs.submitPreview(MosaicRequest{}, 42);
    PreviewSnapshot snapshot;
    REQUIRE(jobs.getPreview(id, snapshot));
    CHECK(snapshot.state == JobState::Queued);
    CHECK(snapshot.progress.stage == "queued");
    const auto response = handleApiRequest(apiJobRequest(ApiOperation::GetPreview, id), jobs);
    CHECK(response.status == 200);
    CHECK(response.body["preview"]["state"] == "queued");
    CHECK(response.body["preview"]["progress"]["stage"] == "queued");
    CHECK(response.body["preview"]["progress"]["activities"].is_array());
    CHECK(response.body["preview"]["runtime"]["featureBackend"] == "");
    CHECK(response.body["preview"]["runtime"]["scoreBackend"] == "");
    CHECK(response.body["preview"]["runtime"]["device"] == "");
    CHECK(response.body["preview"]["runtime"]["scoreMode"] == "");
}

TEST_CASE("preview polling preserves completed failure diagnostics")
{
    using namespace mosaicraft;
    JobManager jobs(true, false);
    MosaicRequest request;
    request.config.outputMode = OutputMode::Html;
    const auto id = jobs.submitPreview(request, 42, std::make_shared<MosaicSelection>());
    PreviewSnapshot snapshot;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do
    {
        REQUIRE(jobs.getPreview(id, snapshot));
        if (snapshot.state == JobState::Failed)
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < deadline);
    REQUIRE(snapshot.state == JobState::Failed);
    CHECK(snapshot.result.runtime.diagnostic.code == "sample_unavailable");
    const auto response = handleApiRequest(apiJobRequest(ApiOperation::GetPreview, id), jobs);
    CHECK(response.body["preview"]["result"]["diagnostic"]["code"] == "sample_unavailable");
}

TEST_CASE("output format priority retains request intent and filenames")
{
    using namespace mosaicraft;
    struct Case
    {
        const char *input, *output, *explicitFormat, *format, *source, *path;
    };
    const Case cases[] = {
        {"target.jpg", "result.png", "", "png", "output_extension", "result.png"},
        {"target.png", "result.webp", "JPEG", "jpg", "explicit", "result.jpg"},
        {"target.JPG", "output/output", "", "jpg", "input_extension", "output/output.jpg"},
        {"target.TIF", "result", "", "tiff", "input_extension", "result.tiff"},
        {"target.bmp", "result", "", "png", "fallback", "result.png"},
        {"target", "result", "", "png", "fallback", "result.png"},
        {"target.png", "result.JPEG", "", "jpg", "output_extension", "result.JPEG"},
        {"target.jpg", "result.TiF", "tiff", "tiff", "explicit", "result.TiF"},
        {"target.jpg", "result.bmp", "PNG", "png", "explicit", "result.png"},
    };
    for (const auto &item : cases)
    {
        INFO(item.input, " -> ", item.output);
        MosaicRequest request;
        request.inputPath = item.input;
        request.outputPath = item.output;
        request.config.formatExplicit = item.explicitFormat[0] != '\0';
        if (request.config.formatExplicit)
        {
            request.config.outputFormat = item.explicitFormat;
        }
        detail::OutputFormat format;
        std::string error, field;
        REQUIRE(detail::resolveOutputFormat(item.input, item.output, request.config.outputFormat,
                                           request.config.formatExplicit, true, format, error, &field));
        CHECK(format.format == item.format);
        CHECK(format.source == item.source);
        CHECK(detail::outputPathForFormat(item.output, format.format) == item.path);
        REQUIRE(validateMosaicRequest(request, error, &field));
        REQUIRE(validateMosaicRequest(request, error, &field));
        CHECK(request.outputPath == item.output);
        CHECK(request.config.outputFormat == item.format);
        const auto serialized = mosaicRequestToJson(request);
        CHECK(serialized.contains("format") == request.config.formatExplicit);
        MosaicRequest restored;
        REQUIRE(parseMosaicRequestJson(serialized.dump(), restored, error));
        CHECK(restored.outputPath == request.outputPath);
        CHECK(restored.config.outputFormat == request.config.outputFormat);
        CHECK(restored.config.formatExplicit == request.config.formatExplicit);
    }
    MosaicRequest invalid;
    invalid.inputPath = "target.png";
    invalid.outputPath = "result.bmp";
    std::string error, field;
    CHECK_FALSE(validateMosaicRequest(invalid, error, &field));
    CHECK(field == "outputPath");
    invalid.config.formatExplicit = true;
    invalid.config.outputFormat = "bmp";
    CHECK_FALSE(validateMosaicRequest(invalid, error, &field));
    CHECK(field == "format");
    invalid.config.outputFormat = "jpg";
    invalid.config.formatExplicit = false;
    invalid.config.outputMode = OutputMode::Tiles;
    REQUIRE(validateMosaicRequest(invalid, error, &field));
    CHECK(invalid.config.outputFormat == "jpg");
    CHECK(MosaicRequest{}.outputPath == "output/output");
}

TEST_CASE("output plans preserve inferred dimensions and fit explicit encoders")
{
    using namespace mosaicraft::detail;
    for (const auto &format : {std::string("jpg"), std::string("webp")})
    {
        const int limit = format == "jpg" ? 65500 : 16383;
        for (bool explicitFormat : {false, true})
        {
            for (int delta : {-1, 0, 1})
            {
                for (bool vertical : {false, true})
                {
                    const int width = vertical ? 1 : limit + delta;
                    const int height = vertical ? limit + delta : 1;
                    OutputPlan plan;
                    std::string error;
                    REQUIRE(makeOutputPlan({format, explicitFormat ? "explicit" : "input_extension"},
                                           "result." + format, 1, 1, width, height, true, plan, error));
                    CHECK(plan.originalWidth == width);
                    CHECK(plan.originalHeight == height);
                    CHECK(plan.scaled == (explicitFormat && delta > 0));
                    CHECK(plan.formatChanged == (!explicitFormat && delta > 0));
                    CHECK(plan.format == (plan.formatChanged ? "png" : format));
                    CHECK(plan.width == (plan.scaled ? std::min(width, limit) : width));
                    CHECK(plan.height == (plan.scaled ? std::min(height, limit) : height));
                    CHECK(plan.path == "result." + plan.format);
                }
            }
        }
        OutputPlan plan;
        std::string error;
        REQUIRE(makeOutputPlan({format, "explicit"}, "result.png", 500, 500, 180, 320, true, plan, error));
        CHECK(plan.width <= limit);
        CHECK(plan.height <= limit);
        CHECK(plan.tileWidth == std::max<int64_t>(1, 180LL * limit / 160000));
        CHECK(plan.tileHeight == std::max<int64_t>(1, 320LL * limit / 160000));
        CHECK_FALSE(makeOutputPlan({format, "explicit"}, "result", limit + 1, 1, 1, 1, true, plan, error));
        CHECK(error.find("one pixel") != std::string::npos);
        REQUIRE(makeOutputPlan({format, "output_extension"}, "result", limit + 1, 1, 1, 1, true, plan, error));
        CHECK(plan.width == limit + 1);
        CHECK(plan.format == "png");
        REQUIRE(makeOutputPlan({format, "explicit"}, "prefix.bmp", limit + 1, 1, 1, 1, false, plan, error));
        CHECK(plan.path == "prefix.bmp");
        CHECK_FALSE(plan.scaled);
        CHECK_FALSE(plan.formatChanged);
    }
    OutputPlan plan;
    std::string error;
    REQUIRE(makeOutputPlan({"jpg", "explicit"}, "result", 2, 1, INT_MAX, 1, true, plan, error));
    CHECK(plan.originalWidth == 2LL * INT_MAX);
    CHECK(plan.width <= 65500);
    CHECK_FALSE(makeOutputPlan({"png", "explicit"}, "result", 2, 1, INT_MAX, 1, true, plan, error));
    CHECK_FALSE(makeOutputPlan({"jpg", "explicit"}, "result", 0, 1, 1, 1, true, plan, error));
}

TEST_CASE("output plans do not claim saved artifacts and retain 64 bit dimensions")
{
    using namespace mosaicraft;
    detail::OutputPlan plan;
    std::string error;
    REQUIRE(detail::makeOutputPlan({"jpg", "explicit"}, "result.png", 2, 1, INT_MAX, 1, true, plan, error));
    RuntimeContext runtime(false);
    runtime.planOutput(plan, "result.png");
    const auto json = runtimeSnapshotToJson(runtime.snapshot());
    CHECK(json["runtime"]["format"] == "");
    CHECK(json["runtime"]["width"] == 0);
    CHECK(json["artifacts"].empty());
    CHECK(json["runtime"]["outputPlan"]["originalWidth"].get<int64_t>() == 2LL * INT_MAX);
    CHECK(json["runtime"]["outputPlan"]["scaled"] == true);
    CHECK(json["runtime"]["outputPlan"]["path"] == "result.jpg");
    CHECK(json["warnings"][0]["code"] == "output_scaled");
    CHECK(json["warnings"][0]["count"] == 1);
    CHECK_FALSE(mosaicRequestToJson(MosaicRequest{}).contains("format"));
}

TEST_CASE("runtime diagnostics bound UTF-8 history and retain terminal errors")
{
    using namespace mosaicraft;
    RuntimeContext context(false);
    context.stage("matching");
    context.advance("tiles", 3, 10, "tiles", true);
    context.fail("input_unreadable", "cannot read target", "inputPath", "target.png");
    for (int i = 0; i < 500; ++i)
    {
        context.emit("warning", "source_skipped", std::string(5000, 'x') + "中文", {}, "test.png");
    }
    const auto snapshot = context.snapshot();
    CHECK(snapshot.diagnostic.code == "input_unreadable");
    CHECK(snapshot.warningCount == 500);
    CHECK(snapshot.warnings.at("source_skipped").paths.size() == 1);
    const auto events = context.events(0);
    CHECK(events.truncated);
    CHECK(events.dropped > 0);
    CHECK(events.events.size() <= 100);
    const auto progress = progressToJson(context.snapshot().progress);
    CHECK(progress["stage"] == "matching");
    REQUIRE(progress["activities"].size() == 1);
    CHECK(progress["activities"][0]["id"] == "tiles");
    CHECK(progress["activities"][0]["completed"] == 3);
    CHECK(progress["activities"][0]["total"] == 10);
    CHECK(context.events(events.nextCursor).events.empty());
    CHECK(nlohmann::json(truncateUtf8("中文路径", 8)).dump().size() > 0);
    RequestError error;
    MosaicRequest request;
    CHECK_FALSE(parseMosaicRequestJson(R"({"tileW":"bad","inputPath":"target.png"})", request, error));
    CHECK(error.field == "tileW");
}

TEST_CASE("task throughput is measured independently for each activity")
{
    using namespace mosaicraft;
    RuntimeContext context(false);
    context.stage("preparing_images");
    context.advance("normalization", 0, 100, "images");
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    context.advance("features", 10, -1, "images");
    context.advance("normalization", 20, 100, "images", true);
    const auto activities = progressToJson(context.snapshot().progress)["activities"];
    REQUIRE(activities[0]["ratePerSecond"].is_number());
    CHECK(activities[0]["ratePerSecond"].get<double>() > 0);
    CHECK_FALSE(activities[1].contains("ratePerSecond"));
    context.stage("checking_files");
    context.advance("normalization", 0, 100, "images");
    CHECK_FALSE(progressToJson(context.snapshot().progress)["activities"][0].contains("ratePerSecond"));
}

TEST_CASE("CUDA preflight distinguishes compatibility failures from execution errors")
{
    using namespace mosaicraft::cuda;
    const auto status = queryCudaAvailability();
    if (!status.compiled)
    {
        CHECK_FALSE(status.available);
        CHECK(status.reason.find("not compiled") != std::string::npos);
        return;
    }
    for (auto fault : {CudaProbeFault::NoDevice, CudaProbeFault::Driver, CudaProbeFault::KernelImage})
    {
        const auto failure = queryCudaAvailability(fault);
        CHECK_FALSE(failure.available);
        CHECK_FALSE(failure.reason.empty());
    }
    CHECK_THROWS_AS(queryCudaAvailability(CudaProbeFault::Runtime), std::runtime_error);
    if (status.available)
    {
        CHECK_FALSE(status.deviceName.empty());
        CHECK(status.major >= 7);
        CHECK(status.driverVersion > 0);
        CHECK(status.runtimeVersion > 0);
        CHECK(status.reason.empty());
    }
}

TEST_CASE("executable directory resolves outside the working directory")
{
    const auto directory = mosaicraft::executableDirectory();
    CHECK(directory.is_absolute());
    CHECK(std::filesystem::is_directory(directory));
#ifdef _WIN32
    CHECK(std::filesystem::exists(directory / "mosaicraft_tests.exe"));
#else
    CHECK(std::filesystem::exists(directory / "mosaicraft_tests"));
#endif
}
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

TEST_CASE("brightness factors are symmetric and seeded sampling preserves bounds")
{
    const double strengths[] =
    {
        0.0, 0.04, 0.5
    };
    for (double strength : strengths)
    {
        double sum = 0.0;
        for (int sample = 0; sample <= 1000; ++sample)
        {
            const double factor = detail::brightnessFactor(sample, strength);
            CHECK(factor >= 1.0 - strength);
            CHECK(factor <= 1.0 + strength);
            CHECK(factor + detail::brightnessFactor(1000 - sample, strength) == doctest::Approx(2.0));
            sum += factor;
        }
        CHECK(detail::brightnessFactor(0, strength) == doctest::Approx(1.0 - strength));
        CHECK(detail::brightnessFactor(500, strength) == 1.0);
        CHECK(detail::brightnessFactor(1000, strength) == doctest::Approx(1.0 + strength));
        CHECK(sum / 1001.0 == doctest::Approx(1.0));
        std::mt19937 rng(123), repeat(123);
        for (int i = 0; i < 1001; ++i)
        {
            const double factor = detail::sampleBrightnessFactor(rng, strength);
            CHECK(factor == detail::sampleBrightnessFactor(repeat, strength));
            CHECK(factor >= 1.0 - strength);
            CHECK(factor <= 1.0 + strength);
        }
    }
    cv::Mat image(2, 3, CV_8UC3);
    for (size_t i = 0; i < image.total() * image.elemSize(); ++i)
    {
        image.data[i] = static_cast<unsigned char>(i * 37 + 3);
    }
    const cv::Mat original = image.clone();
    std::mt19937 rng(123), before = rng;
    detail::adjustBrightness(image, 0.0, rng);
    CHECK(cv::norm(image, original, cv::NORM_INF) == 0);
    CHECK(rng == before);
}

TEST_CASE("brightness API defaults and strength limits retain explicit opt in")
{
    const char *bodies[] =
    {
        "{\"inputPath\":\"target.png\"}", "{\"inputPath\":\"target.png\",\"colorStrength\":0.5}"
    };
    for (const std::string body : bodies)
    {
        MosaicRequest request;
        std::string error;
        REQUIRE(parseMosaicRequestJson(body, request, error));
        CHECK_FALSE(request.config.colorAdjust);
        CHECK(request.config.colorStrength == (body.find("colorStrength") == std::string::npos ? 0.04 : 0.5));
    }
    const double strengths[] =
    {
        0.0, 0.04, 0.5, -0.01, 0.51
    };
    for (double strength : strengths)
    {
        MosaicRequest request;
        std::string error;
        const bool valid = strength >= 0.0 && strength <= 0.5;
        REQUIRE(parseMosaicRequestJson("{\"inputPath\":\"target.png\",\"colorAdjust\":true,\"colorStrength\":" + std::to_string(strength) + "}",
                                     request, error) == valid);
        if (valid)
        {
            CHECK(request.config.colorAdjust);
            CHECK(request.config.colorStrength == strength);
        }
    }
}

TEST_CASE("preview remains opt in and rejects tiled output before generation")
{
    MosaicRequest request;
    std::string error;
    REQUIRE(parseMosaicRequestJson(R"({"inputPath":"target.png"})", request, error));
    CHECK_FALSE(request.config.generatePreview);
    request.config.generatePreview = true;
    CHECK(validateMosaicRequest(request, error));
    for (bool deepZoom : {false, true})
    {
        request.config.outputMode = deepZoom ? OutputMode::DeepZoom : OutputMode::Tiles;

        CHECK_FALSE(validateMosaicRequest(request, error));
        CHECK(error.find("--thumbnail requires image mode") != std::string::npos);
    }
}

TEST_CASE("overlay API defaults bounds and nonfinite service options")
{
    MosaicRequest request;
    std::string error;
    REQUIRE(parseMosaicRequestJson(R"({"inputPath":"target.png"})", request, error));
    CHECK(request.config.overlayStrength == 0);
    for (double strength : {0.0, 0.25, 1.0, -0.01, 1.01})
    {
        const bool valid = strength >= 0 && strength <= 1;
        request = {};
        REQUIRE(parseMosaicRequestJson("{\"inputPath\":\"target.png\",\"overlayStrength\":" + std::to_string(strength) + "}", request, error) == valid);
        if (valid)
        {
            CHECK(request.config.overlayStrength == strength);
            CHECK_FALSE(request.config.colorAdjust);
        }
    }
    for (const std::string body : {R"({"overlayStrength":"NaN","inputPath":"target.png"})", R"({"overlayStrength":"Infinity","inputPath":"target.png"})",
                                   R"({"overlayStrength":true,"inputPath":"target.png"})"})
    {
        CHECK_FALSE(parseMosaicRequestJson(body, request, error));
    }
    for (double strength : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(),
                            -std::numeric_limits<double>::infinity()})
    {
        request = {};
        request.config.overlayStrength = strength;
        CHECK_FALSE(validateMosaicRequest(request, error));
    }
    for (const auto &endpoint : apiEndpointMetadata())
    {
        if (endpoint.operation == ApiOperation::Mosaic || endpoint.operation == ApiOperation::SubmitMosaicJob)
        {
            CHECK(std::find(endpoint.requestFields.begin(), endpoint.requestFields.end(), "overlayStrength") !=
                  endpoint.requestFields.end());
        }
    }
}

TEST_CASE("mean LAB ordering preserves gray threshold hue wrap and brightness transitions")
{
    auto key = [](const cv::Mat& image)
    {
        cv::Mat lab;
        cv::cvtColor(image, lab, cv::COLOR_BGR2Lab);
        const auto mean = cv::mean(lab);
        return meanLabColorOrderKey(mean[0], mean[1], mean[2]);
    };
    CHECK(meanLabColorOrderKey(0, 128, 128) < meanLabColorOrderKey(100, 128, 128));
    CHECK(meanLabColorOrderKey(100, 128, 128) < meanLabColorOrderKey(255, 128, 128));
    CHECK(meanLabColorOrderKey(100, 128.4999, 128) < (std::int64_t(1) << 40));
    CHECK(meanLabColorOrderKey(100, 128.5001, 128) >= (std::int64_t(1) << 40));
    CHECK_THROWS_AS(meanLabColorOrderKey(-1, 128, 128), std::invalid_argument);
    CHECK_THROWS_AS(meanLabColorOrderKey(100, std::numeric_limits<double>::quiet_NaN(), 128),
                    std::invalid_argument);

    const std::vector<cv::Scalar> rainbow
    {
        cv::Scalar(0, 0, 255), cv::Scalar(0, 128, 255), cv::Scalar(0, 255, 255),
        cv::Scalar(0, 255, 0), cv::Scalar(255, 255, 0), cv::Scalar(255, 0, 0), cv::Scalar(255, 0, 255)
    };
    auto previous = meanLabColorOrderKey(255, 128, 128);
    for (const auto& color : rainbow)
    {
        const auto current = key(cv::Mat(32, 32, CV_8UC3, color));
        CHECK(previous < current);
        previous = current;
    }

    cv::Mat mixed(32, 32, CV_8UC3, cv::Scalar(255, 0, 0));
    mixed(cv::Rect(0, 0, 16, 32)).setTo(cv::Scalar(0, 255, 255));
    cv::Mat moved(32, 32, CV_8UC3, cv::Scalar(255, 0, 0));
    moved(cv::Rect(0, 16, 32, 16)).setTo(cv::Scalar(0, 255, 255));
    CHECK(key(mixed) == key(moved));
    CHECK((key(mixed) >> 32) != (key(cv::Mat(32, 32, CV_8UC3, cv::Scalar(255, 0, 0))) >> 32));
    cv::Mat pale(32, 32, CV_8UC3, cv::Scalar(255, 255, 255));
    pale(cv::Rect(0, 0, 4, 32)).setTo(cv::Scalar(255, 0, 0));
    CHECK(key(pale) >= (std::int64_t(1) << 40));

    auto hueKey = [](float hue, float value)
    {
        cv::Vec3f pixel(hue, 1.0f, value);
        cv::Mat hsv(1, 1, CV_32FC3, &pixel), bgr, lab;
        cv::cvtColor(hsv, bgr, cv::COLOR_HSV2BGR);
        cv::cvtColor(bgr, lab, cv::COLOR_BGR2Lab);
        const auto color = lab.at<cv::Vec3f>(0, 0);
        return meanLabColorOrderKey(color[0] * 255.0 / 100.0, color[1] + 128.0, color[2] + 128.0);
    };
    CHECK(hueKey(350, 0.8f) < hueKey(10, 0.8f));
    CHECK(hueKey(10, 0.8f) < hueKey(30, 0.8f));
    CHECK(hueKey(350, 0.8f) < hueKey(350, 0.3f));
    CHECK(hueKey(0, 0.3f) < hueKey(0, 0.8f));
}

// ============================================================
// labDistance
// ============================================================

TEST_CASE("neighborhood penalties retain frequency and Grid windows and detect spatial repeats")
{
    using namespace mosaicraft;
    std::vector<ImageRecord> records(3);
    for (int i = 0; i < 3; ++i)
    {
        records[i].id = 100 + i;
        records[i].gridLab.assign(192, i == 1 ? 100.0f : 0.0f);
    }
    SUBCASE("frequency levels saturate without changing state during scoring")
    {
        detail::NeighborhoodState state(records, 1, 10, 100);
        const double expected[] = {210, 240, 300, 300};
        for (int i = 0; i < 4; ++i)
        {
            state.recordSelection(0);
            double score = 0;
            state.applyPenalty(score, 0);
            CHECK(score == expected[i]);
        }
        double similar = 0;
        state.applyPenalty(similar, 2);
        CHECK(similar == 200);
    }
    SUBCASE("spatial repeats use all prior positions in a clipped circle")
    {
        detail::NeighborhoodState state(records, 10, 10, 100);
        std::vector<int> selected(50, -1);
        selected[14] = 1; // 距中心正上方三格。
        selected[34] = selected[39] = 0; // 距离最近的一次选图在扫描顺序上更早。
        selected[17] = 2; // 分别相差三行三列，位于圆外。
        selected[45] = 2; // 后序位置不参与单格推荐。
        const auto penalty = [&](int index)
        {
            double score = 0;
            state.applyPenalty(score, index);
            return score;
        };
        state.prepareTile(selected, 44);
        CHECK(penalty(0) == 500);
        CHECK(penalty(1) == 500);
        CHECK(penalty(2) == 0);
        selected[34] = -1;
        state.prepareTile(selected, 40);
        CHECK(penalty(0) == 0); // 上一行最右端与下一行最左端不相邻。
        CHECK(penalty(1) == 0); // 上一格的标记已失效。
    }
    SUBCASE("replay finds vertical repeats beyond the frequency and Grid histories")
    {
        detail::NeighborhoodState state(records, 60, 2, 100);
        std::vector<int> selected(61, 1);
        selected[0] = 0;
        selected[1] = -1;
        state.replay(selected, 60);
        double score = 0;
        state.applyPenalty(score, 0);
        CHECK(score == 500);
    }
    SUBCASE("frequency and Grid windows expire independently")
    {
        detail::NeighborhoodState state(records, 1, 2, 100);
        state.recordSelection(0);
        state.recordSelection(1);
        state.recordSelection(1);
        double recentGrid = 0;
        state.applyPenalty(recentGrid, 0);
        CHECK(recentGrid == 200);
        for (int tile = 3; tile <= 50; ++tile)
        {
            state.recordSelection(1);
        }
        double expiredGrid = 0;
        state.applyPenalty(expiredGrid, 0);
        CHECK(expiredGrid == 0);
    }
}

TEST_CASE("bounded grid filter preserves full penalties through wraparound and replay")
{
    using namespace mosaicraft;
    std::vector<ImageRecord> records(18);
    for (size_t i = 0; i < records.size(); ++i)
    {
        // 包含跨桶仍相似、桶内不同、超出字节范围及非有限的 Grid。
        records[i].gridLab.assign(192, static_cast<float>(int(i / 2) * 32 - 16));
        records[i].gridLab[0] += i % 2 ? 0.125f : -0.125f;
    }
    // 只在开头选一次这条独特记录，确认转过一圈后旧槽位真的失效。
    records[14].gridLab[81] = 80.0f;
    records[15].gridLab[191] = std::numeric_limits<float>::infinity();
    records[16].gridLab[0] = std::numeric_limits<float>::quiet_NaN();
    records.back().gridLab.clear();
    detail::NeighborhoodState full(records, 7, 5, 100), filtered(records, 7, 5, 100, nullptr, 65536, 1, true);
    std::vector<int> history(140, -1);
    for (int i = 0; i < 140; ++i)
    {
        full.prepareTile(history, i);
        filtered.prepareTile(history, i);
        for (int id = 0; id < static_cast<int>(records.size()); ++id)
        {
            double a = 1.25, b = a;
            full.applyPenalty(a, id);
            filtered.applyPenalty(b, id);
            REQUIRE(a == b);
        }
        if (i % 7 != 0)
        {
            history[i] = static_cast<int>((i * 5) % records.size());
            if (i == 1 || history[i] == 14)
            {
                history[i] = i == 1 ? 14 : 0;
            }
            full.recordSelection(history[i]);
            filtered.recordSelection(history[i]);
        }
    }
    detail::NeighborhoodState replay(records, 7, 5, 100, nullptr, 65536, 1, true);
    full.prepareTile(history, 140);
    replay.replay(history, 140);
    for (int id = 0; id < static_cast<int>(records.size()); ++id)
    {
        double a = 0, b = 0;
        full.applyPenalty(a, id);
        replay.applyPenalty(b, id);
        CHECK(a == b);
    }
}

TEST_CASE("quality selection gates pure error and resolves ties by stable IDs")
{
    using namespace mosaicraft;
    std::vector<ImageRecord> records(3);
    records[0].id = 30;
    records[1].id = 10;
    records[2].id = 20;
    for (auto &record : records)
    {
        record.gridLab.assign(192, 0);
    }
    detail::NeighborhoodState legacy(records, 4, 10, 100);
    SelectionOptions options;
    options.quality = true;
    detail::SelectionPolicy policy(records, legacy, options, 0.01, 3);
    std::mt19937 rng(42);
    SelectionDiagnostic diagnostic;
    CHECK(policy.choose(0, 10, rng, diagnostic) == -1);
    policy.add(0, 0);
    policy.add(1, 0);
    policy.add(2, 0.001);
    CHECK(policy.choose(0, 1, rng, diagnostic) == 1);
    CHECK(diagnostic.qualityCandidates == 2);
    CHECK(diagnostic.limit == doctest::Approx(0.0001));
    policy.clear();
    records[0].useCount = 100000;
    policy.add(0, 1.0);
    policy.add(0, 1.0);
    policy.add(1, 1.051);
    policy.add(2, INFINITY);
    CHECK(policy.choose(1, 10, rng, diagnostic) == 0);
    CHECK(diagnostic.candidates == 2);
    CHECK(diagnostic.qualityCandidates == 1);
    CHECK(diagnostic.error <= diagnostic.limit);
}

TEST_CASE("spatial selection covers row edges and relaxes distance before quality")
{
    using namespace mosaicraft;
    std::vector<ImageRecord> records(3);
    for (int i = 0; i < 3; ++i)
    {
        records[i].id = i + 1;
        records[i].gridLab.assign(192, i == 2 ? 100.0f : 0.0f);
    }
    std::vector<int> selected(20, -1);
    SelectionOptions options;
    options.quality = options.spatial = true;
    detail::NeighborhoodState legacy(records, 5, 10, 100);
    detail::SelectionPolicy policy(records, legacy, options, 0, 3, &selected, 5);
    SelectionDiagnostic d;
    std::mt19937 rng(42);
    SUBCASE("vertical and upper-right neighbors are inspected")
    {
        selected[4] = 0;
        policy.add(0, 1);
        policy.add(2, 1.01);
        CHECK(policy.choose(8, 1, rng, d) == 2);
        CHECK(d.radius == 3);
        CHECK(d.radius3Candidates == 1);
    }
    SUBCASE("row seam is not a false spatial neighbor and old gap is absent")
    {
        selected[4] = 0;
        legacy.recordSelection(0);
        policy.add(0, 1);
        policy.add(2, 1.01);
        CHECK(policy.choose(5, 1, rng, d) == 0);
        CHECK(d.radius == 3);
    }
    SUBCASE("a sole quality candidate relaxes radius instead of error")
    {
        selected[0] = 0;
        policy.add(0, 1);
        policy.add(2, 1.5);
        CHECK(policy.choose(5, 10, rng, d) == 0);
        CHECK(d.radius == 0);
        CHECK(d.qualityCandidates == 1);
        CHECK(d.error <= d.limit);
    }
    SUBCASE("distinct similar images are avoided when an alternative exists")
    {
        selected[0] = 0;
        policy.add(1, 1);
        policy.add(2, 1.01);
        CHECK(policy.choose(1, 1, rng, d) == 2);
        CHECK_FALSE(d.similarFallback);
        policy.clear();
        policy.add(1, 1);
        CHECK(policy.choose(1, 1, rng, d) == 1);
        CHECK(d.similarFallback);
    }
}

TEST_CASE("expanded candidates merge by ID and recompute the quality boundary")
{
    using namespace mosaicraft;
    std::vector<ImageRecord> records(4);
    for (int i = 0; i < 4; ++i)
    {
        records[i].id = i + 1;
        records[i].gridLab.assign(192, i * 50.0f);
    }
    std::vector<int> selected(10, -1);
    selected[0] = 0;
    SelectionOptions options;
    options.quality = options.spatial = options.expand = true;
    detail::NeighborhoodState legacy(records, 5, 10, 100);
    detail::SelectionPolicy policy(records, legacy, options, 0, 4, &selected, 5);
    policy.add(0, 1.0);
    CHECK(policy.inspect(1).radius3Candidates == 0);
    CHECK(policy.contains(0));
    policy.add(0, 1.0);
    policy.add(1, 0.5);
    policy.add(2, 0.51);
    policy.add(3, 0.52);
    const auto d = policy.inspect(1);
    CHECK(d.candidates == 4);
    CHECK(d.qualityCandidates == 3);
    CHECK(d.radius3Candidates == 3);
    CHECK(d.limit == doctest::Approx(0.5251));
}

TEST_CASE("library paths are database relative and reject root escape")
{
    using namespace mosaicraft;
    const auto aliasRoot = std::filesystem::temp_directory_path() / std::filesystem::u8path("库 with spaces");
    const auto root = std::filesystem::weakly_canonical(aliasRoot);
    LibraryPaths paths((aliasRoot / "mosaicraft.db").u8string());
    CHECK(paths.store((root / "features" / "a.tiny").u8string()) == "features/a.tiny");
    CHECK(paths.store((aliasRoot / "features" / "a.tiny").u8string()) == "features/a.tiny");
    CHECK(paths.resolve("features/a.tiny") == (root / "features" / "a.tiny").u8string());
    for (const auto &name : {"images/id_1.png", "features/./a.tiny", "features//a.tiny", u8"images/中文.png"})
    {
        CHECK(paths.resolve(name) == (root / std::filesystem::u8path(name)).lexically_normal().u8string());
    }
    CHECK_THROWS_AS(paths.resolve("images/../outside.png"), std::invalid_argument);
    CHECK(paths.store("features/a.tiny") == "features/a.tiny");
    CHECK(paths.store("").empty());
    CHECK_THROWS_AS(paths.store((root.parent_path() / "outside.png").u8string()), std::invalid_argument);
    CHECK_THROWS_AS(paths.resolve("../outside.png"), std::invalid_argument);
    CHECK_FALSE(LibraryPaths::relative("C:/old/image.png"));
    CHECK_FALSE(LibraryPaths::relative("C:relative.png"));
    CHECK_FALSE(LibraryPaths::relative("/outside.png"));
    CHECK_FALSE(LibraryPaths::relative("features\\a.tiny"));
#ifdef _WIN32
    auto alias = (root / "features" / "a.tiny").u8string();
    alias[0] = static_cast<char>(std::tolower(alias[0]));
    CHECK(paths.store(alias) == "features/a.tiny");
#endif
}

TEST_CASE("labDistance — identical colors")
{
    CHECK(labDistance(50, 0, 0, 50, 0, 0) == doctest::Approx(0.0));
}

TEST_CASE("labDistance — L channel difference")
{
    // dL=100, da=0, db=0 → dist = sqrt(10000)/100 = 1.0
    CHECK(labDistance(0, 0, 0, 100, 0, 0) == doctest::Approx(1.0));
}

TEST_CASE("labDistance — combined difference")
{
    // dL=30, da=40, db=0 → sqrt(900+1600+0)/100 = sqrt(2500)/100 = 50/100 = 0.5
    CHECK(labDistance(0, 0, 0, 30, 40, 0) == doctest::Approx(0.5));
}

TEST_CASE("labDistance — all channels")
{
    // dL=60, da=60, db=30 → sqrt(3600+3600+900)/100 = sqrt(8100)/100 = 90/100 = 0.9
    CHECK(labDistance(0, 0, 0, 60, 60, 30) == doctest::Approx(0.9));
}

// ============================================================
// gridDistance (generic)
// ============================================================

TEST_CASE("gridDistance — identical vectors (48-dim 4x4)")
{
    std::vector<float> a(48, 0.5f);
    std::vector<float> b(48, 0.5f);
    CHECK(gridDistance(a, b) == doctest::Approx(0.0));
}

TEST_CASE("gridDistance — size mismatch returns penalty")
{
    std::vector<float> a(48, 0.0f);
    std::vector<float> b(192, 0.0f);
    CHECK(gridDistance(a, b) == doctest::Approx(1e6));
}

TEST_CASE("gridDistance — non-multiple-of-3 returns penalty")
{
    std::vector<float> a(50, 0.0f);
    std::vector<float> b(50, 0.0f);
    CHECK(gridDistance(a, b) == doctest::Approx(1e6));
}

// ============================================================
// gridDistance8x8
// ============================================================

TEST_CASE("gridDistance8x8 — identical vectors")
{
    std::vector<float> a(192, 1.0f);
    std::vector<float> b(192, 1.0f);
    CHECK(gridDistance8x8(a, b, false) == doctest::Approx(0.0));
}

TEST_CASE("gridDistance8x8 — size mismatch returns penalty")
{
    std::vector<float> a(48, 0.0f);
    std::vector<float> b(192, 0.0f);
    CHECK(gridDistance8x8(a, b, false) == doctest::Approx(1e6));
}

TEST_CASE("gridDistance8x8 — with sqrt gives non-negative result")
{
    std::vector<float> a(192, 1.0f);
    std::vector<float> b(192, 2.0f);
    double d = gridDistance8x8(a, b, true);
    CHECK(d >= 0.0);
}

// ============================================================
// upsampleGrid4x4to8x8
// ============================================================

TEST_CASE("upsampleGrid4x4to8x8 — correct output size")
{
    std::vector<float> src(48, 0.1f);
    std::vector<float> dst;
    upsampleGrid4x4to8x8(src, dst);
    CHECK(dst.size() == 192);
}

TEST_CASE("upsampleGrid4x4to8x8 — nearest-neighbor duplication")
{
    // Each 4x4 cell maps to a 2x2 block in 8x8 via srcR=r/2, srcC=c/2.
    // 8x8 rows 0-1 map to 4x4 row 0; 8x8 cols 0-1 map to 4x4 col 0
    // 8x8 cols 2-3 map to 4x4 col 1, etc.
    std::vector<float> src(48, 0.0f);
    // Cell (0,0) = LAB(10,20,30), Cell (0,1) = LAB(40,50,60)
    src[0] = 10; src[1] = 20; src[2] = 30;   // cell 0
    src[3] = 40; src[4] = 50; src[5] = 60;   // cell 1

    std::vector<float> dst;
    upsampleGrid4x4to8x8(src, dst);

    // 8x8 (0,0) → 4x4 (0,0) → idx 0
    CHECK(dst[0] == 10); CHECK(dst[1] == 20); CHECK(dst[2] == 30);
    // 8x8 (0,2) → 4x4 (0,1) → idx (0*8+2)*3 = 6
    CHECK(dst[6] == 40); CHECK(dst[7] == 50); CHECK(dst[8] == 60);
    // 8x8 (1,0) → 4x4 (0,0) → idx (1*8+0)*3 = 24
    CHECK(dst[24] == 10); CHECK(dst[25] == 20); CHECK(dst[26] == 30);
}

// ============================================================
// tinyMSE
// ============================================================

TEST_CASE("tinyMSE — identical vectors")
{
    std::vector<uint8_t> a(256, 128);
    std::vector<uint8_t> b(256, 128);
    CHECK(tinyMSE(a, b) == doctest::Approx(0.0));
}

TEST_CASE("tinyMSE — maximum difference")
{
    // All 0 vs all 255 → diff=255 each, squared=65025*256/(256*65025)=1.0
    std::vector<uint8_t> a(256, 0);
    std::vector<uint8_t> b(256, 255);
    CHECK(tinyMSE(a, b) == doctest::Approx(1.0));
}

TEST_CASE("tinyMSE — size mismatch returns penalty")
{
    std::vector<uint8_t> a(200, 0);
    std::vector<uint8_t> b(256, 0);
    CHECK(tinyMSE(a, b) == doctest::Approx(1.0));
}

// ============================================================
// lbpDistance
// ============================================================

TEST_CASE("lbpDistance — identical histograms")
{
    std::vector<float> a(256, 0.01f);
    std::vector<float> b(256, 0.01f);
    CHECK(lbpDistance(a, b) == doctest::Approx(0.0));
}

TEST_CASE("lbpDistance — size mismatch returns penalty")
{
    std::vector<float> a(128, 0.0f);
    std::vector<float> b(256, 0.0f);
    CHECK(lbpDistance(a, b) == doctest::Approx(1.0));
}

TEST_CASE("lbpDistance — orthogonal histograms")
{
    // Two completely separate histograms → sum(|a-b|)/2 = 1.0
    std::vector<float> a(256, 0.0f);
    std::vector<float> b(256, 0.0f);
    a[0] = 1.0f;
    b[255] = 1.0f;
    // sum|a-b| = |1-0|*1 + |0-1|*1 + |0-0|*254 = 2.0
    // dist = 2.0 / 2.0 = 1.0
    CHECK(lbpDistance(a, b) == doctest::Approx(1.0));
}

// ============================================================
// gridDistance8x8 — spatial weight correctness
// ============================================================

TEST_CASE("gridDistance8x8 — center cell has higher weight than corner")
{
    // Construct vectors where only one cell differs by known amount.
    // Center cell (row3,col3 → idx 27) should have higher weight
    // than top-left corner (row0,col0 → idx 0).
    // Weight[0] = 0.85, Weight[27] = 1.09 (from the w[] array)
    // This test verifies the spatial weighting is applied correctly.

    std::vector<float> a(192, 0.0f);
    std::vector<float> b(192, 0.0f);

    // Case 1: difference at corner (0,0) → idx 0-2
    b[0] = 100.0f; b[1] = 0.0f; b[2] = 0.0f;
    double distCorner = gridDistance8x8(a, b, false);

    // Reset
    b[0] = 0.0f;

    // Case 2: difference at center (3,3) → idx (3*8+3)*3 = 27*3 = 81
    b[81] = 100.0f; b[82] = 0.0f; b[83] = 0.0f;
    double distCenter = gridDistance8x8(a, b, false);

    // Center weight (w[27]=1.09) > corner weight (w[0]=0.85)
    // So distCenter should be > distCorner for the same LAB difference
    CHECK(distCenter > distCorner);
}

// ============================================================
// API support classes
// ============================================================

TEST_CASE("Version is shared by CLI and API")
{
    CHECK(std::string(kVersion) == kVersion);
}

TEST_CASE("API endpoint metadata is shared and self-describing")
{
    auto endpoints = apiEndpointMetadata();

    CHECK(endpoints.size() >= 16);

    auto findEndpoint = [&](const std::string& path) {
        return std::find_if(endpoints.begin(), endpoints.end(),
            [&](const ApiEndpointMetadata& endpoint) { return endpoint.path == path; });
    };

    auto endpointDiscovery = findEndpoint("/api/endpoints");
    REQUIRE(endpointDiscovery != endpoints.end());
    CHECK(endpointDiscovery->operation == ApiOperation::Endpoints);
    CHECK(endpointDiscovery->requestShape == ApiRequestShape::None);
    CHECK(endpointDiscovery->httpPattern == "/api/endpoints");

    auto mosaicJob = findEndpoint("/api/jobs/mosaic");
    REQUIRE(mosaicJob != endpoints.end());
    CHECK(mosaicJob->operation == ApiOperation::SubmitMosaicJob);
    CHECK(mosaicJob->requestShape == ApiRequestShape::Body);
    CHECK(mosaicJob->methods == std::vector<std::string>{"POST"});
    CHECK(mosaicJob->category == "jobs");
    CHECK(std::find(mosaicJob->requestFields.begin(), mosaicJob->requestFields.end(),
        "inputPath") != mosaicJob->requestFields.end());
    CHECK(mosaicJob->requiredFields == std::vector<std::string>{"inputPath"});
    CHECK(mosaicJob->successStatus == 202);
    CHECK(mosaicJob->responseKey == "job");
    CHECK(mosaicJob->errorStatuses == std::vector<int>{400, 409, 500});
    CHECK(std::find(mosaicJob->errorShapes.begin(), mosaicJob->errorShapes.end(),
        "serviceResult") != mosaicJob->errorShapes.end());
    REQUIRE(mosaicJob->errorResponses.size() == 3);
    CHECK(mosaicJob->errorResponses[0].status == 400);
    CHECK(mosaicJob->errorResponses[0].shape == "serviceResult");
    CHECK(mosaicJob->sideEffects);
    CHECK(mosaicJob->longRunning);

    auto dbStats = findEndpoint("/api/db/stats");
    REQUIRE(dbStats != endpoints.end());
    CHECK(dbStats->method == "GET|POST");
    CHECK(dbStats->methods == std::vector<std::string>{"GET", "POST"});
    CHECK(dbStats->httpPattern == "/api/db/stats");
    CHECK(dbStats->queryKeys == std::vector<std::string>{"dbPath", "deep", "dimensionsOnly", "neutralChroma"});
    CHECK(std::find(dbStats->acceptedQueryKeys.begin(), dbStats->acceptedQueryKeys.end(),
        "dbPath") != dbStats->acceptedQueryKeys.end());
    CHECK(dbStats->successStatus == 200);
    CHECK(dbStats->responseKey == "stats");
    CHECK(dbStats->errorStatuses == std::vector<int>{400, 500});

    auto jobStatus = findEndpoint("/api/jobs/{id}");
    REQUIRE(jobStatus != endpoints.end());
    CHECK(jobStatus->httpPattern == R"(/api/jobs/([A-Za-z0-9_-]+))");
    CHECK(jobStatus->queryKeys.empty());
    CHECK(jobStatus->requiredFields == std::vector<std::string>{"id"});
    CHECK(jobStatus->errorStatuses == std::vector<int>{404});
    CHECK(jobStatus->errorShapes == std::vector<std::string>{"serviceResult"});
    CHECK_FALSE(jobStatus->sideEffects);

    auto cancelJob = std::find_if(endpoints.begin(), endpoints.end(),
        [](const ApiEndpointMetadata& endpoint) {
            return endpoint.path == "/api/jobs/{id}" && endpoint.method == "DELETE";
        });
    REQUIRE(cancelJob != endpoints.end());
    CHECK(cancelJob->errorStatuses == std::vector<int>{404, 409});
    CHECK(std::find(cancelJob->errorShapes.begin(), cancelJob->errorShapes.end(),
        "serviceResult") != cancelJob->errorShapes.end());
    CHECK(cancelJob->errorResponseKeys == std::vector<std::string>{"job"});
    REQUIRE(cancelJob->errorResponses.size() == 2);
    CHECK(cancelJob->errorResponses[1].status == 409);
    CHECK(cancelJob->errorResponses[1].responseKey == "job");

    CHECK(findEndpoint("/api/run") == endpoints.end());
    CHECK(std::string(apiOperationName(ApiOperation::DatabaseUsageExport)) == "databaseUsageExport");
    CHECK(std::string(apiRequestShapeName(ApiRequestShape::JobId)) == "jobId");
}

TEST_CASE("API feature metadata is shared")
{
    const auto entryPoints = apiEntryPointMetadata();
    CHECK(entryPoints.size() == 2);
    CHECK(entryPoints[0].name == "cli");
    CHECK(entryPoints[0].executable == "mosaicraft.exe");
    CHECK(entryPoints[1].name == "webui");
    CHECK(entryPoints[1].executable == "MosaicraftWebUI.exe");

    const auto features = apiFeatureList();
    CHECK(std::find(features.begin(), features.end(), "mosaic-jobs") != features.end());
    CHECK(std::find(features.begin(), features.end(), "database-maintenance") != features.end());
    CHECK(std::string(apiContractVersion()) == kApiVersion);
    CHECK(apiContractMajorVersion() == kApiMajorVersion);
    CHECK(std::string(apiCompatibilityLevel()) == "stable");
    CHECK(apiContractStable());
}

TEST_CASE("API JSON serialization is shared")
{
    ServiceResult result = ServiceResult::failure(7, "bad request");
    auto resultJson = serviceResultToJson(result);
    CHECK_FALSE(resultJson["ok"].get<bool>());
    CHECK(resultJson["exitCode"].get<int>() == 7);
    CHECK(resultJson["message"].get<std::string>() == "bad request");

    auto endpointsJson = apiEndpointsToJson();
    REQUIRE(endpointsJson.is_array());
    auto legacy = std::find_if(endpointsJson.begin(), endpointsJson.end(),
        [](const nlohmann::json& endpoint) { return endpoint["path"] == "/api/run"; });
    CHECK(legacy == endpointsJson.end());

    auto infoJson = apiInfoToJson("MosaicraftWebUI");
    CHECK(infoJson["version"].get<std::string>() == kVersion);
    CHECK(infoJson["entry"].get<std::string>() == "MosaicraftWebUI");
    REQUIRE(infoJson["entryPoints"].is_array());
    CHECK(infoJson["entryPoints"].size() == 2);
    CHECK(infoJson["entryPoints"][0]["executable"].get<std::string>() == "mosaicraft.exe");
    CHECK(infoJson["entryPoints"][1]["executable"].get<std::string>() == "MosaicraftWebUI.exe");
    CHECK(infoJson["api"]["contractVersion"].get<std::string>() == kApiVersion);
    CHECK(infoJson["api"]["contractMajorVersion"].get<int>() == kApiMajorVersion);
    CHECK(infoJson["api"]["compatibility"].get<std::string>() == "stable");
    CHECK(infoJson["api"]["stable"].get<bool>());
    CHECK(infoJson["api"]["endpointCount"].get<int>() == apiEndpointMetadata().size());
    CHECK(infoJson["api"]["enabledEndpointCount"].get<int>() == std::count_if(endpointsJson.begin(), endpointsJson.end(),
        [](const nlohmann::json &endpoint) { return endpoint["enabled"].get<bool>(); }));
    CHECK(infoJson["api"]["metadataValid"].get<bool>());
    CHECK(infoJson["api"]["metadataErrors"].empty());

}

TEST_CASE("API JSON serialization covers jobs and database shapes")
{
    JobSnapshot job;
    job.id = "job-1";
    job.type = "mosaic";
    job.state = JobState::Succeeded;
    job.result = ServiceResult::success("done");
    job.inputPath = "in.jpg";
    job.outputPath = "out.jpg";
    job.createdAt = std::chrono::system_clock::time_point{} + std::chrono::seconds(10);
    job.startedAt = std::chrono::system_clock::time_point{} + std::chrono::seconds(12);
    job.finishedAt = std::chrono::system_clock::time_point{} + std::chrono::seconds(17);
    auto jobJson = jobSnapshotToJson(job);
    CHECK(jobJson["id"].get<std::string>() == "job-1");
    CHECK(jobJson["type"].get<std::string>() == "mosaic");
    CHECK(jobJson["state"].get<std::string>() == "succeeded");
    CHECK(jobJson["ok"].get<bool>());
    CHECK(jobJson["inputPath"].get<std::string>() == "in.jpg");
    CHECK(jobJson["outputPath"].get<std::string>() == "out.jpg");
    CHECK(jobJson["createdAt"].get<int64_t>() == 10);
    CHECK(jobJson["startedAt"].get<int64_t>() == 12);
    CHECK(jobJson["finishedAt"].get<int64_t>() == 17);

    DatabaseUsage usage;
    usage.empty = false;
    usage.total = 3;
    usage.unusedCount = 1;
    usage.top.push_back({2, 5, 80});
    usage.unusedPreview.push_back({3, "unused.jpg"});
    auto usageJson = databaseUsageToJson(usage);
    CHECK(usageJson["total"].get<int>() == 3);
    CHECK(usageJson["top"][0]["tiles"].get<int>() == 80);
    CHECK(usageJson["unusedPreview"][0]["filePath"].get<std::string>() == "unused.jpg");
}

TEST_CASE("API JSON response envelopes are shared")
{
    JobSnapshot job;
    job.id = "job-42";
    job.type = "build";
    job.state = JobState::Running;
    job.result = ServiceResult::success("running");

    auto jobEnvelope = apiJobJson(job);
    CHECK(jobEnvelope["ok"].get<bool>());
    CHECK(jobEnvelope["job"]["id"].get<std::string>() == "job-42");

    auto jobError = apiJobErrorJson("only queued jobs can be canceled", job);
    CHECK_FALSE(jobError["ok"].get<bool>());
    CHECK(jobError["message"].get<std::string>() == "only queued jobs can be canceled");
    CHECK(jobError["job"]["state"].get<std::string>() == "running");

    auto payloadOk = apiPayloadJson(ServiceResult::success("ok"), "usage", nlohmann::json{{"total", 3}});
    CHECK(payloadOk["ok"].get<bool>());
    CHECK(payloadOk["message"].get<std::string>() == "ok");
    CHECK(payloadOk["usage"]["total"].get<int>() == 3);
    CHECK_FALSE(payloadOk.contains("exitCode"));

    auto payloadError = apiPayloadJson(ServiceResult::failure(2, "missing"), "purge", nlohmann::json{{"failedCount", 1}});
    CHECK_FALSE(payloadError["ok"].get<bool>());
    CHECK(payloadError["exitCode"].get<int>() == 2);
    CHECK(payloadError["purge"]["failedCount"].get<int>() == 1);

    auto endpoints = apiEndpointsResponseJson();
    CHECK(endpoints["ok"].get<bool>());
    CHECK(endpoints["endpoints"].is_array());

    auto info = apiInfoResponseJson("MosaicraftWebUI");
    CHECK(info["ok"].get<bool>());
    CHECK(info["info"]["entry"].get<std::string>() == "MosaicraftWebUI");
}

TEST_CASE("API request parser builds mosaic requests")
{
    MosaicRequest request;
    std::string error;

    CHECK(parseMosaicRequestJson(
        R"({"inputPath":"in.jpg","dbPath":"db.sqlite","outputPath":"out.png","quality":95,"writeMode":"stream","deepZoom":true,"useGpu":false,"nativeTileW":90,"nativeTileH":160})",
        request,
        error));

    CHECK(request.inputPath == "in.jpg");
    CHECK(request.dbPath == "db.sqlite");
    CHECK(request.outputPath == "out.png");
    CHECK(request.config.jpegQuality == 95);
    CHECK(request.config.pngCompressionLevel == 6);
    CHECK(request.config.writeMode == "stream");
    CHECK(request.config.outputMode == OutputMode::DeepZoom);
    CHECK(request.config.outputMode != OutputMode::Image);
    CHECK_FALSE(request.config.useGpu);
    CHECK(request.config.nativeTileW == 90);
    CHECK(request.config.nativeTileH == 160);
}

TEST_CASE("API request parser rejects aliases unknown fields duplicates and incorrect types")
{
    for (const auto &body : {
        R"({"input":"x"})", R"({"inputPath":"x","db":"old.db"})",
        R"({"inputPath":"x","cpu":true})", R"({"inputPath":"x","topNrandom":3})",
        R"({"inputPath":"x","tileW":9.0})", R"({"inputPath":"x","useGpu":1})",
        R"({"inputPath":null})", R"({"inputPath":"x","inputPath":"y"})"})
    {
        MosaicRequest request;
        RequestError error;
        CHECK_FALSE(parseMosaicRequestJson(body, request, error));
        CHECK_FALSE(error.empty());
    }
}

TEST_CASE("library benchmark request requires append mode")
{
    std::string error;
    BuildRequest request;
    CHECK_FALSE(parseBuildRequestJson(R"({"inputDir":"photos","benchmark":true})", request, error));
    CHECK(error == "library benchmark is only available in append mode");
    error.clear();
    REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos","appendMode":true,"benchmark":true})", request, error));
    CHECK(request.benchmark);
    CHECK_FALSE(request.resourceMonitor);
}

TEST_CASE("library encoding request keeps defaults and explicit zero compression")
{
    BuildRequest defaults;
    std::string error;
    REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos"})", defaults, error));
    CHECK(defaults.encoding.jpgQuality == 100);
    CHECK_FALSE(defaults.encoding.webpQuality.has_value());
    CHECK(defaults.encoding.pngLevel == 9);
    CHECK_FALSE(buildRequestToJson(defaults).contains("webpQuality"));

    BuildRequest explicitOptions;
    REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos","appendMode":true,"jpgQuality":1,"webpQuality":100,"pngLevel":0})",
                                  explicitOptions, error));
    const auto saved = buildRequestToJson(explicitOptions);
    CHECK(saved.at("jpgQuality") == 1);
    CHECK(saved.at("webpQuality") == 100);
    CHECK(saved.at("pngLevel") == 0);
    BuildRequest restored;
    REQUIRE(parseBuildRequestJson(saved.dump(), restored, error));
    CHECK(restored.encoding.pngLevel == 0);
    CHECK(restored.encoding.webpQuality == 100);

    for (const auto& body : {R"({"inputDir":"photos","jpgQuality":101})",
                              R"({"inputDir":"photos","webpQuality":0})",
                              R"({"inputDir":"photos","pngLevel":10})",
                              R"({"inputDir":"photos","normalizeOnly":true,"pngLevel":0})"})
    {
        RequestError invalid;
        BuildRequest request;
        CHECK_FALSE(parseBuildRequestJson(body, request, invalid));
        CHECK_FALSE(invalid.field.empty());
    }
}

TEST_CASE("API request parser reports invalid fields")
{
    MosaicRequest request;
    std::string error;

    CHECK_FALSE(parseMosaicRequestJson(R"({"writeMode":"invalid","inputPath":"target.png"})", request, error));
    CHECK(error == "writeMode must be auto, stream, or batch");

    error.clear();
    BuildRequest build;
    CHECK_FALSE(parseBuildRequestJson(R"({"threads":"many","inputDir":"photos"})", build, error));
    CHECK(error == "threads must be a number");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"nativeTileW":"90x160bad","inputPath":"target.png"})", request, error));
    CHECK(error == "nativeTileW must be a number");

    error.clear();
    CHECK_FALSE(parseBuildRequestJson(R"({"normalizeWidth":"180xbad","inputDir":"photos"})", build, error));
    CHECK(error == "normalizeWidth must be a number");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"tileW":9.5,"inputPath":"target.png"})", request, error));
    CHECK(error == "tileW must be a number");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"tileW":3,"inputPath":"target.png"})", request, error));
    CHECK(error == "tileW must be at least 4");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"quality":120,"inputPath":"target.png"})", request, error));
    CHECK(error == "quality must be between 1 and 100");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"pngLevel":0,"inputPath":"target.png"})", request, error));
    CHECK(error == "pngLevel must be between 1 and 9");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"colorStrength":0.75,"inputPath":"target.png"})", request, error));
    CHECK(error == "colorStrength must be between 0.000000 and 0.500000");

    error.clear();
    CHECK_FALSE(parseBuildRequestJson(R"({"threads":-1,"inputDir":"photos"})", build, error));
    CHECK(error == "threads must be at least 0");
}

TEST_CASE("API request parser applies database and inspect requests")
{
    std::string error;

    DatabaseUsageRequest usage;
    CHECK(applyDatabaseUsageRequestJson(
        R"({"dbPath":"library.db","limit":5,"showUnused":true})",
        usage,
        error));
    CHECK(usage.dbPath == "library.db");
    CHECK(usage.limit == 5);
    CHECK(usage.showUnused);

    error.clear();
    CHECK_FALSE(applyDatabaseUsageRequestJson(R"({"limit":-1})", usage, error));
    CHECK(error == "limit must be at least 0");

    error.clear();
    InspectRequest inspect;
    CHECK(applyInspectRequestJson(
        R"({"imagePath":"target.jpg","dbPath":"library.db"})",
        inspect,
        error));
    CHECK(inspect.imagePath == "target.jpg");
    CHECK(inspect.dbPath == "library.db");
}

TEST_CASE("Library color buckets retain lightness and chroma at their boundaries")
{
    const std::vector<std::array<double, 3>> samples{
        {0, 132, 128}, {32, 133, 128}, {64, 148, 128}, {255, 173, 128}};
    const auto colors = summarizeColors(samples);
    CHECK(colors.total == 4);
    CHECK(colors.gray == 1);
    CHECK(colors.grayLightness[0] == 1);
    CHECK(colors.hue[0] == 3);
    CHECK(colors.hueLightness[1] == 1);
    CHECK(colors.hueLightness[2] == 1);
    CHECK(colors.hueLightness[7] == 1);
    CHECK(colors.hueChroma[0] == 1);
    CHECK(colors.hueChroma[1] == 1);
    CHECK(colors.hueChroma[2] == 1);

    DatabaseRequest request;
    std::string error;
    REQUIRE(parseDatabaseRequestApi({{"neutralChroma", "10"}}, "{}", request, error));
    CHECK(summarizeColors(samples, request.neutralChroma).gray == 2);
    CHECK_FALSE(parseDatabaseRequestApi({}, R"({"neutralChroma":21})", request, error));
}

TEST_CASE("API request parser accepts disjoint query fields and rejects duplicate sources")
{
    std::string error;
    DatabaseUsageRequest usage;
    REQUIRE(parseDatabaseUsageRequestApi({{"dbPath", "query.db"}}, R"({"limit":12,"showUnused":false})", usage, error));
    CHECK(usage.dbPath == "query.db");
    CHECK(usage.limit == 12);
    CHECK_FALSE(usage.showUnused);
    error.clear();
    CHECK_FALSE(parseDatabaseUsageRequestApi({{"dbPath", "query.db"}}, R"({"dbPath":"body.db"})", usage, error));
}

TEST_CASE("API request parser accepts canonical query keys from metadata")
{
    std::string error;

    DatabaseUsageRequest usage;
    CHECK(parseDatabaseUsageRequestApi(
        {{"dbPath", "canonical.db"}, {"limit", "2"}, {"showUnused", "true"}},
        "",
        usage,
        error));
    CHECK(usage.dbPath == "canonical.db");
    CHECK(usage.limit == 2);
    CHECK(usage.showUnused);

    DatabaseUsageExportRequest exportRequest;
    CHECK(parseDatabaseUsageExportRequestApi(
        {{"dbPath", "export.db"}, {"outputDir", "used"}, {"confirm", "true"}},
        "",
        exportRequest,
        error));
    CHECK(exportRequest.dbPath == "export.db");
    CHECK(exportRequest.outputDir == "used");
    CHECK(exportRequest.confirm);

    InspectRequest inspect;
    CHECK(parseInspectRequestApi(
        {{"imagePath", "target.jpg"}, {"dbPath", "library.db"}},
        "",
        inspect,
        error));
    CHECK(inspect.imagePath == "target.jpg");
    CHECK(inspect.dbPath == "library.db");
}

TEST_CASE("API request parser rejects invalid query values")
{
    std::string error;

    DatabaseUsageRequest usage;
    CHECK_FALSE(parseDatabaseUsageRequestApi(
        {{"dbPath", "usage.db"}, {"limit", "bad"}},
        "",
        usage,
        error));
    CHECK(error == "limit must be a number");

    error.clear();
    CHECK_FALSE(parseDatabaseUsageRequestApi({{"dbPath", "usage.db"}, {"limit", "-1"}}, "", usage, error));
    CHECK(error == "limit must be at least 0");

    error.clear();
    CHECK_FALSE(parseDatabaseUsageRequestApi(
        {{"dbPath", "usage.db"}, {"showUnused", "maybe"}},
        "",
        usage,
        error));
    CHECK(error == "showUnused must be a boolean");

    DatabaseUsageExportRequest exportRequest;
    error.clear();
    CHECK_FALSE(parseDatabaseUsageExportRequestApi(
        {{"dbPath", "usage.db"}, {"outputDir", "used"}, {"confirm", "maybe"}},
        "",
        exportRequest,
        error));
    CHECK(error == "confirm must be a boolean");

    DatabasePurgeRequest purge;
    error.clear();
    CHECK_FALSE(parseDatabasePurgeRequestApi(
        {{"dbPath", "purge.db"}, {"dryRun", "sometimes"}},
        "",
        purge,
        error));
    CHECK(error == "dryRun must be a boolean");
}

TEST_CASE("API handlers expose discovery and health without HTTP")
{
    auto info = apiInfo("MosaicraftWebUI");
    CHECK(info.status == 200);
    CHECK(info.body["ok"].get<bool>());
    CHECK(info.body["info"]["entry"].get<std::string>() == "MosaicraftWebUI");

    auto endpoints = apiEndpoints();
    CHECK(endpoints.status == 200);
    CHECK(endpoints.body["ok"].get<bool>());
    auto legacy = std::find_if(endpoints.body["endpoints"].begin(), endpoints.body["endpoints"].end(),
        [](const nlohmann::json& endpoint) { return endpoint["path"] == "/api/run"; });
    CHECK(legacy == endpoints.body["endpoints"].end());

    auto ping = apiPing();
    CHECK(ping.status == 200);
    CHECK(ping.body["ok"].get<bool>());
    CHECK(ping.body["message"].get<std::string>() == "pong");

}

TEST_CASE("API request dispatcher routes operations without HTTP")
{
    JobManager manager(false);

    auto ping = handleApiRequest(apiRequest(ApiOperation::Ping), manager);
    CHECK(ping.status == 200);
    CHECK(ping.body["message"].get<std::string>() == "pong");

    auto info = handleApiRequest(apiInfoRequest("MosaicraftWebUI"), manager);
    CHECK(info.status == 200);
    CHECK(info.body["info"]["entry"].get<std::string>() == "MosaicraftWebUI");

    auto submitted = handleApiRequest(
        apiBodyRequest(ApiOperation::SubmitBuildJob,
            R"({"inputDir":"__unused_dispatch_input__","outputDir":"__unused_dispatch_output__"})"),
        manager);
    CHECK(submitted.status == 202);
    std::string jobId = submitted.body["job"]["id"].get<std::string>();

    auto fetched = handleApiRequest(apiJobRequest(ApiOperation::GetJob, jobId), manager);
    CHECK(fetched.status == 200);
    CHECK(fetched.body["job"]["type"].get<std::string>() == "build");

    auto badUsage = handleApiRequest(
        apiQueryRequest(ApiOperation::DatabaseUsage,
            {{"dbPath", "__dispatch_status_test__.db"}},
            R"({"limit":"bad"})"),
        manager);
    CHECK(badUsage.status == 400);
    CHECK(badUsage.body["message"].get<std::string>() == "limit must be a number");
}

TEST_CASE("API request factories set semantic fields")
{
    ApiRequestContext context;
    context.query = {{"dbPath", "library.db"}};
    context.body = "body";
    context.id = "job-1";
    context.entryName = "MosaicraftWebUI";

    auto operation = apiOperationRequest(ApiOperation::DatabaseUsage, std::move(context));
    CHECK(operation.operation == ApiOperation::DatabaseUsage);
    CHECK(operation.query.at("dbPath") == "library.db");
    CHECK(operation.body == "body");
    CHECK(operation.id == "job-1");
    CHECK(std::string(operation.entryName) == "MosaicraftWebUI");

    auto body = apiBodyRequest(ApiOperation::Mosaic, "body");
    CHECK(body.operation == ApiOperation::Mosaic);
    CHECK(body.body == "body");

    auto query = apiQueryRequest(ApiOperation::DatabaseUsage, {{"dbPath", "library.db"}}, "json");
    CHECK(query.operation == ApiOperation::DatabaseUsage);
    CHECK(query.query.at("dbPath") == "library.db");
    CHECK(query.body == "json");

    auto job = apiJobRequest(ApiOperation::CancelJob, "job-1");
    CHECK(job.operation == ApiOperation::CancelJob);
    CHECK(job.id == "job-1");

    auto info = apiInfoRequest("MosaicraftWebUI");
    CHECK(info.operation == ApiOperation::Info);
    CHECK(std::string(info.entryName) == "MosaicraftWebUI");
}

TEST_CASE("API endpoint request factory applies endpoint context")
{
    auto endpoints = apiEndpointMetadata();
    auto findEndpoint = [&](const std::string& path) {
        return std::find_if(endpoints.begin(), endpoints.end(),
            [&](const ApiEndpointMetadata& endpoint) { return endpoint.path == path; });
    };

    auto infoEndpoint = findEndpoint("/api/info");
    REQUIRE(infoEndpoint != endpoints.end());
    ApiRequestContext infoContext;
    infoContext.entryName = "CustomEntry";
    auto info = apiEndpointRequest(*infoEndpoint, std::move(infoContext));
    CHECK(info.operation == ApiOperation::Info);
    CHECK(std::string(info.entryName) == "CustomEntry");

    auto usageEndpoint = findEndpoint("/api/db/usage");
    REQUIRE(usageEndpoint != endpoints.end());
    ApiRequestContext usageContext;
    usageContext.query = {{"dbPath", "library.db"}};
    usageContext.body = R"({"limit":3,"inputPath":"target.png"})";
    auto usage = apiEndpointRequest(*usageEndpoint, std::move(usageContext));
    CHECK(usage.operation == ApiOperation::DatabaseUsage);
    CHECK(usage.query.at("dbPath") == "library.db");
    CHECK(usage.body == R"({"limit":3,"inputPath":"target.png"})");

    auto jobEndpoint = findEndpoint("/api/jobs/{id}");
    REQUIRE(jobEndpoint != endpoints.end());
    ApiRequestContext jobContext;
    jobContext.id = "job-7";
    auto job = apiEndpointRequest(*jobEndpoint, std::move(jobContext));
    CHECK(job.operation == ApiOperation::GetJob);
    CHECK(job.id == "job-7");
}

TEST_CASE("API operation query keys are centralized")
{
    auto usageKeyList = apiQueryKeyList(ApiOperation::DatabaseUsage);
    CHECK(usageKeyList == std::vector<std::string>{"dbPath", "limit", "showUnused", "sort"});

    auto usageKeys = apiQueryKeys(ApiOperation::DatabaseUsage);
    CHECK(std::find(usageKeys.begin(), usageKeys.end(), std::string("dbPath")) != usageKeys.end());
    CHECK(std::find(usageKeys.begin(), usageKeys.end(), std::string("limit")) != usageKeys.end());
    CHECK(std::find(usageKeys.begin(), usageKeys.end(), std::string("showUnused")) != usageKeys.end());

    auto exportKeys = apiQueryKeys(ApiOperation::DatabaseUsageExport);
    CHECK(std::find(exportKeys.begin(), exportKeys.end(), std::string("outputDir")) != exportKeys.end());
    CHECK(std::find(exportKeys.begin(), exportKeys.end(), std::string("confirm")) != exportKeys.end());

    auto inspectKeys = apiQueryKeys(ApiOperation::Inspect);
    CHECK(std::find(inspectKeys.begin(), inspectKeys.end(), std::string("imagePath")) != inspectKeys.end());
    CHECK(std::find(inspectKeys.begin(), inspectKeys.end(), std::string("dbPath")) != inspectKeys.end());

    CHECK(apiQueryKeys(ApiOperation::Ping).empty());
    CHECK(apiQueryKeyList(ApiOperation::Ping).empty());
    CHECK(apiQueryKeys(ApiOperation::SubmitBuildJob).empty());

    auto acceptedUsageKeys = apiAcceptedQueryKeyList(ApiOperation::DatabaseUsage);
    CHECK(std::find(acceptedUsageKeys.begin(), acceptedUsageKeys.end(), "dbPath") != acceptedUsageKeys.end());
    CHECK(std::find(acceptedUsageKeys.begin(), acceptedUsageKeys.end(), "dbPath") != acceptedUsageKeys.end());
    CHECK(std::find(acceptedUsageKeys.begin(), acceptedUsageKeys.end(), "showUnused") != acceptedUsageKeys.end());
    CHECK(std::find(acceptedUsageKeys.begin(), acceptedUsageKeys.end(), "showUnused") != acceptedUsageKeys.end());

    auto acceptedInspectKeys = apiAcceptedQueryKeyList(ApiOperation::Inspect);
    CHECK(std::find(acceptedInspectKeys.begin(), acceptedInspectKeys.end(), "imagePath") != acceptedInspectKeys.end());
    CHECK(std::find(acceptedInspectKeys.begin(), acceptedInspectKeys.end(), "imagePath") != acceptedInspectKeys.end());

    auto endpoints = apiEndpointMetadata();
    auto usageEndpoint = std::find_if(endpoints.begin(), endpoints.end(),
        [](const ApiEndpointMetadata& endpoint) { return endpoint.operation == ApiOperation::DatabaseUsage; });
    REQUIRE(usageEndpoint != endpoints.end());
    CHECK(usageEndpoint->acceptedQueryKeys == acceptedUsageKeys);
}

TEST_CASE("API endpoint metadata carries dispatch operations")
{
    for (const auto& endpoint : apiEndpointMetadata()) {
        CHECK(std::string(apiOperationName(endpoint.operation)) != "unknown");
        CHECK(std::string(apiRequestShapeName(endpoint.requestShape)) != "unknown");
        CHECK_FALSE(endpoint.methods.empty());
        CHECK_FALSE(endpoint.httpPattern.empty());
        if (endpoint.requestShape == ApiRequestShape::Query || endpoint.requestShape == ApiRequestShape::JobQuery)
        {
            CHECK_FALSE(endpoint.queryKeys.empty());
        }
        else
        {
            CHECK(endpoint.queryKeys.empty());
        }
        auto keys = apiQueryKeys(endpoint.operation);
        if (endpoint.path == "/api/db/usage") {
            CHECK(endpoint.requestShape == ApiRequestShape::Query);
            CHECK(std::find(keys.begin(), keys.end(), std::string("limit")) != keys.end());
        }
        if (endpoint.path == "/api/inspect") {
            CHECK(endpoint.requestShape == ApiRequestShape::Query);
            CHECK(std::find(keys.begin(), keys.end(), std::string("imagePath")) != keys.end());
        }
        if (endpoint.path == "/api/jobs/{id}") {
            CHECK(endpoint.requestShape == ApiRequestShape::JobId);
        }
    }
}

TEST_CASE("API endpoint metadata validation catches contract errors")
{
    CHECK(validateApiEndpointMetadata(apiEndpointMetadata()).empty());
    CHECK(validateApiEndpointMetadata(apiEndpointMetadata()).empty());

    auto endpoints = apiEndpointMetadata();
    endpoints.push_back(endpoints.front());
    auto duplicateErrors = validateApiEndpointMetadata(endpoints);
    CHECK(std::find_if(duplicateErrors.begin(), duplicateErrors.end(),
        [](const std::string& error) {
            return error.find("duplicate API operation") != std::string::npos ||
                   error.find("duplicate API route") != std::string::npos;
        }) != duplicateErrors.end());

    ApiEndpointMetadata bad;
    bad.operation = ApiOperation::Ping;
    bad.requestShape = ApiRequestShape::None;
    bad.methods = {"PATCH"};
    bad.queryKeys = {"dbPath"};
    bad.acceptedQueryKeys = {"other"};
    bad.requiredFields = {"missing"};
    bad.successStatus = 500;
    bad.errorStatuses = {200};
    bad.errorShapes = {"unknown"};
    bad.errorResponses = {{200, "missing", "payload"}};
    auto badErrors = validateApiEndpointMetadata({bad});
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("unsupported method") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("empty path") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("non-query endpoint has queryKeys") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("non-success successStatus") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("non-error errorStatus") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("unsupported errorShape") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("non-error errorResponse status") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("errorResponses shape missing") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("errorResponses key missing") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("non-query endpoint has acceptedQueryKeys") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("acceptedQueryKeys missing query key") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("required field is not listed") != std::string::npos; }) != badErrors.end());
}

TEST_CASE("API response contract validation matches handlers")
{
    auto endpoints = apiEndpointMetadata();
    auto findEndpoint = [&](ApiOperation operation) {
        return std::find_if(endpoints.begin(), endpoints.end(),
            [&](const ApiEndpointMetadata& endpoint) { return endpoint.operation == operation; });
    };

    JobManager manager(false);

    auto pingEndpoint = findEndpoint(ApiOperation::Ping);
    REQUIRE(pingEndpoint != endpoints.end());
    CHECK(validateApiResponseContract(*pingEndpoint, apiPing()).empty());

    auto mosaicEndpoint = findEndpoint(ApiOperation::SubmitMosaicJob);
    REQUIRE(mosaicEndpoint != endpoints.end());
    auto badMosaic = apiSubmitMosaicJob(R"({"writeMode":"invalid","inputPath":"target.png"})", manager);
    CHECK(badMosaic.status == 400);
    CHECK(validateApiResponseContract(*mosaicEndpoint, badMosaic).empty());
    auto syncEndpoint = findEndpoint(ApiOperation::Mosaic);
    REQUIRE(syncEndpoint != endpoints.end());
    auto sync = apiMosaic(R"({"inputPath":"__missing_target__.png"})", manager);
    CHECK(sync.status == 400);
    CHECK_FALSE(sync.body.contains("job"));
    CHECK(validateApiResponseContract(*syncEndpoint, sync).empty());

    auto buildEndpoint = findEndpoint(ApiOperation::SubmitBuildJob);
    REQUIRE(buildEndpoint != endpoints.end());
    auto build = apiSubmitBuildJob(
        R"({"inputDir":"__contract_input__","outputDir":"__contract_output__"})",
        manager);
    CHECK(build.status == 202);
    CHECK(validateApiResponseContract(*buildEndpoint, build).empty());
    std::string jobId = build.body["job"]["id"].get<std::string>();

    auto cancelEndpoint = findEndpoint(ApiOperation::CancelJob);
    REQUIRE(cancelEndpoint != endpoints.end());
    auto canceled = apiCancelJob(jobId, manager);
    CHECK(canceled.status == 200);
    CHECK(validateApiResponseContract(*cancelEndpoint, canceled).empty());
    auto cancelAgain = apiCancelJob(jobId, manager);
    CHECK(cancelAgain.status == 409);
    CHECK(validateApiResponseContract(*cancelEndpoint, cancelAgain).empty());

    auto getEndpoint = findEndpoint(ApiOperation::GetJob);
    REQUIRE(getEndpoint != endpoints.end());
    auto missing = apiGetJob("missing", manager);
    CHECK(missing.status == 404);
    CHECK(validateApiResponseContract(*getEndpoint, missing).empty());

    auto exportEndpoint = findEndpoint(ApiOperation::DatabaseUsageExport);
    REQUIRE(exportEndpoint != endpoints.end());
    auto missingExportConfirm = apiDatabaseUsageExport(
        {{"dbPath", "__contract_status_test__.db"}, {"output", "__contract_export__"}},
        "");
    CHECK(missingExportConfirm.status == 400);
    CHECK(validateApiResponseContract(*exportEndpoint, missingExportConfirm).empty());

    auto purgeEndpoint = findEndpoint(ApiOperation::DatabasePurge);
    REQUIRE(purgeEndpoint != endpoints.end());
    auto badPurge = apiDatabasePurge(
        {{"dbPath", "__contract_status_test__.db"}},
        R"({"dryRun":"no"})");
    CHECK(badPurge.status == 400);
    CHECK(validateApiResponseContract(*purgeEndpoint, badPurge).empty());

    ApiResponse undeclared{418, apiErrorJson("teapot")};
    auto undeclaredErrors = validateApiResponseContract(*pingEndpoint, undeclared);
    CHECK(std::find_if(undeclaredErrors.begin(), undeclaredErrors.end(),
        [](const std::string& error) {
            return error.find("not declared") != std::string::npos;
        }) != undeclaredErrors.end());

    ApiResponse missingPayload{409, {{"ok", false}}};
    auto shapeErrors = validateApiResponseContract(*cancelEndpoint, missingPayload);
    CHECK(std::find_if(shapeErrors.begin(), shapeErrors.end(),
        [](const std::string& error) {
            return error.find("shape does not match") != std::string::npos;
        }) != shapeErrors.end());
}

TEST_CASE("API handlers expose structured jobs without HTTP")
{
    JobManager manager(false);

    auto badMosaic = apiSubmitMosaicJob(R"({"writeMode":"invalid","inputPath":"target.png"})", manager);
    CHECK(badMosaic.status == 400);
    CHECK_FALSE(badMosaic.body["ok"].get<bool>());
    CHECK(badMosaic.body["message"].get<std::string>() == "writeMode must be auto, stream, or batch");

    auto submitted = apiSubmitBuildJob(
        R"({"inputDir":"__unused_input_for_api_handler_test__","outputDir":"__unused_output_for_api_handler_test__"})",
        manager);
    CHECK(submitted.status == 202);
    CHECK(submitted.body["ok"].get<bool>());
    std::string jobId = submitted.body["job"]["id"].get<std::string>();

    auto fetched = apiGetJob(jobId, manager);
    CHECK(fetched.status == 200);
    CHECK(fetched.body["job"]["type"].get<std::string>() == "build");

    auto listed = apiListJobs(manager);
    CHECK(listed.status == 200);
    CHECK(listed.body["jobs"].is_array());
    CHECK(listed.body["jobs"].size() == 1);

    auto canceled = apiCancelJob(jobId, manager);
    CHECK(canceled.status == 200);
    CHECK(canceled.body["job"]["state"].get<std::string>() == "canceled");

    auto missing = apiGetJob("missing", manager);
    CHECK(missing.status == 404);
    CHECK_FALSE(missing.body["ok"].get<bool>());

    auto cleared = apiClearFinishedJobs(manager);
    CHECK(cleared.status == 200);
    CHECK(cleared.body["removed"].get<int>() == 1);
}

TEST_CASE("API handlers centralize database and inspect status mapping")
{
    auto badUsage = apiDatabaseUsage(
        {{"dbPath", "__api_handler_status_test__.db"}},
        R"({"limit":"bad"})");
    CHECK(badUsage.status == 400);
    CHECK_FALSE(badUsage.body["ok"].get<bool>());
    CHECK(badUsage.body["message"].get<std::string>() == "limit must be a number");

    auto badUsageQuery = apiDatabaseUsage(
        {{"dbPath", "__api_handler_status_test__.db"}, {"limit", "bad"}},
        "");
    CHECK(badUsageQuery.status == 400);
    CHECK_FALSE(badUsageQuery.body["ok"].get<bool>());
    CHECK(badUsageQuery.body["message"].get<std::string>() == "limit must be a number");

    auto missingExportConfirm = apiDatabaseUsageExport(
        {{"dbPath", "__api_handler_status_test__.db"}, {"outputDir", "__unused_export__"}},
        "");
    CHECK(missingExportConfirm.status == 400);
    CHECK_FALSE(missingExportConfirm.body["ok"].get<bool>());
    CHECK(missingExportConfirm.body["export"]["outputDir"].get<std::string>() == "__unused_export__");

    auto badPurge = apiDatabasePurge(
        {{"dbPath", "__api_handler_status_test__.db"}},
        R"({"dryRun":"no"})");
    CHECK(badPurge.status == 400);
    CHECK_FALSE(badPurge.body["ok"].get<bool>());
    CHECK(badPurge.body["message"].get<std::string>() == "dryRun must be a boolean");

    auto badPurgeQuery = apiDatabasePurge(
        {{"dbPath", "__api_handler_status_test__.db"}, {"dryRun", "maybe"}},
        "");
    CHECK(badPurgeQuery.status == 400);
    CHECK_FALSE(badPurgeQuery.body["ok"].get<bool>());
    CHECK(badPurgeQuery.body["message"].get<std::string>() == "dryRun must be a boolean");

    auto badInspect = apiInspect({}, R"({"imagePath":123})");
    CHECK(badInspect.status == 400);
    CHECK_FALSE(badInspect.body["ok"].get<bool>());
    CHECK(badInspect.body["message"].get<std::string>() == "imagePath must be a string");
}

TEST_CASE("JobManager can cancel queued jobs and clear finished jobs")
{
    JobManager manager(false);

    BuildRequest request;
    request.inputDir = "__unused_input_for_job_test__";
    request.outputDir = "__unused_output_for_job_test__";
    request.allowPrompt = false;

    const std::string jobId = manager.submitBuild(request);

    JobSnapshot canceled;
    CHECK(manager.cancelQueuedJob(jobId, canceled));
    CHECK(canceled.id == jobId);
    CHECK(canceled.state == JobState::Canceled);

    CHECK(manager.clearFinishedJobs() == 1);

    JobSnapshot afterClear;
    CHECK_FALSE(manager.getJob(jobId, afterClear));
}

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

TEST_CASE("ANN SIMD dispatch preserves the four-lane baseline result")
{
#if defined(_M_X64) || defined(__x86_64__)
    using namespace mosaicraft::compute;
    const auto accelerated = acceleratedAnnDistance();
    if (!cv::checkHardwareSupport(CV_CPU_AVX2))
    {
        CHECK(accelerated == nullptr);
        return;
    }
    const auto expected = cv::checkHardwareSupport(CV_CPU_AVX512_SKX) ? avx512AnnDistance : avx2AnnDistance;
    REQUIRE(accelerated == expected);
    constexpr size_t dim = mosaicraft::FeatureIndex::kDimension;
    hnswlib::L2Space baseline(dim);
    const auto distance = baseline.get_dist_func();
    std::array<float, dim> left{}, right{};
    std::mt19937 rng(42);
    std::uniform_real_distribution<float> feature(0.0f, 1.0f);
    for (int trial = 0; trial < 64; ++trial)
    {
        for (size_t i = 0; i < dim; ++i)
        {
            left[i] = feature(rng);
            right[i] = feature(rng);
        }
        CHECK(accelerated(left.data(), right.data(), &dim) == distance(left.data(), right.data(), &dim));
    }
#endif
}

TEST_CASE("ANN cache validates features and parallel queries preserve ordering")
{
    std::vector<ImageRecord> records(32);
    for (int i = 0; i < 32; ++i)
    {
        records[i].id = i * 3 + 1;
        records[i].avgL = i * 7;
        records[i].gridLab.assign(192, static_cast<float>(i));
    }
    FeatureIndex index;
    REQUIRE(index.build(records));
    CHECK(index.dimension() == 196);
    CHECK(index.visitedTableBytes() == records.size() * sizeof(hnswlib::vl_type));
    std::vector<float> query;
    buildTileVector(10, 0, 0, records[2].gridLab, {}, 0, {}, query);
    std::vector<float> queries;
    for (int i = 0; i < 20; ++i)
    {
        queries.insert(queries.end(), query.begin(), query.end());
    }
    CHECK(index.queryBatch(queries, 8, 1) == index.queryBatch(queries, 8, 4));
    WorkerPool pool(2);
    for (int k : {1, 8, 40})
    {
        std::vector<int> direct;
        index.queryBatch(queries, k, direct, pool, true);
        CHECK(direct == index.queryBatch(queries, k, 1));
    }
    const auto directory =
        std::filesystem::temp_directory_path() /
        std::filesystem::u8path("mosaicraft-ann-中文-" +
                                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    const auto path = directory / "lib.ann196";
    const std::string cache = pathToUtf8(path);
    REQUIRE(index.save(cache));
    FeatureIndex loaded;
    REQUIRE(loaded.load(cache, 196, records));
    CHECK(loaded.visitedTableBytes() == index.visitedTableBytes());
    CHECK(loaded.queryBatch(queries, 8, 2) == index.queryBatch(queries, 8, 1));
    // 使用次数重排数据库行后，命中常驻图也必须翻译到本次任务的行号。
    bool hot = false;
    std::reverse(records.begin(), records.end());
    REQUIRE(loaded.load(cache, 196, records, &hot));
    CHECK(hot);
    FeatureIndex fresh;
    REQUIRE(fresh.load(cache, 196, records));
    CHECK(loaded.queryBatch(queries, 8, 1) == fresh.queryBatch(queries, 8, 1));
    CHECK_FALSE(loaded.load(cache, 708, records));
    records[0].avgL += 1;
    CHECK_FALSE(loaded.load(cache, 196, records, &hot));
    records[0].avgL -= 1;
    records[0].id += 1000;
    CHECK_FALSE(loaded.load(cache, 196, records, &hot));
    records[0].id -= 1000;
    {
        std::ofstream corrupt(path, std::ios::binary | std::ios::app);
        corrupt << 'x';
    }
    CHECK_FALSE(loaded.load(cache, 196, records, &hot));
    std::filesystem::remove(path);
    std::filesystem::remove(std::filesystem::u8path(cache + ".meta"));
    std::filesystem::remove(directory);
}

TEST_CASE("bruteforce removal preserves moved labels and removes the last label")
{
    hnswlib::L2Space space(2);
    hnswlib::BruteforceSearch<float> index(&space, 3);
    float point[2] = {};
    index.addPoint(point, 10);
    index.addPoint(point, 20);
    index.addPoint(point, 30);
    index.removePoint(10);
    CHECK(index.searchKnn(point, 3).size() == 2);
    index.removePoint(30);
    CHECK(index.searchKnn(point, 3).top().second == 20);
    index.removePoint(20);
    CHECK(index.searchKnn(point, 3).empty());
}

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

TEST_CASE("portable render request preserves appearance overrides and rejects matching options")
{
    ProjectRequest request;
    RequestError error;
    REQUIRE(parseProjectRequestJson(R"({"projectPath":"artwork/index.html","outputPath":"result.PNG",
        "brightnessJitter":0.04,"overlayStrength":0.2,"seed":42,"threads":1,"benchmark":true})",
                                    ApiOperation::SubmitRenderJob, request, error));
    CHECK(request.config.outputMode == OutputMode::Image);
    CHECK(request.config.colorAdjust);
    CHECK(request.jitterExplicit);
    CHECK(request.blendExplicit);
    CHECK_FALSE(request.outputTileExplicit);
    const auto serialized = projectRequestToJson(request);
    CHECK(serialized.at("benchmark") == true);
    CHECK(serialized.at("pngLevel") == 6);
    for (auto mode : {OutputMode::Image, OutputMode::Html, OutputMode::DeepZoom, OutputMode::Tiles})
    {
        ProjectRequest saved;
        saved.projectPath = "artwork";
        saved.outputPath = "result";
        saved.config.outputMode = mode;
        ProjectRequest restored;
        auto fields = projectRequestToJson(saved);
        fields.erase("deep");
        if (mode == OutputMode::Image)
        {
            fields["pngLevel"] = 1;
        }
        REQUIRE(parseProjectRequestJson(fields.dump(), ApiOperation::SubmitRenderJob, restored, error));
        CHECK(restored.config.pngCompressionLevel == (mode == OutputMode::Image ? 1 : 6));
    }
    for (const auto *body :
         {R"({"projectPath":"artwork","outputPath":"result.png","tileW":9})",
          R"({"projectPath":"artwork","outputPath":"result.png","backend":"cuda"})",
          R"({"projectPath":"artwork","outputPath":"result.png","nativeTileW":180})",
          R"({"projectPath":"artwork","outputPath":"folder"})",
          R"({"projectPath":"artwork","outputPath":"folder","outputMode":"html","brightnessJitter":0.1})",
          R"({"projectPath":"artwork","outputPath":"folder","outputMode":"html","quality":90})"})
    {
        ProjectRequest invalid;
        CHECK_FALSE(parseProjectRequestJson(body, ApiOperation::SubmitRenderJob, invalid, error));
    }
}

TEST_CASE("ZIP64 counts and large offsets use a bounded counting sink")
{
    struct Sink
    {
        uint64_t end = 0;
        bool zip64 = false;
    };
    for (const uint64_t initial : {uint64_t(0), uint64_t(1) << 32})
    {
        Sink sink;
        mz_zip_archive archive{};
        archive.m_pIO_opaque = &sink;
        archive.m_pWrite = [](void *opaque, mz_uint64 offset, const void *data, size_t size) -> size_t
        {
            auto &sink = *static_cast<Sink *>(opaque);
            sink.end = std::max(sink.end, offset + size);
            if (size >= 4)
            {
                const auto *bytes = static_cast<const unsigned char *>(data);
                sink.zip64 = sink.zip64 || (bytes[0] == 0x50 && bytes[1] == 0x4b && bytes[2] == 6 && bytes[3] == 6);
            }
            return size;
        };
        REQUIRE(mz_zip_writer_init_v2(&archive, initial, MZ_ZIP_FLAG_WRITE_ZIP64));
        const int entries = initial ? 1 : 65536;
        for (int index = 0; index < entries; ++index)
        {
            const auto name = "project/" + std::to_string(index);
            REQUIRE(mz_zip_writer_add_mem(&archive, name.c_str(), nullptr, 0, MZ_NO_COMPRESSION));
        }
        REQUIRE(mz_zip_writer_finalize_archive(&archive));
        CHECK(archive.m_total_files == entries);
        CHECK(sink.zip64);
        CHECK(sink.end > initial);
        CHECK(sink.end - initial < 16 * 1024 * 1024);
        REQUIRE(mz_zip_writer_end(&archive));
    }
}
#include "test_portable.inc"

TEST_CASE("target feature scratch matches reference on strided tiles and SIMD tails")
{
    for (int width : {1, 9, 17, 18, 33, 180})
    {
        cv::Mat parent(33, width + 4, CV_8UC3);
        cv::randu(parent, 0, 256);
        const auto roi = parent(cv::Rect(2, 1, width, 31));
        std::array<float, 192> grid;
        const auto mean = mosaicraft::detail::gridAndMean(roi, grid.data());
        std::array<float, 192> columns;
        CHECK(cv::norm(mean - mosaicraft::detail::gridAndMeanByColumns(roi, columns.data())) == 0.0);
        CHECK(columns == grid);
        CHECK(cv::norm(mean - cv::mean(roi)) == 0.0);
        const auto ref = mosaicraft::computeGrid8x8FromLab(roi);
        CHECK(std::equal(grid.begin(), grid.end(), ref.begin()));
        cv::Mat grayParent;
        cv::cvtColor(parent, grayParent, cv::COLOR_BGR2GRAY);
        const auto gray = grayParent(cv::Rect(2, 1, width, 31));
        const auto hist = mosaicraft::computeLBPHistogramFromGray(gray);
        for (bool simd : {false, true})
        {
            std::array<float, 256> result;
            mosaicraft::detail::lbpInto(gray, result.data(), simd);
            CHECK(std::equal(result.begin(), result.end(), hist.begin()));
        }
    }
}

TEST_CASE("column grid sums are exact at the 16-bit limit and fallback sizes")
{
    for (auto size : {cv::Size(512, 2056), cv::Size(513, 9), cv::Size(9, 2057), cv::Size(180, 320)})
    {
        const cv::Mat white(size, CV_8UC3, cv::Scalar::all(255));
        std::array<float, 192> grid, columns;
        const auto reference = mosaicraft::detail::gridAndMean(white, grid.data());
        CHECK(cv::norm(reference - mosaicraft::detail::gridAndMeanByColumns(white, columns.data())) == 0.0);
        CHECK(columns == grid);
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


#if MOSAICRAFT_SMART_CROP
TEST_CASE("smart crop ranks complete faces before foreground and limits camera moves")
{
    using namespace mosaicraft;
    const cv::Size image(400, 200), target(100, 200);
    SmartCropAnalysis analysis;
    analysis.foreground = cv::Mat::zeros(20, 40, CV_32F);
    analysis.foreground(cv::Rect(0, 0, 10, 20)).setTo(1.f);
    CHECK(chooseSmartCrop(image, target, analysis).roi.x == 0);

    analysis.faces = {cv::Rect2d(0.75, 0.20, 0.14, 0.50), cv::Rect2d(0.66, 0.20, 0.07, 0.44)};
    const auto group = chooseSmartCrop(image, target, analysis);
    CHECK(group.faceFound);
    CHECK_FALSE(group.mainFaceClipped);
    CHECK((group.roi & cv::Rect(264, 40, 28, 88)) == cv::Rect(264, 40, 28, 88));
    CHECK((group.roi & cv::Rect(300, 40, 56, 100)) == cv::Rect(300, 40, 56, 100));

    analysis.faces = {cv::Rect2d(0.55, 0.20, 0.40, 0.50)};
    const auto large = chooseSmartCrop(image, target, analysis);
    CHECK(large.mainFaceClipped);
    CHECK(large.roi.x == 220);

    analysis.faces.clear();
    analysis.foreground.setTo(0.50f);
    analysis.foreground(cv::Rect(0, 0, 10, 20)).setTo(0.56f);
    CHECK(chooseSmartCrop(image, target, analysis).roi.x == 150);
    analysis.foreground = analysis.foreground.t();
    analysis.foreground.setTo(0.f);
    analysis.foreground(cv::Rect(0, 30, 20, 10)).setTo(1.f);
    CHECK(chooseSmartCrop(cv::Size(200, 400), cv::Size(200, 100), analysis).roi.y == 300);
}

TEST_CASE("anime crop protects the face while allowing bounded loss of headroom")
{
    using namespace mosaicraft;
    const cv::Size image(200, 400), target(200, 100);
    SmartCropAnalysis analysis;
    analysis.faces.emplace_back(0.30, 0.25, 0.20, 0.10);
    analysis.foreground = cv::Mat::zeros(40, 20, CV_32F);
    analysis.foreground.rowRange(14, 30).setTo(1.f);
    analysis.mode = CropMode::SmartReal;
    CHECK(chooseSmartCrop(image, target, analysis).roi.y == 96);

    analysis.mode = CropMode::SmartAnime;
    const cv::Rect head(22, 66, 116, 78);
    const auto anime = chooseSmartCrop(image, target, analysis);
    const cv::Rect face(60, 100, 40, 40);
    CHECK((anime.roi & face) == face);
    CHECK((anime.roi & head).height == 59);
    CHECK(anime.roi.y == 85);

    // Below the 75% goal the window still keeps as much of the head as possible.
    const auto narrow = chooseSmartCrop(image, cv::Size(200, 55), analysis);
    CHECK((narrow.roi & face) == face);
    CHECK((narrow.roi & head).height == 55);

    analysis.faces.front() = cv::Rect2d(0.70, 0.20, 0.125, 0.20);
    analysis.foreground = analysis.foreground.t();
    CHECK(chooseSmartCrop(cv::Size(400, 200), cv::Size(100, 200), analysis).roi.x == 255);

    // With no heatmap the nearest eligible horizontal crop can still trim headroom.
    analysis.faces.front() = cv::Rect2d(0.25, 0.30, 0.10, 0.20);
    analysis.foreground.release();
    CHECK(chooseSmartCrop(cv::Size(400, 200), cv::Size(140, 200), analysis).roi.x == 91);
}
#endif

#if MOSAICRAFT_SMART_CROP_CUDA
TEST_CASE("smart crop retries a temporary GPU failure and confirms recovery on a real image")
{
    using namespace mosaicraft;
    using namespace std::chrono_literals;
    SmartCropCudaRecovery::Clock::time_point now{};
    RuntimeContext runtime(false);
    std::atomic<int> probes{0}, analyses{0};
    SmartCropCudaRecovery recovery({[&]() { ++probes; }, [&](const cv::Mat &, bool overlapModels)
    {
        CHECK(overlapModels == (analyses == 0));
        if (++analyses == 2)
        {
            throw SmartCropError("test_oom", "device out of memory", SmartCropCudaFault::Retryable);
        }
        return SmartCropAnalysis{};
    }, []() {}}, runtime, [&]() { return now; });
    REQUIRE(recovery.initialize());
    CHECK(recovery.tryAnalyze({}, false, true).has_value());
    CHECK_FALSE(recovery.tryAnalyze({}).has_value());
    CHECK(runtime.snapshot().metrics.at("smartCropCudaFallbacks") == 1);
    now += 4s;
    CHECK_FALSE(recovery.tryAnalyze({}).has_value());
    CHECK(probes.load() == 1);
    now += 1s;
    CHECK_FALSE(recovery.tryAnalyze({}).has_value()); // The CPU need not wait for the probe.
    CHECK(runtime.snapshot().metrics.count("smartCropCudaRecoveries") == 0);
    bool recovered = false;
    for (int i = 0; i < 1000 && !recovered; ++i)
    {
        recovered = recovery.tryAnalyze({}).has_value();
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(recovered);
    CHECK(probes.load() == 2);
    CHECK(runtime.snapshot().metrics.at("smartCropCudaRecoveries") == 1);
}

TEST_CASE("smart crop backs off failed probes and stops retrying when a restart is required")
{
    using namespace mosaicraft;
    using namespace std::chrono_literals;
    SmartCropCudaRecovery::Clock::time_point now{};
    RuntimeContext runtime(false);
    int probes = 0;
    SmartCropCudaRecovery recovery({[&]()
    {
        const auto fault = ++probes == 8 ? SmartCropCudaFault::RestartRequired : SmartCropCudaFault::Retryable;
        throw SmartCropError("test_cuda_fault", "CUDA unavailable", fault);
    }, [](const cv::Mat &, bool) { return SmartCropAnalysis{}; }, []() {}}, runtime, [&]() { return now; });
    REQUIRE_FALSE(recovery.initialize());
    int expected = 1;
    for (auto delay : {5s, 10s, 20s, 40s, 60s, 60s, 60s})
    {
        now += delay - 1s;
        CHECK_FALSE(recovery.tryAnalyze({}).has_value());
        CHECK(probes == expected);
        now += 1s;
        CHECK_FALSE(recovery.tryAnalyze({}).has_value());
        recovery.finish();
        CHECK(probes == ++expected);
    }
    now += 100s;
    CHECK_FALSE(recovery.tryAnalyze({}).has_value());
    recovery.finish();
    CHECK(probes == expected);
    CHECK(runtime.snapshot().metrics.at("smartCropCudaFallbacks") == 1);
    CHECK(runtime.snapshot().metrics.count("smartCropCudaRecoveries") == 0);
}

TEST_CASE("smart crop surfaces a model contract error even after the final CPU image")
{
    using namespace mosaicraft;
    using namespace std::chrono_literals;
    SmartCropCudaRecovery::Clock::time_point now{};
    RuntimeContext runtime(false);
    int probes = 0;
    SmartCropCudaRecovery recovery({[&]()
    {
        if (++probes == 1)
        {
            throw SmartCropError("test_cuda_fault", "CUDA unavailable", SmartCropCudaFault::Retryable);
        }
        throw SmartCropError("smart_crop_model", "unexpected tensor shape");
    }, [](const cv::Mat &, bool) { return SmartCropAnalysis{}; }, []() {}}, runtime, [&]() { return now; });
    REQUIRE_FALSE(recovery.initialize());
    now += 5s;
    CHECK_FALSE(recovery.tryAnalyze({}).has_value());
    CHECK_THROWS_WITH(recovery.finish(), "unexpected tensor shape");
}
#endif

TEST_CASE("smart crop requests round-trip for build and normalize")
{
    using namespace mosaicraft;
    BuildRequest request;
    RequestError error;
    REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos","normalizeOnly":true})", request, error));
    CHECK(request.cropMode == CropMode::Center);
    for (const bool normalizeOnly : {false, true})
    {
        for (const auto *mode : {"smart-real", "smart-anime"})
        {
            for (const auto *device : {"auto", "cpu", "cuda"})
            {
                BuildRequest parsed;
                RequestError detail;
                const nlohmann::json body = {{"inputDir", "photos"}, {"normalizeOnly", normalizeOnly},
                                             {"cropMode", mode}, {"cropDevice", device}};
                REQUIRE(parseBuildRequestJson(body.dump(), parsed, detail));
                const auto saved = buildRequestToJson(parsed);
                CHECK(saved.at("cropMode") == mode);
                CHECK(saved.at("cropDevice") == device);
            }
        }
    }
    for (const auto &[mode, device] : {std::pair{"smart-real", "vulkan"}, {"smart-real", "cuda+vulkan"},
                                      {"smart-anime", "vulkan"}, {"smart-anime", "cuda+vulkan"}})
    {
        BuildRequest parsed;
        RequestError detail;
        const nlohmann::json body = {{"inputDir", "photos"}, {"normalizeOnly", true},
                                     {"cropMode", mode}, {"cropDevice", device}};
        REQUIRE(parseBuildRequestJson(body.dump(), parsed, detail));
        CHECK(buildRequestToJson(parsed).at("cropDevice") == device);
    }
    CHECK(buildRequestToJson(request).at("cropMode") == "center");
    {
        BuildRequest parsed;
        RequestError detail;
        REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos","cropMode":"center"})", parsed, detail));
        CHECK(parsed.cropMode == CropMode::Center);
        CHECK_FALSE(buildRequestToJson(parsed).contains("cropMode"));
    }
    for (const auto *body : {R"({"inputDir":"photos","cropMode":"auto"})",
                             R"({"inputDir":"photos","appendMode":true,"cropMode":"center"})",
                             R"({"inputDir":"photos","appendMode":true,"cropMode":"smart-anime"})"})
    {
        BuildRequest parsed;
        RequestError detail;
        CHECK_FALSE(parseBuildRequestJson(body, parsed, detail));
        CHECK(detail.field == "cropMode");
    }
    for (const auto *body : {R"({"inputDir":"photos","normalizeOnly":true,"cropDevice":"cpu"})",
                             R"({"inputDir":"photos","cropDevice":"cuda"})",
                             R"({"inputDir":"photos","cropMode":"smart-real","cropDevice":"vulkan"})",
                             R"({"inputDir":"photos","cropMode":"smart-anime","cropDevice":"cuda+vulkan"})",
                             R"({"inputDir":"photos","normalizeOnly":true,"cropMode":"smart-real","cropDevice":"dual"})"})
    {
        BuildRequest parsed;
        RequestError detail;
        CHECK_FALSE(parseBuildRequestJson(body, parsed, detail));
        CHECK(detail.field == "cropDevice");
    }
    const auto features = apiFeatureList();
    const bool modelsInstalled = smartCropModelsInstalled();
    CHECK((std::find(features.begin(), features.end(), "smart-crop") != features.end()) == modelsInstalled);
    CHECK((std::find(features.begin(), features.end(), "smart-crop-build") != features.end()) == modelsInstalled);
    CHECK((std::find(features.begin(), features.end(), "smart-crop-device-auto") != features.end()) == modelsInstalled);
    CHECK((std::find(features.begin(), features.end(), "smart-crop-cuda") != features.end()) ==
          (modelsInstalled && smartCropCudaAvailable()));
    CHECK((std::find(features.begin(), features.end(), "smart-crop-cuda-sessions") != features.end()) ==
          (modelsInstalled && smartCropCudaSessionsAvailable()));
    constexpr bool vulkan = MOSAICRAFT_SMART_CROP_VULKAN;
    CHECK((std::find(features.begin(), features.end(), "smart-crop-vulkan") != features.end()) ==
          (modelsInstalled && vulkan));
    CHECK((std::find(features.begin(), features.end(), "smart-crop-cuda-vulkan") != features.end()) ==
          (modelsInstalled && vulkan && smartCropCudaAvailable()));
}

TEST_CASE("CUDA crop session options validate and round trip without changing old requests")
{
    using namespace mosaicraft;
    using nlohmann::json;
    const json base{{"inputDir", "photos"}, {"normalizeOnly", true}, {"cropMode", "smart-anime"}};
    BuildRequest old;
    RequestError error;
    REQUIRE(parseBuildRequestJson(base.dump(), old, error));
    CHECK_FALSE(buildRequestToJson(old).contains("cudaSessions"));
    for (const char *mode : {"smart-real", "smart-anime"})
    {
        for (bool normalizeOnly : {false, true})
        {
            for (const json &value : {json("auto"), json(1), json(8)})
            {
                BuildRequest parsed;
                RequestError detail;
                auto request = base;
                request["cropMode"] = mode;
                request["normalizeOnly"] = normalizeOnly;
                request["cudaSessions"] = value;
                if (value == "auto")
                {
                    request["cudaRetune"] = true;
                }
                CHECK(parseBuildRequestJson(request.dump(), parsed, detail) == smartCropCudaSessionsAvailable());
                if (smartCropCudaSessionsAvailable())
                {
                    const auto restored = buildRequestToJson(parsed);
                    CHECK(restored.at("cudaSessions") == value);
                    CHECK(restored.value("cudaRetune", false) == (value == "auto"));
                    BuildRequest replay;
                    REQUIRE(parseBuildRequestJson(restored.dump(), replay, detail));
                    CHECK(replay.cudaSessions == parsed.cudaSessions);
                    CHECK(replay.cropMode == parsed.cropMode);
                    CHECK(replay.normalizeOnly == normalizeOnly);
                }
            }
        }
    }
    for (const json &value : {json(0), json(-1), json(9), json("2"), json(2.5), json(true), json(nullptr)})
    {
        auto request = base;
        request["cudaSessions"] = value;
        BuildRequest parsed;
        RequestError detail;
        CHECK_FALSE(parseBuildRequestJson(request.dump(), parsed, detail));
        CHECK(detail.field == "cudaSessions");
    }
    auto request = base;
    request["cudaSessions"] = 2;
    request["cudaRetune"] = true;
    CHECK_FALSE(parseBuildRequestJson(request.dump(), old, error));
    CHECK(error.field == "cudaRetune");

    request = base;
    request["cropMode"] = "smart-real";
    request["cudaSessions"] = "auto";
    const auto checkInvalidSessions = [](const json &input)
    {
        BuildRequest parsed;
        RequestError detail;
        CHECK_FALSE(parseBuildRequestJson(input.dump(), parsed, detail));
        CHECK(detail.field == "cudaSessions");
    };
    for (const char *device : {"cpu", "vulkan", "cuda+vulkan"})
    {
        request["cropDevice"] = device;
        checkInvalidSessions(request);
    }
    request["cropDevice"] = "cuda";
    BuildRequest strict;
    RequestError strictError;
    CHECK(parseBuildRequestJson(request.dump(), strict, strictError) == smartCropCudaSessionsAvailable());
    request.erase("cropDevice");
    request["cropMode"] = "center";
    checkInvalidSessions(request);
}
