#include "doctest.h"
#include "core/normalize/crop/CudaCropTuning.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

using namespace mosaicraft;

TEST_CASE("online CUDA tuning retries inconclusive windows and requires sustained parallelism")
{
    using namespace detail;
    using namespace std::chrono_literals;
    CudaCropTuner tuner(256, 2, {}, {}, true);
    const auto sample = [](double seconds, bool parallel, int images = 16)
    {
        CudaCropSample window;
        window.processed = window.saved = window.cudaImages = images;
        window.seconds = seconds;
        window.activeSeconds[parallel ? 2 : 1] = seconds;
        window.peak = 2; // A brief spike alone must not qualify a comparison.
        window.laneImages[0] = parallel ? images / 2 : images;
        window.laneImages[1] = parallel ? images / 2 : 0;
        window.inputFormats[1] = window.outputFormats[1] = images;
        window.soloSeconds[1] = seconds;
        window.soloImages[1] = images;
        for (int i = 0; i < images; ++i)
        {
            window.workload.add(1'000'000, true);
        }
        return window;
    };
    const auto now = CudaCropTuner::Clock::time_point{};
    CHECK(tuner.desiredSessions() == 1);
    tuner.completeOnline(sample(2.0, false), now);
    REQUIRE(tuner.desiredSessions() == 2);
    for (int i = 0; i < 16; ++i)
    {
        tuner.admitted();
    }
    tuner.completeOnline(sample(1.0, false), now + 1s);
    CHECK(tuner.validTrials() == 0);
    CHECK(tuner.desiredSessions() == 1);
    tuner.completeOnline(sample(2.0, false), now + 5s);
    CHECK(tuner.desiredSessions() == 1);
    tuner.completeOnline(sample(2.0, false), now + 6s);
    REQUIRE(tuner.desiredSessions() == 2);
    for (int window = 0; window < 2; ++window)
    {
        for (int i = 0; i < 16; ++i)
        {
            tuner.admitted();
        }
        tuner.completeOnline(sample(1.5, true), now + (8 + window) * 1s);
        CHECK(tuner.validTrials() == static_cast<std::size_t>(window));
    }
    CHECK(tuner.selected() == 2);
    CHECK(tuner.positions() == 48);

    tuner.completeOnline(sample(2.0, true), now + 14s);
    tuner.completeOnline(sample(2.0, true), now + 15s);
    REQUIRE(tuner.desiredSessions() == 1);
    CHECK(tuner.onlineWindowComplete(8, 1.0));
    for (int window = 0; window < 2; ++window)
    {
        for (int i = 0; i < 8; ++i)
        {
            tuner.admitted();
        }
        tuner.completeOnline(sample(1.0, false, 8), now + (16 + window) * 1s);
    }
    CHECK(tuner.selected() == 1);
    CHECK(tuner.slowdowns() == 1);
    CHECK(tuner.positions() == 64);

    CudaCropTuner longJob(1024, 3, {}, {}, true);
    longJob.completeOnline(sample(2.0, false, 64), now);
    REQUIRE(longJob.desiredSessions() == 2);
    CHECK_FALSE(longJob.onlineWindowComplete(47, 4.0));
    CHECK(longJob.onlineWindowComplete(48, 4.0));
}

