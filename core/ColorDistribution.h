#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace mosaicraft
{
inline int lightnessBand(double value)
{
    return value < 50 ? 0 : value < 150 ? 1 : 2;
}

struct LibraryCoverage
{
    bool dark, mid, green, red, blue, yellow;
};

inline LibraryCoverage libraryCoverage(double darkPct, double midPct, double minA, double maxA, double minB,
                                       double maxB)
{
    return {darkPct < 5, midPct < 15, minA > 115, maxA < 140, minB > 115, maxB < 140};
}

struct ColorDistribution
{
    static constexpr int axes = 32;
    static constexpr int hueBands = 24;
    static constexpr int lightnessBands = 8;
    static constexpr int defaultNeutralChroma = 5;
    static constexpr int minNeutralChroma = 1;
    static constexpr std::array<int, 2> chromaLimits{20, 45};
    std::array<uint32_t, axes * axes> ab{};
    std::array<uint32_t, hueBands> hue{};
    std::array<uint32_t, lightnessBands> lightness{};
    // 联合分布按色相优先存储，让前端能合并色相桶且保留各亮度和色度的实际数量。
    std::array<uint32_t, hueBands * lightnessBands> hueLightness{};
    std::array<uint32_t, lightnessBands> grayLightness{};
    std::array<uint32_t, hueBands * (chromaLimits.size() + 1)> hueChroma{};
    int neutralChroma = defaultNeutralChroma;
    uint32_t gray = 0, total = 0;

    void add(double l, double a, double b)
    {
        if (!std::isfinite(l) || !std::isfinite(a) || !std::isfinite(b))
        {
            return;
        }
        const auto bin = [](double value, int width)
        {
            return static_cast<int>(std::clamp(value, 0.0, 255.0)) / width;
        };
        const int lBin = bin(l, 256 / lightnessBands);
        const double chroma = std::hypot(a - 128, b - 128);
        ++total;
        ++lightness[lBin];
        ++ab[bin(b, 8) * axes + bin(a, 8)];
        if (chroma < neutralChroma)
        {
            ++gray;
            ++grayLightness[lBin];
        }
        else
        {
            constexpr double toDegrees = 180.0 / 3.14159265358979323846;
            const double angle = std::atan2(b - 128, a - 128) * toDegrees;
            const int hueBin = static_cast<int>((angle < 0 ? angle + 360 : angle) / (360 / hueBands)) % hueBands;
            const int chromaBin = (chroma >= chromaLimits[0]) + (chroma >= chromaLimits[1]);
            ++hue[hueBin];
            ++hueLightness[hueBin * lightnessBands + lBin];
            ++hueChroma[hueBin * (chromaLimits.size() + 1) + chromaBin];
        }
    }
};

inline ColorDistribution summarizeColors(const std::vector<std::array<double, 3>> &colors,
                                         int neutralChroma = ColorDistribution::defaultNeutralChroma)
{
    ColorDistribution result;
    result.neutralChroma = neutralChroma;
    for (const auto &color : colors)
    {
        result.add(color[0], color[1], color[2]);
    }
    return result;
}

struct BuildVisuals
{
    ColorDistribution before, after;
    uint64_t scanned = 0, normalized = 0, duplicates = 0, inserted = 0;
    bool hasColors = false;
};
} // namespace mosaicraft
