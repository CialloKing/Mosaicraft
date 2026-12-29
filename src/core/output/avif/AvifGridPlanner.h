#pragma once

#include <opencv2/core.hpp>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace mosaicraft
{

enum class AvifGridPolicy
{
    Auto,
    Material,
    Large
};

std::string_view avifGridPolicyName(AvifGridPolicy policy);

struct AvifEncodingOptions
{
    int quality = -1, speed = 6, depth = 8;
    bool lossless = false;
    std::string grid = "auto", chroma = "auto", codec = "auto";
    std::string range = "auto", matrix = "auto";
    unsigned tileWidth = 0, tileHeight = 0, workers = 0, threadsPerWorker = 0;
    int tileRowsLog2 = -1, tileColsLog2 = -1;
    uint64_t memoryMiB = 0;
    AvifGridPolicy gridPolicy = AvifGridPolicy::Auto;
    bool deduplicate = true;
    unsigned maxBlocks = 0; // 0 使用容器的引用数上限。
};

struct AvifMaterialLayout
{
    bool positionIndependent = true;
    std::optional<bool> hasRepeats;
};

struct AvifGridPlan
{
    cv::Size size, tile;
    unsigned columns = 1, rows = 1, workers = 1, threads = 1;
    int chroma = 444;
    bool grid = false;
    uint64_t bytes = 0;
    bool materialAligned = false;
    bool singleMaterialGrid = false;
    bool materialReuseEnabled = false;
    bool payloadDedupEnabled = false;
    unsigned materialsPerBlockX = 0, materialsPerBlockY = 0;
    const char *policyUsed = "single";
    const char *fallbackReason = "";

    unsigned count() const { return columns * rows; }
    cv::Rect region(unsigned index) const;
};

bool avifEncoderAvailable(const std::string &codec);
AvifGridPlan planAvif(cv::Size size, cv::Size sourceTile, const AvifEncodingOptions &options,
                      const std::string &mode, unsigned threads, uint64_t available,
                      AvifMaterialLayout materials = {});

} // namespace mosaicraft
