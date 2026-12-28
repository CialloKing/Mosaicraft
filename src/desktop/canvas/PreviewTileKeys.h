#pragma once

#include <QtGlobal>
#include <chrono>

namespace preview_tiles
{
using PreviewClock = std::chrono::steady_clock;
inline constexpr int tileSide = 512;
inline constexpr int overviewSide = 2048;

// 每张图有独立缓存。源图每轴最多一百万像素，14 位格坐标还留有补边余量。
inline constexpr int coordinateBits = 14;
inline constexpr quint32 coordinateMask = (1u << coordinateBits) - 1;
inline int levelOf(quint32 key)
{
    return int(key >> (2 * coordinateBits)) - 1;
}

inline quint64 tileJob(quint32 key, quint32 asset)
{
    return (quint64(key) << 32) | asset;
}
} // namespace preview_tiles
