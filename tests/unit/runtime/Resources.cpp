#include "doctest.h"
#include "core/runtime/ProcessResources.h"
#include "core/runtime/platform/ExecutablePath.h"

#include <cstdint>
#include <filesystem>

TEST_CASE("CPU budgets respect jobs, explicit limits and nested codecs")
{
    using namespace mosaicraft;
    CHECK(cpuWorkers(UINT64_MAX) == cpuLimit());
    CHECK(cpuWorkers(UINT64_MAX, 1) == 1);
    CHECK(cpuWorkers(1) == 1);
    CpuActivity outer;
    CHECK(outer.expand(cpuLimit()) == cpuLimit());
    CpuActivity nested;
    CHECK(nested.expand(cpuLimit()) == 1);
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
