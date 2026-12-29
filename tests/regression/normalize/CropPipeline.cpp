#include "doctest.h"
#include "core/normalize/ImageNormalizer.h"
#include "core/normalize/NormalizeService.h"
#include "core/normalize/crop/CudaCropPipeline.h"
#include "core/normalize/crop/CudaCropTuning.h"
#include "core/normalize/crop/SmartCrop.h"
#include "core/normalize/crop/SmartCropSession.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <opencv2/core.hpp>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("smart crop isolates only a repeated input failure with a healthy session")
{
    detail::CropImageRecovery recovery;
    int attempts = 0, probes = 0;
    const auto fail = [&](bool) -> SmartCropAnalysis
    {
        ++attempts;
        throw SmartCropError("smart_crop_cuda_inference", "input too large", SmartCropCudaFault::OutOfMemory);
    };
    const auto probe = [&]()
    {
        ++probes;
    };
    CHECK_FALSE(SmartCropError("smart_crop_model", "bad graph").canRetryImage());
    CHECK_FALSE(SmartCropError("smart_crop_cuda_inference", "lost context", SmartCropCudaFault::RestartRequired).canRetryImage());
    CHECK_THROWS_WITH(recovery.run(fail, probe), "smart_crop_cuda_inference: input too large");
    CHECK(attempts == 2);
    CHECK(probes == 2);
    CHECK_THROWS_WITH(recovery.run(fail, probe, true), "smart_crop_cuda_inference: input too large");
    CHECK_THROWS_AS(recovery.run(fail, probe), SmartCropError);
    recovery.run([](bool)
    {
        return SmartCropAnalysis{};
    }, probe);
    CHECK_THROWS_WITH(recovery.run(fail, []()
    {
        throw SmartCropError("smart_crop_model", "probe failed");
    }, true), "probe failed");

    if (smartCropAvailable())
    {
        TempWorkspace workspace;
        const auto source = workspace.inputDir() / "bad.png";
        requireWriteImage(source, cv::Mat(24, 36, CV_8UC3, cv::Scalar(1, 12, 23)));
        RuntimeContext runtime;
        ImageNormalizer normalizer(16, 16, [&](const cv::Mat &)
        {
            return recovery.run(fail, probe);
        }, nullptr, &runtime);
        CHECK_FALSE(normalizer.processStandaloneImage(utf8(source), utf8(workspace.outputDir() / "bad.png")));
        const auto skipped = runtime.snapshot().warnings.at("source_skipped");
        CHECK(skipped.paths == std::vector<std::string>{utf8(source)});
        CHECK(skipped.message.find("input too large") != std::string::npos);
    }
}

TEST_CASE("smart crop pipeline preserves order, skips bad input and drains only earlier outputs on inference failure")
{
    TempWorkspace workspace;
    const auto output = workspace.root / "pipelined";
    fs::create_directory(output);
    requireWriteImage(workspace.inputDir() / "0.png", cv::Mat(24, 36, CV_8UC3, cv::Scalar(1, 12, 23)));
    REQUIRE(writeBytesUnicode(utf8(workspace.inputDir() / "1.png"), {0, 1, 2}));
    requireWriteImage(workspace.inputDir() / "2.png", cv::Mat(96, 53, CV_8UC3, cv::Scalar(2, 10, 20)));
    requireWriteImage(workspace.inputDir() / "3.png", cv::Mat(36, 27, CV_8UC3, cv::Scalar(3, 10, 20)));
    const auto paths = [&](size_t index)
    {
        const auto name = std::to_string(index) + ".png";
        return detail::NormalizePaths{utf8(workspace.inputDir() / name), utf8(output / name)};
    };
    bool injectFailure = false;
    ImageNormalizer normalizer(16, 16, [&](const cv::Mat &image)
    {
        if (injectFailure && image.at<cv::Vec3b>(0, 0)[0] == 2)
        {
            throw SmartCropError("smart_crop_cuda_inference", "injected strict CUDA fault", SmartCropCudaFault::Retryable);
        }
        return SmartCropAnalysis{};
    });
    ImageNormalizer::StandaloneTimings timings;
    std::vector<int> completed;
    const auto complete = [&](bool ok) { completed.push_back(ok); };
    // Force the larger image to use the over-budget path without a large fixture.
    detail::runSmartCropPipeline(normalizer, 4, paths, complete, timings, 8192);
    CHECK(completed == std::vector<int>{1, 0, 1, 1});
    for (size_t i : {0, 2, 3})
    {
        const auto [input, pipelined] = paths(i);
        const auto serial = utf8(workspace.outputDir() / (std::to_string(i) + ".png"));
        REQUIRE(normalizer.processStandaloneImage(input, serial));
        CHECK(readBytesUnicode(pipelined) == readBytesUnicode(serial));
    }
    if (smartCropAvailable())
    {
        for (const auto &entry : fs::directory_iterator(output))
        {
            fs::remove(entry.path());
        }
        injectFailure = true;
        completed.clear();
        CHECK_THROWS_AS(detail::runSmartCropPipeline(normalizer, 4, paths, complete, timings), SmartCropError);
        CHECK(completed == std::vector<int>{1, 0});
        CHECK(fs::exists(output / "0.png"));
        CHECK_FALSE(fs::exists(output / "2.png"));
        CHECK_FALSE(fs::exists(output / "3.png"));
    }
}

