#include "doctest.h"
#include "core/normalize/ImageNormalizer.h"
#include "core/normalize/NormalizeService.h"
#include "core/normalize/crop/CudaCropCache.h"
#include "core/normalize/crop/CudaCropPipeline.h"
#include "core/normalize/crop/CudaCropTuning.h"
#include "core/normalize/crop/SmartCrop.h"
#include "core/runtime/ProcessResources.h"
#include "tests/support/RegressionFixtures.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <future>
#include <mutex>
#include <opencv2/core.hpp>
#include <sqlite3.h>
#include <string>
#include <thread>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("online CUDA crop bounds lookahead and gives the blocked head an exclusive turn")
{
    if (!smartCropAvailable())
    {
        return;
    }
    using namespace detail;
    TempWorkspace workspace;
    const auto smallPath = workspace.inputDir() / "small.png";
    const auto largePath = workspace.inputDir() / "large.png";
    requireWriteImage(smallPath, cv::Mat(32, 48, CV_8UC3, cv::Scalar(1, 2, 3)));
    requireWriteImage(largePath, cv::Mat(2300, 1800, CV_8UC3, cv::Scalar(2, 3, 4)));

    CudaCropTuner tuner(128, 2, {}, {}, true);
    CudaCropSample baseline;
    baseline.processed = baseline.saved = baseline.cudaImages = 8;
    baseline.seconds = 1;
    for (int i = 0; i < 8; ++i)
    {
        baseline.workload.add(1024, true);
    }
    tuner.completeOnline(baseline, CudaCropTuner::Clock::now());
    REQUIRE(tuner.desiredSessions() == 2);

    std::promise<void> fourthBypass;
    auto ready = fourthBypass.get_future();
    std::atomic<int> inAuxiliary{0};
    std::atomic<bool> auxiliaryWarm{false};
    int bypasses = 0;
    bool started = false, largeWasExclusive = false, fourBypassesObserved = false;
    std::vector<ImageNormalizer> lanes;
    lanes.emplace_back(16, 16, [&](const cv::Mat &image)
    {
        if (!std::exchange(started, true))
        {
            fourBypassesObserved = ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
        }
        if (image.rows == 2300)
        {
            largeWasExclusive = inAuxiliary == 0;
        }
        return SmartCropAnalysis{};
    });
    lanes.emplace_back(16, 16, [&](const cv::Mat &)
    {
        ++inAuxiliary;
        auxiliaryWarm = true;
        if (++bypasses == 4)
        {
            fourthBypass.set_value();
        }
        --inAuxiliary;
        return SmartCropAnalysis{};
    });
    const CudaCropPipelinePolicy policy{
        [&]()
        {
            // The second session's newly resident allocations reduce the live free reading.
            return CudaCropMemory{(auxiliaryWarm ? 1700ull : 2048ull) * 1024 * 1024};
        },
        []()
        {
            return true;
        },
        [](std::size_t)
        {
        },
        [](bool, bool)
        {
        },
        []()
        {
        },
        [](const SmartCropError &)
        {
        },
        []()
        {
        }};
    ImageNormalizer::StandaloneTimings timings;
    CudaCropPipelineStats stats;
    std::vector<std::size_t> published;
    const LibraryEncodingOptions encoding;
    const CudaCropLibraryOutput library{encoding, [&](std::size_t index, cv::Mat pixels)
    {
        if (!pixels.empty())
        {
            published.push_back(index);
        }
    }};
    runCudaCropPipeline(lanes, 10, [&](std::size_t index)
    {
        return NormalizePaths{utf8(index == 1 ? largePath : smallPath),
                              utf8(workspace.outputDir() / (std::to_string(index) + ".png"))};
    }, {}, timings, policy, stats, &tuner, 256ull * 1024 * 1024, &library);
    CHECK(fourBypassesObserved);
    CHECK(stats.memoryBypasses == 4);
    CHECK(largeWasExclusive);
    CHECK(published == std::vector<std::size_t>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9});
}

