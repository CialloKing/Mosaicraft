#include "doctest.h"
#include "core/output/MosaicOutput.h"
#include "core/output/OutputCachePressure.h"
#include "core/output/OutputPlan.h"
#include "core/runtime/DesktopPreviewMemory.h"

#include <cstdint>
#include <string>

using namespace mosaicraft;

TEST_CASE("desktop pixel budgets share headroom and shrink under pressure")
{
    constexpr uint64_t GiB = 1024ULL * 1024 * 1024;
    const auto gui = PreviewPixels::Canvas, worker = PreviewPixels::Worker;
    CHECK(desktopPixelBudget(gui, 50, {32 * GiB, 24 * GiB}, 0) == 12 * GiB);
    CHECK(desktopPixelBudget(worker, 50, {32 * GiB, 24 * GiB}, 0) == 4 * GiB);
    CHECK(desktopPixelBudget(gui, 10, {40 * GiB, 24 * GiB}, 0) == 3 * GiB);
    CHECK(desktopPixelBudget(worker, 10, {40 * GiB, 24 * GiB}, 0) == GiB);
    const auto reserve = hostMemoryReserve(32 * GiB);
    const auto headroom = 14 * GiB - reserve;
    CHECK(desktopPixelBudget(gui, 50, {32 * GiB, 14 * GiB}, 0) == headroom - headroom / 4);
    CHECK(desktopPixelBudget(worker, 50, {32 * GiB, 14 * GiB}, 0) == headroom / 4);
    CHECK(desktopPixelBudget(gui, 50, {32 * GiB, reserve}, GiB) == GiB);
    CHECK(desktopPixelBudget(gui, 50, {32 * GiB, 5 * GiB}, GiB) == 0);
    CHECK(desktopPixelBudget(worker, 50, {0, 0}, 0) == 0);
    CHECK(desktopPixelBudget(gui, 0, {32 * GiB, 24 * GiB}, 0) > 12 * GiB);
    CHECK(desktopPixelBudget(PreviewPixels::Snapshot, 50, {32 * GiB, 24 * GiB}, 0) == 2 * GiB);
    CHECK(desktopPixelBudget(PreviewPixels::Snapshot, 50, {32 * GiB, 5 * GiB}, 0) == 0);
    CHECK(desktopPixelBudget(PreviewPixels::Snapshot, 50, {0, 0}, 0) == 0);
    for (const auto total : {8 * GiB, 16 * GiB, 32 * GiB, 64 * GiB})
    {
        const auto reserve = hostMemoryReserve(total);
        CHECK(desktopPixelBudget(PreviewPixels::Snapshot, 50, {total, reserve + GiB}, GiB / 4) > GiB / 4);
        CHECK(desktopPixelBudget(PreviewPixels::Snapshot, 50, {total, reserve - GiB / 4}, GiB / 4) == 0);
    }
}

TEST_CASE("desktop program memory budget charges the entire process without a fixed reserve")
{
    const uint64_t GiB = hostGiB;
    detail::OutputPlan plan;
    std::string error;
    REQUIRE(detail::makeOutputPlan({"png", "explicit"}, "out.png", 20, 20, 64, 64, true, plan, error));
    CHECK(setDesktopMemoryPercent(0));
    const auto autoMemory = limitDesktopMemory({20 * GiB, GiB}, 0, 2 * GiB);
    CHECK(hostMemoryHeadroom(autoMemory.total, autoMemory.available) == GiB);
    const auto manual = limitDesktopMemory({20 * GiB, 3 * GiB}, 95, 18 * GiB);
    CHECK(manual.available == GiB);
    CHECK(limitDesktopMemory({20 * GiB, 3 * GiB}, 100, 18 * GiB).available == 2 * GiB);
    CHECK(outputBudget({}, plan, 0, 0, 0, manual).fits);
    const auto reduced = limitDesktopMemory({20 * GiB, 3 * GiB}, 90, 19 * GiB);
    CHECK_FALSE(outputBudget({}, plan, 0, 0, 0, reduced).fits);
    CHECK(shrinkOutputCacheBudget(3 * GiB, 2 * GiB, reduced) == GiB);
    CHECK(desktopPixelBudget(PreviewPixels::Canvas, 90, reduced, 2 * GiB) == GiB);
    CHECK(setDesktopMemoryPercent(-1));
}

TEST_CASE("adaptive output cache shares the writer memory budget")
{
    constexpr uint64_t MiB = 1024ULL * 1024, GiB = 1024 * MiB;
    CHECK(outputCacheBudget(8 * GiB, 8 * GiB, GiB, MiB, 5000) == 5000 * MiB);
    CHECK(outputCacheBudget(16 * GiB, 12 * GiB, GiB, MiB, 5000) == 5000 * MiB);
    CHECK(outputCacheBudget(32 * GiB, 12 * GiB, GiB, MiB, 5000) == 11 * GiB - hostMemoryReserve(32 * GiB));
    CHECK(outputCacheBudget(64 * GiB, 24 * GiB, GiB, MiB, 5000) == 5000 * MiB);
    CHECK(outputCacheBudget(32 * GiB, 12 * GiB, GiB, MiB, 3) == 3 * MiB);
    CHECK(outputCacheBudget(32 * GiB, 12 * GiB, GiB, MiB, 0) == 0);
    CHECK(outputCacheBudget(32 * GiB, 7 * GiB, GiB, MiB, 5000) == 0);
    CHECK(outputCacheBudget(32 * GiB, 0, GiB, MiB, 5000) == 0);
    CHECK(outputCacheBudget(0, 0, GiB, MiB, 5000) == 0);
    CHECK(outputCacheBudget(0, 0, GiB, UINT64_MAX, UINT64_MAX) == 0);

    for (const uint64_t total : {8 * GiB, 16 * GiB, 32 * GiB, 64 * GiB})
    {
        const auto reserve = hostMemoryReserve(total);
        CHECK(shrinkOutputCacheBudget(512 * MiB, 128 * MiB, {total, reserve + 128 * MiB}) == 256 * MiB);
        CHECK(shrinkOutputCacheBudget(256 * MiB, 128 * MiB, {total, reserve - 32 * MiB}) == 96 * MiB);
        CHECK(shrinkOutputCacheBudget(96 * MiB, 96 * MiB, {total, reserve - 128 * MiB}) == 0);
    }
    CHECK(shrinkOutputCacheBudget(512 * MiB, 128 * MiB, {}) == 512 * MiB);
}
