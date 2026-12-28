#include "doctest.h"
#include "tests/support/TestMemory.h"

using namespace mosaicraft;

TEST_CASE("host memory fixtures reach cached and direct reads and respect the system reserve")
{
    struct RestoreMemory
    {
        ~RestoreMemory() { test::useNormalMemory(); }
    } restore;

    const auto total = test::normalMemory.total;
    const auto reserve = hostMemoryReserve(total);
    REQUIRE(reserve > 0);
    REQUIRE(sampleHostMemory().available == test::normalMemory.available);
    REQUIRE(desktopMemorySample().available == test::normalMemory.available);

    setDesktopMemoryTestSample({total, reserve});
    CHECK(sampleHostMemory().available == reserve);
    CHECK(desktopMemorySample().available == reserve);
    CHECK(outputHostMemory().available == reserve);
    CHECK(hostBufferBudget(8) == 0);
    HostAllocation allocation;
    CHECK_FALSE(allocation.grow(1));

    setDesktopMemoryTestSample({total, reserve + 8 * hostMiB});
    CHECK(hostBufferBudget(8) == hostMiB);
    REQUIRE(allocation.grow(2 * hostMiB));
    CHECK(desktopMemorySample().available == reserve + 6 * hostMiB);
    CHECK(sampleHostMemory().available == reserve + 8 * hostMiB);
    allocation.release();
    CHECK(desktopMemorySample().available == reserve + 8 * hostMiB);
}
