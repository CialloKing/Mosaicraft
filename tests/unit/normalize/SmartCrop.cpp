#include "doctest.h"
#include "core/normalize/crop/SmartCrop.h"
#include "core/runtime/RuntimeContext.h"

#include <atomic>
#include <opencv2/core.hpp>
#include <thread>
#if MOSAICRAFT_SMART_CROP_CUDA
#include "core/normalize/crop/SmartCropCudaRecovery.h"
#endif

using namespace mosaicraft;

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
