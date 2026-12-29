#include "doctest.h"
#include "core/normalize/ImageNormalizer.h"
#include "core/normalize/NormalizeService.h"
#include "core/normalize/crop/CudaCropCache.h"
#include "core/normalize/crop/CudaCropPipeline.h"
#include "core/normalize/crop/CudaCropTuning.h"
#include "core/normalize/crop/SmartCrop.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <future>
#include <opencv2/core.hpp>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("library crop retries a secondary OOM and delivers stored pixels in order")
{
    if (!smartCropAvailable())
    {
        return;
    }
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    const auto source = utf8(workspace.inputDir() / "tile_00.png");
    std::promise<void> secondaryStarted;
    const auto secondaryReady = secondaryStarted.get_future();
    int primaryCalls = 0;
    std::vector<ImageNormalizer> normalizers;
    normalizers.emplace_back(16, 16, [&](const cv::Mat &)
    {
        if (++primaryCalls == 1 && secondaryReady.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
        {
            throw std::runtime_error("secondary lane did not start");
        }
        return SmartCropAnalysis{};
    });
    normalizers.emplace_back(16, 16, [&](const cv::Mat &) -> SmartCropAnalysis
    {
        secondaryStarted.set_value();
        throw SmartCropError("smart_crop_cuda", "injected secondary OOM", SmartCropCudaFault::OutOfMemory);
    });
    const std::array paths{workspace.outputDir() / "a.png", workspace.outputDir() / "b.jpg",
                           workspace.outputDir() / "missing" / "c.png"};
    std::vector<std::pair<size_t, cv::Mat>> delivered;
    const LibraryEncodingOptions encoding;
    const detail::CudaCropLibraryOutput output{encoding, [&](size_t i, cv::Mat pixels)
    {
        delivered.emplace_back(i, std::move(pixels));
    }};
    const detail::CudaCropPipelinePolicy policy{
        []()
        {
            return detail::CudaCropMemory{8ULL << 30};
        },
        []()
        {
            return true;
        },
        [](size_t)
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
    detail::CudaCropPipelineStats stats;
    detail::runCudaCropPipeline(normalizers, paths.size(), [&](size_t i)
    {
        return detail::NormalizePaths{source, utf8(paths[i])};
    }, {}, timings, policy, stats, nullptr, 1024 * 1024, &output);
    REQUIRE(delivered.size() == paths.size());
    CHECK(stats.peak == 2);
    CHECK(stats.retries == 1);
    CHECK(stats.limit == 1);
    for (size_t i = 0; i < 2; ++i)
    {
        CHECK(delivered[i].first == i);
        const auto stored = imreadUnicode(utf8(paths[i]));
        REQUIRE_FALSE(stored.empty());
        REQUIRE_FALSE(delivered[i].second.empty());
        CHECK(cv::norm(delivered[i].second, stored, cv::NORM_INF) == 0);
    }
    CHECK(delivered[2].first == 2);
    CHECK(delivered[2].second.empty());
}

TEST_CASE("library pre-encoding preserves the exact PNG written by the ordered saver")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    const auto source = utf8(workspace.inputDir() / "tile_00.png");
    const auto serial = utf8(workspace.outputDir() / "serial.png");
    const auto parallel = utf8(workspace.outputDir() / "parallel.png");
    const LibraryEncodingOptions encoding;
    ImageNormalizer normalizer(540, 960);
    ImageNormalizer::StandaloneTimings timings;
    ImageNormalizer::PreparedImage image;
    cv::Mat expected, stored;
    REQUIRE(normalizer.processLibraryImage(source, serial, encoding, &expected, nullptr));
    REQUIRE(normalizer.prepareLibraryImage(source, parallel, image, timings));
    REQUIRE(normalizer.cropStandaloneImage(source, parallel, image, timings));
    ImageNormalizer::preencodeLibraryImage(parallel, image, encoding);
    REQUIRE_FALSE(image.bytes.empty());
    REQUIRE(normalizer.saveLibraryImage(source, parallel, image, encoding, stored, timings));
    CHECK(readBytesUnicode(serial) == readBytesUnicode(parallel));
    CHECK(cv::norm(expected, stored, cv::NORM_INF) == 0);
}

TEST_CASE("progressive crop tuning validates a profile before reusing it")
{
    TempWorkspace workspace;
    detail::CudaCropCache cache(workspace.root / "crop.sqlite", "one-device");
    const auto lookup = [&](const detail::CudaCropWorkload &workload)
    {
        return cache.trusted(workload, 2);
    };
    const auto window = [](detail::CudaCropTuner &tuner, int sessions, double seconds, bool warm = false,
                           bool limited = false, int peak = 0)
    {
        const auto phase = tuner.next();
        REQUIRE(phase.images == 8);
        REQUIRE(phase.sessions == sessions);
        CHECK(phase.warmup == warm);
        detail::CudaCropSample sample;
        sample.saved = sample.cudaImages = phase.images;
        sample.peak = peak ? peak : sessions;
        sample.seconds = seconds;
        sample.memoryLimited = limited;
        for (size_t i = 0; i < phase.images; ++i)
        {
            sample.workload.add(320'000, false);
        }
        tuner.complete(sample, detail::CudaCropTuner::Clock::now());
    };
    for (int run = 0; run < 2; ++run)
    {
        detail::CudaCropTuner tuner(128, 2, {}, lookup);
        window(tuner, 1, 1);
        CHECK_FALSE(tuner.cacheHit());
        window(tuner, 2, 2, true, true);
        window(tuner, 2, 0.8);
        window(tuner, 2, 0.8);
        CHECK(tuner.selected() == 2);
        CHECK(tuner.positions() == 32);
        const auto result = tuner.result();
        REQUIRE(result);
        cache.save(result->workload, tuner.performance(), true);
    }
    detail::CudaCropTuner cached(128, 2, {}, lookup);
    window(cached, 1, 1);
    CHECK(cached.cacheHit());
    CHECK(cached.profileHit());
    CHECK(cached.selected() == 2);
    window(cached, 2, 2, true, true, 1);
    CHECK(cached.selected() == 1);
    CHECK_FALSE(cached.result());
    CHECK(cached.diagnostics().memory == 1);

    detail::CudaCropTuner slowerHost(128, 2, {}, lookup);
    window(slowerHost, 1, 1.2);
    window(slowerHost, 2, 2, true);
    window(slowerHost, 2, 1);
    CHECK(slowerHost.selected() == 2);
    CHECK_FALSE(slowerHost.next().tuning);

    cache.save(*cached.profileWorkload(), cached.performance(), false, true);
    const auto throttled = lookup(*cached.profileWorkload());
    REQUIRE(throttled);
    CHECK(throttled->sessions == 2);
    CHECK(throttled->memoryLimits > 0);

    cache.save(*cached.profileWorkload(), cached.performance(), false);
    const auto fallback = lookup(*cached.profileWorkload());
    REQUIRE(fallback);
    CHECK(fallback->sessions == 1);
}
