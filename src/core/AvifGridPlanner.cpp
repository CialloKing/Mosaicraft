#include "AvifGridPlanner.h"

#include <avif/avif.h>
#include <algorithm>
#include <array>
#include <stdexcept>

namespace mosaicraft
{
namespace
{
constexpr uint64_t MiB = 1024 * 1024;
constexpr int maxAxis = 8192;
constexpr uint64_t maxPixels = 8192ULL * 4096;

uint64_t pixels(cv::Size size)
{
    return uint64_t(size.width) * size.height;
}

bool aligned(cv::Size size, int chroma)
{
    return (chroma == 444 || size.width % 2 == 0) && (chroma != 420 || size.height % 2 == 0);
}

void validate(const AvifEncodingOptions &o)
{
    if (o.quality < -1 || o.quality > 100 || o.speed < 0 || o.speed > 10 ||
        (o.depth != 8 && o.depth != 10 && o.depth != 12) || o.workers > 256 || o.threadsPerWorker > 256 ||
        o.tileWidth > maxAxis || o.tileHeight > maxAxis || (o.tileWidth && o.tileWidth < 64) ||
        (o.tileHeight && o.tileHeight < 64) || o.memoryMiB > UINT64_MAX / MiB ||
        o.tileRowsLog2 < -1 || o.tileRowsLog2 > 6 || o.tileColsLog2 < -1 || o.tileColsLog2 > 6)
    {
        throw std::invalid_argument("AVIF numeric options are outside their supported ranges");
    }
    if ((o.grid != "auto" && o.grid != "on" && o.grid != "off") ||
        (o.chroma != "auto" && o.chroma != "420" && o.chroma != "422" && o.chroma != "444") ||
        (o.range != "auto" && o.range != "full" && o.range != "limited") ||
        (o.matrix != "auto" && o.matrix != "bt601" && o.matrix != "bt709" && o.matrix != "identity"))
    {
        throw std::invalid_argument("invalid AVIF grid, chroma, range or matrix option");
    }
    if (!avifEncoderAvailable(o.codec))
    {
        throw std::invalid_argument("AVIF encoder is unavailable: " + o.codec);
    }
    if ((o.lossless || o.matrix == "identity") &&
        ((o.chroma != "auto" && o.chroma != "444") || o.range == "limited"))
    {
        throw std::invalid_argument("AVIF identity conversion requires full-range 4:4:4");
    }
    if (o.lossless && (o.depth != 8 || (o.quality != -1 && o.quality != 100) ||
        (o.matrix != "auto" && o.matrix != "identity") || (o.codec != "auto" && o.codec != "aom") ||
        !avifEncoderAvailable("aom")))
    {
        throw std::invalid_argument("RGB lossless AVIF requires AOM, 8-bit, identity matrix and quality 100");
    }
}
} // namespace

bool avifEncoderAvailable(const std::string &codec)
{
    const auto choice = codec == "auto" ? AVIF_CODEC_CHOICE_AUTO : avifCodecChoiceFromName(codec.c_str());
    return (codec == "auto" || choice != AVIF_CODEC_CHOICE_AUTO) && avifCodecName(choice, AVIF_CODEC_FLAG_CAN_ENCODE);
}

cv::Rect AvifGridPlan::region(unsigned index) const
{
    const int x = int(index % columns) * tile.width;
    const int y = int(index / columns) * tile.height;
    return {x, y, std::min(tile.width, size.width - x), std::min(tile.height, size.height - y)};
}

AvifGridPlan planAvif(cv::Size size, cv::Size sourceTile, const AvifEncodingOptions &o,
                      const std::string &mode, unsigned cpu, uint64_t available)
{
    validate(o);
    if (size.empty())
    {
        throw std::invalid_argument("invalid AVIF output dimensions");
    }
    if (o.memoryMiB)
    {
        available = std::min(available, o.memoryMiB * MiB);
    }
    cpu = std::max(1U, cpu);
    const unsigned threads = o.threadsPerWorker ? o.threadsPerWorker : std::min(cpu, 2U);
    const unsigned requested = o.workers ? o.workers : 4;
    const unsigned desired = std::min(requested, std::max(1U, cpu / threads));
    const auto estimate = [&](cv::Size tile)
    {
        // 编码器同时保留转换平面、参考平面及压缩缓冲。
        return pixels(tile) * (o.depth == 8 ? 48 : 72) + (32 + 8ULL * threads) * MiB;
    };
    const bool stream = mode == "stream" || o.grid == "on" || o.tileWidth || o.tileHeight;
    const bool batch = mode == "batch" || o.grid == "off";
    if (batch && stream)
    {
        throw std::invalid_argument("AVIF stream/grid controls conflict with batch or grid off");
    }
    const int specified = o.chroma == "auto" ? 0 : std::stoi(o.chroma);
    if (!stream && size.width <= maxAxis && size.height <= maxAxis && pixels(size) <= maxPixels &&
        estimate(size) <= available && (batch || pixels(size) <= 2048ULL * 2048))
    {
        return {size, size, 1, 1, 1, threads, specified ? specified : 444, false, estimate(size)};
    }
    if (batch)
    {
        throw std::invalid_argument("single-image AVIF exceeds its dimension or memory limit. Use stream mode");
    }
    const int chroma = specified ? specified : o.lossless || o.matrix == "identity" || size.width % 2 ? 444 :
        size.height % 2 ? 422 : 420;
    if (!aligned(size, chroma))
    {
        throw std::invalid_argument("AVIF Grid dimensions are incompatible with chroma. Use auto or 444");
    }
    const auto snap = [](int side) { return side >= 64 && side <= 2048 ? 2048 / side * side : 2048; };
    const std::array candidates{cv::Size(2048, 2048), cv::Size(snap(sourceTile.width), snap(sourceTile.height)),
        cv::Size(1024, 1024), cv::Size(512, 512), cv::Size(4096, 2048), cv::Size(2048, 4096),
        cv::Size(4096, 4096), cv::Size(8192, 4096), cv::Size(4096, 8192), cv::Size(256, 256),
        cv::Size(128, 128), cv::Size(64, 64)};
    AvifGridPlan best;
    for (auto tile : candidates)
    {
        const auto fit = [](int candidate, int axis, unsigned requested, bool even)
        {
            const int side = std::clamp(axis, 64, candidate);
            return requested ? int(requested) : side + (even && side % 2);
        };
        tile.width = fit(tile.width, size.width, o.tileWidth, chroma != 444);
        tile.height = fit(tile.height, size.height, o.tileHeight, chroma == 420);
        const auto cols = unsigned((uint64_t(size.width) + tile.width - 1) / tile.width);
        const auto rows = unsigned((uint64_t(size.height) + tile.height - 1) / tile.height);
        if (!aligned(tile, chroma) || pixels(tile) > maxPixels || cols > 256 || rows > 256 || cols * rows > 65535)
        {
            continue;
        }
        constexpr uint64_t overhead = 8 * MiB;
        const auto slots = (available - std::min(available, overhead)) / estimate(tile);
        const auto workers = unsigned(std::min<uint64_t>({cols * rows, desired, slots}));
        const auto padding = pixels(tile) * cols * rows - pixels(size);
        const auto current = best.grid ? pixels(best.tile) * best.count() - pixels(size) : UINT64_MAX;
        if (workers && (!best.grid || (workers >= best.workers && padding < current && current > pixels(size) / 16)))
        {
            best = {size, tile, cols, rows, workers, threads, chroma, true, workers * estimate(tile) + overhead};
        }
    }
    if (!best.grid)
    {
        throw std::invalid_argument("no AVIF Grid fits the tile, chroma, dimensions and output memory budget");
    }
    return best;
}

} // namespace mosaicraft
