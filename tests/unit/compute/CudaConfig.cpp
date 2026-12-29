#include "doctest.h"
#include "cmake/ports/opencv5/cutlass_crop_precision.hpp"
#include "compute/cuda/CudaBackend.h"
#include "core/mosaic/matching/MosaicCudaTarget.h"

#include <stdexcept>
#include <string>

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
