#pragma once

#include "core/ApiHandlers.h"

#include <array>
#include <charconv>
#include <string_view>
#include <vector>

namespace mosaicraft::api_detail
{
ApiResponse imageResponse(std::vector<unsigned char> bytes, const std::string &key = {});
ApiResponse libraryImageResponse(const PreviewAsset &asset, int edge = 0);

template<size_t N>
bool imageCoordinates(std::string_view key, std::array<int *, N> parts)
{
    const char *start = key.data(), *end = start + key.size();
    for (auto *value : parts)
    {
        const auto parsed = std::from_chars(start, end, *value);
        const bool last = value == parts.back();
        if (parsed.ec != std::errc{} || *value < 0 ||
            (last ? parsed.ptr != end : parsed.ptr == end || *parsed.ptr != '-'))
        {
            return false;
        }
        start = last ? end : parsed.ptr + 1;
    }
    return true;
}
} // namespace mosaicraft::api_detail
