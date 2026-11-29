#pragma once

#include <cstdlib>
#include <string_view>

namespace mosaicraft::crop
{
enum class ConvPrecision
{
    Fp32,
    Fp16,
    Tf32
};

inline constexpr std::string_view precisionName(ConvPrecision precision)
{
    switch (precision)
    {
    case ConvPrecision::Fp16: return "fp16";
    case ConvPrecision::Tf32: return "tf32";
    case ConvPrecision::Fp32: return "fp32";
    }
    return "fp32";
}

inline constexpr ConvPrecision parsePrecision(std::string_view value)
{
    if (value == "fp16")
    {
        return ConvPrecision::Fp16;
    }
    return value == "tf32" ? ConvPrecision::Tf32 : ConvPrecision::Fp32;
}

inline ConvPrecision requestedPrecision()
{
    const auto *value = std::getenv("MOSAICRAFT_SMART_CROP_CUDA_PRECISION");
    return parsePrecision(value ? value : "");
}

inline bool precisionTraceEnabled()
{
    static const bool enabled = []()
    {
        const auto *value = std::getenv("MOSAICRAFT_BENCH_CROP_PRECISION_TRACE");
        return value && std::string_view(value) == "1";
    }();
    return enabled;
}

inline constexpr ConvPrecision devicePrecision(ConvPrecision requested, int major, int minor, std::string_view name)
{
    // RTX 20 and GTX 16 share SM 7.5, but only RTX 20 is eligible here.
    constexpr std::string_view rtx20 = "GeForce RTX 20";
    if (major >= 8 || (requested == ConvPrecision::Fp16 && major == 7 && minor == 5 &&
                       name.find(rtx20) != std::string_view::npos))
    {
        return requested;
    }
    return ConvPrecision::Fp32;
}
}