TEST_CASE("dual crop reuses a free device behind a slow head without publishing past failure")
{
    if (!smartCropAvailable())
    {
        return;
    }
    TempWorkspace workspace;
    const auto output = workspace.outputDir();
    for (int i = 0; i < 8; ++i)
    {
        const cv::Size size = i == 0 ? cv::Size(16, 16) : cv::Size(24, 20);
        requireWriteImage(workspace.inputDir() / (std::to_string(i) + ".png"), cv::Mat(size, CV_8UC3, cv::Scalar(i, 1, 2)));
    }
    const auto paths = [&](std::size_t index)
    {
        const auto name = std::to_string(index) + ".png";
        return detail::NormalizePaths{utf8(workspace.inputDir() / name), utf8(output / name)};
    };
    const auto [firstSource, firstOutput] = paths(0);
    const auto expected = utf8(workspace.root / "serial-first.png");
    // Even a same-size PNG can be compacted by the original standalone path.
    REQUIRE(ImageNormalizer(16, 16).processStandaloneImage(firstSource, expected));
    std::promise<void> vulkanStarted, laterCudaStarted;
    auto vulkanReady = vulkanStarted.get_future();
    auto laterCudaReady = laterCudaStarted.get_future();
    bool reusedBeforeHead = false;
    ImageNormalizer cuda(16, 16, [&](const cv::Mat &image)
    {
        const auto index = image.at<cv::Vec3b>(0, 0)[0];
        if (index == 1)
        {
            vulkanReady.wait_for(std::chrono::seconds(3));
        }
        if (index == 4)
        {
            laterCudaStarted.set_value();
        }
        return SmartCropAnalysis{};
    });
    ImageNormalizer vulkan(16, 16, [&](const cv::Mat &image)
    {
        if (image.at<cv::Vec3b>(0, 0)[0] == 2)
        {
            vulkanStarted.set_value();
            // The old one-slot handoff could not run both successors before this head.
            reusedBeforeHead = laterCudaReady.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
            throw SmartCropError("smart_crop_vulkan_inference", "injected failure before completed successors");
        }
        return SmartCropAnalysis{};
    });
    ImageNormalizer::StandaloneTimings timings;
    std::vector<int> completed;
    constexpr std::size_t queueBudget = 32 * 1024;
    CHECK_THROWS_AS(detail::runDualSmartCropPipeline(cuda, vulkan, 8, paths, [&](bool ok)
    {
        completed.push_back(ok);
    }, timings, queueBudget), SmartCropError);
    CHECK(reusedBeforeHead);
    CHECK(timings.dualOverlapMs > 0);
    CHECK(timings.dualPendingPeak >= 3);
    CHECK(timings.dualQueuePeakBytes <= queueBudget * 3 / 4);
    CHECK(completed == std::vector<int>{1, 1});
    CHECK(readBytesUnicode(firstOutput) == readBytesUnicode(expected));
    CHECK(fs::exists(output / "1.png"));
    CHECK_FALSE(fs::exists(output / "2.png"));
    CHECK_FALSE(fs::exists(output / "3.png"));
    CHECK_FALSE(fs::exists(output / "4.png"));
}

