#pragma once

#include "AvifGridPlanner.h"
#include "core/image/Bmff.h"
#include <avif/avif.h>
#include <memory>
#include <cstddef>
#include <vector>

namespace mosaicraft
{

struct AvifData
{
    avifRWData data = AVIF_DATA_EMPTY;
    ~AvifData() { avifRWDataFree(&data); }
    AvifBytes view() const { return {data.data, data.size}; }
};

struct EncodedAvifTile
{
    std::unique_ptr<AvifData> source;
    AvifBytes payload;
    uint16_t decoderConfig = 0;
    std::vector<uint8_t> config, color, pixels, dimensions;
};

std::unique_ptr<AvifData> encodeAvif(const cv::Mat &rgb, const AvifGridPlan &plan,
                                     const AvifEncodingOptions &options, int legacyQuality);
EncodedAvifTile extractAvifTile(std::unique_ptr<AvifData> image);

} // namespace mosaicraft