TEST_CASE("CUDA crop workers preserve the published prefix after a contract failure")
{
    if (!smartCropAvailable())
    {
        return;
    }
    TempWorkspace work;
    for (int i = 0; i < 10; ++i)
    {
        requireWriteImage(work.inputDir() / (std::to_string(i) + ".png"), cv::Mat(24, 20, CV_8UC3, cv::Scalar(i, 12, 34)));
    }
    std::mutex mutex;
    std::condition_variable changed;
    // Leave one CPU slot for the reader while the mock inference calls wait at the barrier.
    const auto laneCount = std::min(8u, std::max(2u, cpuLimit()) - 1);
    const auto failureIndex = std::max(1u, laneCount - 1);
    unsigned waiting = 0;
    std::vector<std::thread::id> owners(laneCount);
    std::atomic<bool> synchronized{true};
    std::atomic<bool> releasedOnOwner{true};
    std::vector<ImageNormalizer> lanes;
    for (std::size_t lane = 0; lane < owners.size(); ++lane)
    {
        lanes.emplace_back(16, 16, [&, lane](const cv::Mat &image)
        {
            owners[lane] = std::this_thread::get_id();
            const auto index = image.at<cv::Vec3b>(0, 0)[0];
            if (index < laneCount)
            {
                std::unique_lock lock(mutex);
                if (++waiting == laneCount)
                {
                    changed.notify_all();
                }
                if (!changed.wait_for(lock, std::chrono::seconds(2), [&]()
                {
                    return waiting == laneCount;
                }))
                {
                    synchronized = false;
                }
            }
            if (index == failureIndex)
            {
                throw SmartCropError("test_crop_contract", "injected invalid tensor");
            }
            return SmartCropAnalysis{};
        });
    }
    constexpr std::uint64_t gib = 1024ull * 1024 * 1024;
    const detail::CudaCropPipelinePolicy policy{
        [gib]()
        {
            return detail::CudaCropMemory{32 * gib};
        },
        []()
        {
            return true;
        },
        [&](std::size_t lane)
        {
            if (owners[lane] != std::this_thread::get_id())
            {
                releasedOnOwner = false;
            }
        },
        [](bool, bool)
        {
        },
        []()
        {
        },
        [](const SmartCropError &)
        {
        },
        []()
        {
        }};
    const auto paths = [&](std::size_t index)
    {
        const auto name = std::to_string(index) + ".png";
        return detail::NormalizePaths{utf8(work.inputDir() / name), utf8(work.outputDir() / name)};
    };
    detail::CudaCropPipelineStats stats;
    ImageNormalizer::StandaloneTimings timings;
    std::vector<int> saved;
    const auto complete = [&](bool ok)
    {
        saved.push_back(ok);
    };
    CHECK_THROWS_AS(detail::runCudaCropPipeline(lanes, 10, paths, complete, timings, policy, stats), SmartCropError);
    CHECK(synchronized);
    CHECK(stats.peak == static_cast<int>(laneCount));
    CHECK(saved == std::vector<int>(failureIndex, 1));
    for (unsigned index = 0; index < 10; ++index)
    {
        CHECK(fs::exists(work.outputDir() / (std::to_string(index) + ".png")) == (index < failureIndex));
    }
    CHECK(releasedOnOwner);
}

TEST_CASE("CUDA crop cache matches the workload and behaves like a miss when unavailable")
{
    TempWorkspace workspace;
    const auto path = workspace.root / "cache" / "tuning.sqlite3";
    detail::CudaCropCache cache(path, "test-driver-and-model");
    detail::CudaCropWorkload workload, larger;
    for (int i = 0; i < 32; ++i)
    {
        workload.add(1'000'000, i % 2 != 0);
        larger.add(4'000'000, i % 2 != 0);
    }
    CHECK(cache.hint(workload, 8) == 0);
    CHECK_FALSE(fs::exists(path));
    cache.save({workload, 4});
    CHECK(cache.hint(workload, 8) == 4);
    CHECK(cache.hint(workload, 3) == 0);
    CHECK(cache.hint(larger, 8) == 0);
    CHECK(detail::CudaCropCache(path, "updated-driver").hint(workload, 8) == 0);
}