TEST_CASE("CUDA crop tuning respects short budgets and selects the smallest near-best eligible lane count")
{
    using namespace detail;
    constexpr std::uint64_t mib = 1024ull * 1024, gib = 1024 * mib;
    CHECK(cudaCropSessionLimit(127, 0, 16, 128, true, {32 * gib}) == 1);
    CHECK(cudaCropSessionLimit(128, 0, 16, 128, true, {32 * gib}) == 2);
    CHECK(cudaCropSessionLimit(1024, 0, 16, 128, true, {32 * gib}) == 8);
    CHECK(cudaCropSessionLimit(1024, 0, 4, 128, true, {32 * gib}) == 2);
    CHECK(cudaCropSessionLimit(1024, 0, 16, 24, true, {32 * gib}) == 3);
    CHECK(cudaCropSessionLimit(1024, 0, 16, 128, false, {32 * gib}) == 1);
    constexpr auto dispatchBudget = gib + 512 * mib + 256 * mib;
    CHECK(cudaCropMemoryFits({dispatchBudget}, gib, 512 * mib));
    CHECK_FALSE(cudaCropMemoryFits({dispatchBudget - 1}, gib, 512 * mib));
    const auto startupBudget = 2 * cudaCropImageBytes(4'000'000) + kCudaCropSessionBytes + 256 * mib;
    CHECK(cudaCropSessionLimit(1024, 0, 16, 128, true, {startupBudget}) == 2);
    CHECK(cudaCropSessionLimit(1024, 0, 16, 128, true, {startupBudget - 1}) == 1);

    const std::array<double, 9> fps{0, 12.5, 19.8, 18.0, 27.6, 28.1, 27.8, 26.2, 24.3};
    for (const auto total : {127u, 128u, 129u, 1023u, 1024u, 4096u})
    {
        CudaCropTuner tuner(total, 8, [](const CudaCropWorkload &)
        {
            return 6;
        });
        CudaCropTuner::Clock::time_point now;
        int firstExtra = 0;
        for (std::size_t written = 0; written < total;)
        {
            const auto phase = tuner.next();
            REQUIRE(phase.images > 0);
            CudaCropSample sample;
            for (std::size_t i = 0; i < phase.images; ++i)
            {
                sample.workload.add(1'000'000, i % 2 == 0);
            }
            sample.saved = sample.cudaImages = phase.images;
            sample.seconds = phase.images / fps[phase.sessions];
            sample.peak = phase.sessions;
            if (!firstExtra && phase.tuning && phase.sessions > 1)
            {
                firstExtra = phase.sessions;
            }
            now += std::chrono::seconds(3);
            tuner.complete(sample, now);
            written += phase.images;
        }
        CHECK(tuner.positions() <= std::min<std::size_t>(2048, total / 4));
        if (total == 127)
        {
            CHECK(tuner.selected() == 1);
            CHECK(tuner.positions() == 0);
        }
        else if (total < 1024)
        {
            CHECK(tuner.selected() == 2);
            CHECK(tuner.validTrials() == 1);
            CHECK(tuner.positions() == 4 * std::min<std::size_t>(32, total / 16));
        }
        else
        {
            CHECK(tuner.cacheHit());
            CHECK(firstExtra == 6);
            if (total == 4096)
            {
                CHECK(tuner.validTrials() == 7);
                CHECK(tuner.selected() == 4);
            }
        }
    }
    CudaCropTuner full(8192, 8);
    for (std::size_t written = 0; written < 8192;)
    {
        const auto phase = full.next();
        REQUIRE(phase.images > 0);
        CudaCropSample sample;
        for (std::size_t i = 0; i < phase.images; ++i)
        {
            sample.workload.add(1'000'000, false);
        }
        sample.saved = sample.cudaImages = phase.images;
        sample.seconds = phase.images / fps[phase.sessions];
        sample.peak = phase.sessions;
        full.complete(sample, {});
        written += phase.images;
    }
    CHECK(full.validTrials() == 7);
    CHECK(full.selected() == 4);
    REQUIRE(full.result());
    CHECK(full.result()->sessions == 4);
}

TEST_CASE("CUDA crop tuning drops a degraded lane count and preserves its cooldown")
{
    using namespace detail;
    CudaCropTuner tuner(2048, 2);
    CudaCropTuner::Clock::time_point now;
    const auto record = [&](CudaCropTuner::Phase phase, double fps, std::uint64_t pixels)
    {
        CudaCropSample sample;
        for (std::size_t i = 0; i < phase.images; ++i)
        {
            sample.workload.add(pixels, false);
        }
        sample.saved = sample.cudaImages = phase.images;
        sample.peak = phase.sessions;
        sample.seconds = phase.images / fps;
        now += std::chrono::seconds(1);
        tuner.complete(sample, now);
    };
    auto phase = tuner.next();
    while (phase.tuning)
    {
        record(phase, phase.sessions == 1 ? 10 : 15, 1'000'000);
        phase = tuner.next();
    }
    REQUIRE(tuner.selected() == 2);
    record(phase, 15, 1'000'000);
    record(tuner.next(), 12, 1'000'000);
    CHECK(tuner.selected() == 2);
    record(tuner.next(), 12, 1'000'000);
    CHECK(tuner.selected() == 1);
    CHECK(tuner.slowdowns() == 1);
    record(tuner.next(), 10, 1'000'000);
    record(tuner.next(), 10, 3'000'000);
    record(tuner.next(), 10, 3'000'000);
    CHECK_FALSE(tuner.next().tuning);
}
