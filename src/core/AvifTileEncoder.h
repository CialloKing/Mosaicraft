#pragma once

#include "AvifGridPlanner.h"
#include <avif/avif.h>
#include <memory>
#include <cstddef>
#include <vector>

namespace mosaicraft
{

struct AvifBytes
{
    const uint8_t *pointer = nullptr;
    size_t length = 0;
    AvifBytes() = default;
    AvifBytes(const uint8_t *data, size_t size) : pointer(data), length(size) {}
    template<class Buffer>
    AvifBytes(const Buffer &buffer) : AvifBytes(buffer.data(), buffer.size()) {}
    const uint8_t *data() const { return pointer; }
    size_t size() const { return length; }
    bool empty() const { return length == 0; }
    const uint8_t *begin() const { return pointer; }
    const uint8_t *end() const { return pointer + length; }
    AvifBytes first(size_t size) const { return {pointer, size}; }
    AvifBytes subspan(size_t offset) const { return {pointer + offset, length - offset}; }
    AvifBytes subspan(size_t offset, size_t size) const { return {pointer + offset, size}; }
};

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
    std::vector<uint8_t> config, color, pixels, dimensions;
};

std::unique_ptr<AvifData> encodeAvif(const cv::Mat &rgb, const AvifGridPlan &plan,
                                     const AvifEncodingOptions &options, int legacyQuality);
EncodedAvifTile extractAvifTile(std::unique_ptr<AvifData> image);

} // namespace mosaicraft
