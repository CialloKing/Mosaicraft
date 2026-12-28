#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest.h"
#include "compute/cuda/CudaBackend.h"
#include "tests/support/TestMemory.h"

#include <cstdlib>
#include <iostream>
#include <string>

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
    mosaicraft::test::useNormalMemory();
    return doctest::Context(argc, argv).run();
}
