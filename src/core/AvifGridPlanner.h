#pragma once

#include <opencv2/core.hpp>
#include <cstdint>
#include <string>

namespace mosaicraft
{

struct AvifEncodingOptions
{
    int quality = -1, speed = 6, depth = 8;
    bool lossless = false;
    std::string grid = "auto", chroma = "auto", codec = "auto";
    std::string range = "auto", matrix = "auto";
    unsigned tileWidth = 0, tileHeight = 0, workers = 0, threadsPerWorker = 0;
    int tileRowsLog2 = -1, tileColsLog2 = -1;
    uint64_t memoryMiB = 0;
};

struct AvifGridPlan
{
    cv::Size size, tile;
    unsigned columns = 1, rows = 1, workers = 1, threads = 1;
    int chroma = 444;
    bool grid = false;
    uint64_t bytes = 0;

    unsigned count() const { return columns * rows; }
    cv::Rect region(unsigned index) const;
};

bool avifEncoderAvailable(const std::string &codec);
AvifGridPlan planAvif(cv::Size size, cv::Size sourceTile, const AvifEncodingOptions &options,
                      const std::string &mode, unsigned threads, uint64_t available);

} // namespace mosaicraft
