#pragma once

#include <cstdlib>
#include <string_view>

namespace mosaicraft::crop
{
enum class ConvPrecision
{
    Fp32,
    Fp16
};

inline constexpr std::string_view precisionName(ConvPrecision precision)
{
    return precision == ConvPrecision::Fp16 ? "fp16" : "fp32";
}

inline ConvPrecision requestedPrecision()
{
    const auto *value = std::getenv("MOSAICRAFT_SMART_CROP_CUDA_PRECISION");
    return value && std::string_view(value) == "fp16" ? ConvPrecision::Fp16 : ConvPrecision::Fp32;
}

inline constexpr ConvPrecision devicePrecision(ConvPrecision requested, int major, int minor, std::string_view name)
{
    // RTX 20 and GTX 16 share SM 7.5, but only RTX 20 is eligible here.
    constexpr std::string_view rtx20 = "GeForce RTX 20";
    if (major >= 8 || (major == 7 && minor == 5 && name.find(rtx20) != std::string_view::npos))
    {
        return requested;
    }
    return ConvPrecision::Fp32;
}
}