TEST_CASE("same-device crop drains before a large image and retries CUDA faults on the primary")
{
    if (!smartCropAvailable())
    {
        return;
    }
    bool enoughMemory = true;
    bool largeSecondary = false;
    bool singleLane = false;
    SmartCropCudaFault fault = SmartCropCudaFault::None;
    SUBCASE("both lanes, including a large-image fence")
    {
    }
    SUBCASE("more than four million pixels can run on the second lane when memory fits")
    {
        largeSecondary = true;
    }
    SUBCASE("a failed secondary returns its decoded image")
    {
        fault = SmartCropCudaFault::OutOfMemory;
    }
    SUBCASE("a shared device fault stops CUDA before replay")
    {
        fault = SmartCropCudaFault::RestartRequired;
    }
    SUBCASE("the memory check keeps all work on the primary")
    {
        enoughMemory = false;
    }
    SUBCASE("a single session retries with its models serialized")
    {
        singleLane = true;
        enoughMemory = false;
        fault = SmartCropCudaFault::OutOfMemory;
    }

    TempWorkspace workspace;
    for (int i = 0; i < 4; ++i)
    {
        const auto size = i == 1 && largeSecondary ? cv::Size(2200, 2000) :
                          i == 2 ? cv::Size(60, 32) : cv::Size(24, 20);
        requireWriteImage(workspace.inputDir() / (std::to_string(i) + ".png"), cv::Mat(size, CV_8UC3, cv::Scalar(i, 1, 2)));
    }
    const auto paths = [&](std::size_t index)
    {
        const auto name = std::to_string(index) + ".png";
        return detail::NormalizePaths{utf8(workspace.inputDir() / name), utf8(workspace.outputDir() / name)};
    };
    std::promise<void> secondaryStarted;
    auto ready = secondaryStarted.get_future();
    std::atomic<bool> secondaryActive{false}, released{false};
    std::atomic<bool> stoppedCuda{false};
    bool drained = false, retried = false, serialized = false, replayedSerially = false;
    ImageNormalizer primary(16, 16, [&](const cv::Mat &image)
    {
        const auto index = image.at<cv::Vec3b>(0, 0)[0];
        if (index == 0 && enoughMemory)
        {
            ready.wait_for(std::chrono::seconds(3));
        }
        if (index == 1)
        {
            if (singleLane && !serialized)
            {
                throw SmartCropError("smart_crop_cuda_inference", "injected primary CUDA fault", fault);
            }
            retried = true;
            replayedSerially = serialized;
        }
        if (index == 2)
        {
            drained = !secondaryActive && (fault == SmartCropCudaFault::None || released);
        }
        return SmartCropAnalysis{};
    });
    ImageNormalizer secondary(16, 16, [&](const cv::Mat &image)
    {
        secondaryActive = true;
        if (image.at<cv::Vec3b>(0, 0)[0] == 1)
        {
            secondaryStarted.set_value();
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            if (fault != SmartCropCudaFault::None)
            {
                throw SmartCropError("smart_crop_cuda_inference", "injected secondary CUDA fault", fault);
            }
        }
        secondaryActive = false;
        return SmartCropAnalysis{};
    });
    const detail::CudaCropPipelinePolicy policy{
        [&]()
        {
            const auto free = enoughMemory ? 8ull * 1024 * 1024 * 1024 : 1ull * 1024 * 1024 * 1024;
            return detail::CudaCropMemory{free};
        },
        [&]()
        {
            return !stoppedCuda;
        },
        [&](std::size_t)
        {
            secondaryActive = false;
            released = true;
        },
        [](bool, bool)
        {
        },
        []()
        {
        },
        [&](const SmartCropError &)
        {
            stoppedCuda = true;
        },
        []()
        {
        }, 0, {}, false, false, [&]()
        {
            serialized = true;
        }};
    std::vector<int> completed;
    ImageNormalizer::StandaloneTimings timings;
    detail::CudaCropPipelineStats stats;
    std::vector<ImageNormalizer> normalizers;
    normalizers.push_back(std::move(primary));
    if (!singleLane)
    {
        normalizers.push_back(std::move(secondary));
    }
    detail::runCudaCropPipeline(normalizers, 4, paths, [&](bool ok)
    {
        completed.push_back(ok);
    }, timings, policy, stats, nullptr, largeSecondary ? 64 * 1024 * 1024 : 12 * 1024);
    CHECK((drained || largeSecondary || singleLane));
    CHECK(retried == (!enoughMemory || fault != SmartCropCudaFault::None));
    CHECK(stoppedCuda == (fault == SmartCropCudaFault::RestartRequired));
    CHECK(completed == std::vector<int>{1, 1, 1, 1});
    CHECK((timings.dualOverlapMs > 0) == enoughMemory);
    CHECK(stats.retries == (fault == SmartCropCudaFault::None ? 0 : 1));
    CHECK(replayedSerially == (fault != SmartCropCudaFault::None));
}
