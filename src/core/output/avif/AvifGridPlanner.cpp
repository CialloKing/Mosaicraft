#include "AvifGridPlanner.h"
#include "AvifGridOptimizer.h"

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

unsigned ceilDivide(unsigned value, unsigned divisor)
{
    return 1 + (value - 1) / divisor;
}

void validate(const AvifEncodingOptions &o)
{
    if (o.quality < -1 || o.quality > 100 || o.speed < 0 || o.speed > 10 ||
        (o.depth != 8 && o.depth != 10 && o.depth != 12) || o.maxBlocks > maxAvifGridBlocks ||
        o.workers > 256 || o.threadsPerWorker > 256 ||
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

std::string_view avifGridPolicyName(AvifGridPolicy policy)
{
    switch (policy)
    {
    case AvifGridPolicy::Material: return "material";
    case AvifGridPolicy::Large: return "large";
    case AvifGridPolicy::Auto: return "auto";
    }
    throw std::invalid_argument("invalid AVIF Grid policy");
}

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
                      const std::string &mode, unsigned cpu, uint64_t available, AvifMaterialLayout materials)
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
    const unsigned minimumThreads = std::clamp(o.threadsPerWorker, 1U, cpu);
    const unsigned requested = o.workers ? std::min(o.workers, cpu) : cpu;
    const auto estimate = [&](cv::Size tile, unsigned tileThreads) -> uint64_t
    {
        // 编码器同时保留转换平面、参考平面及压缩缓冲。
        return pixels(tile) * (o.depth == 8 ? 48 : 72) + (32 + 8ULL * tileThreads) * MiB;
    };
    // 先并行编码独立块。单图或块数不足时，再把剩余的 CPU 和内存分给块内编码。
    const auto codecThreads = [&](cv::Size tile, unsigned workers, unsigned minimum, uint64_t bytes)
    {
        if (o.threadsPerWorker)
        {
            return minimum;
        }
        const auto perWorker = bytes / workers;
        const auto spare = perWorker - estimate(tile, minimum);
        const auto useful = std::max(ceilDivide(unsigned(pixels(tile)), 128 * 1024), minimum);
        return unsigned(std::min<uint64_t>({cpu / workers, useful, minimum + spare / (8 * MiB)}));
    };
    const bool stream = mode == "stream" || o.grid == "on" || o.tileWidth || o.tileHeight;
    const bool batch = mode == "batch" || o.grid == "off";
    if (batch && stream)
    {
        throw std::invalid_argument("AVIF stream/grid controls conflict with batch or grid off");
    }
    const int specified = o.chroma == "auto" ? 0 : std::stoi(o.chroma);
    const bool manual = o.tileWidth || o.tileHeight;
    const bool exactLayout = !sourceTile.empty() && size.width % sourceTile.width == 0 &&
        size.height % sourceTile.height == 0;
    const bool preferMaterial = !manual && materials.positionIndependent && o.gridPolicy != AvifGridPolicy::Large;
    const bool tryMaterialFirst = preferMaterial && exactLayout && size != sourceTile &&
        (o.gridPolicy == AvifGridPolicy::Material || materials.hasRepeats.value_or(false));
    const bool singleFits = !stream && size.width <= maxAxis && size.height <= maxAxis && pixels(size) <= maxPixels &&
        estimate(size, minimumThreads) <= available && (batch || pixels(size) <= 2048ULL * 2048);
    const auto single = [&]() -> AvifGridPlan
    {
        const auto inner = codecThreads(size, 1, minimumThreads, available);
        return {size, size, 1, 1, 1, inner, specified ? specified : 444, false, estimate(size, inner)};
    };
    if (singleFits && (batch || !tryMaterialFirst))
    {
        return single();
    }
    if (batch)
    {
        throw std::invalid_argument("single-image AVIF exceeds its dimension or memory limit. Use stream mode");
    }
    const int chroma = specified ? specified : o.lossless || o.matrix == "identity" || size.width % 2 ? 444 :
        size.height % 2 ? 422 : 420;
    const auto maxBlocks = o.maxBlocks ? o.maxBlocks : maxAvifGridBlocks;
    const auto gridCandidate = [&](cv::Size tile, bool singleMaterial, bool materialReuse) -> AvifGridPlan
    {
        const auto cols = ceilDivide(size.width, tile.width);
        const auto rows = ceilDivide(size.height, tile.height);
        if (tile.width < 64 || tile.height < 64 || tile.width > maxAxis || tile.height > maxAxis ||
            !aligned(tile, chroma) || pixels(tile) > maxPixels || cols > 256 || rows > 256 || cols * rows > maxBlocks)
        {
            return {};
        }
        // 项目目录、任务分组和码流索引均按 Grid 项数增长，独立于编码槽位。
        const uint64_t overhead = 8 * MiB + uint64_t(cols) * rows *
            ((o.deduplicate ? 64 : 0) + (materialReuse ? 64 : 0));
        const auto bytes = available - std::min(available, overhead);
        auto tileThreads = minimumThreads;
        // AOM 的串行与并行模式可能产生不同的有损像素。资源允许时普通块保持并行模式，
        // 这只是启动并行模式的下限，实际线程数由块数、像素量和剩余内存决定。
        if (!o.threadsPerWorker && !singleMaterial && !o.lossless && cpu > 1 && estimate(tile, 2) <= bytes)
        {
            tileThreads = 2;
        }
        const auto slots = bytes / estimate(tile, tileThreads);
        const auto desired = std::min(requested, cpu / tileThreads);
        const auto workers = unsigned(std::min<uint64_t>({cols * rows, desired, slots}));
        if (!workers)
        {
            return {};
        }
        tileThreads = codecThreads(tile, workers, tileThreads, bytes);
        AvifGridPlan plan{size, tile, cols, rows, workers, tileThreads, chroma, true,
                          workers * estimate(tile, tileThreads) + overhead};
        plan.payloadDedupEnabled = o.deduplicate;
        return plan;
    };
    const char *reason = "";
    if (!materials.positionIndependent)
    {
        reason = "position_dependent_pixels";
    }
    else if (preferMaterial && o.gridPolicy == AvifGridPolicy::Auto && materials.hasRepeats == false)
    {
        reason = "no_repeated_materials";
    }
    else if (preferMaterial)
    {
        reason = "material_grid_limits";
        if (exactLayout && aligned(size, chroma))
        {
            const unsigned nx = size.width / sourceTile.width, ny = size.height / sourceTile.height;
            const unsigned stepX = chroma != 444 && sourceTile.width % 2 ? 2 : 1;
            const unsigned stepY = chroma == 420 && sourceTile.height % 2 ? 2 : 1;
            const auto firstX = ceilDivide(std::max(ceilDivide(nx, std::min(256U, maxBlocks)),
                                                     ceilDivide(64, sourceTile.width)), stepX) * stepX;
            const auto firstY = ceilDivide(std::max(ceilDivide(ny, 256), ceilDivide(64, sourceTile.height)), stepY) * stepY;
            // 窄图可能只有一列，但仍需补齐到 64 像素。超过此下限的额外整列只增加编码面积。
            const auto lastX = std::min(std::max(nx, firstX), unsigned(maxAxis / sourceTile.width));
            const auto lastY = std::min(std::max(ny, firstY), unsigned(maxAxis / sourceTile.height));
            const bool reuse = o.deduplicate && materials.hasRepeats.value_or(true);
            const auto materialCandidate = [&](unsigned x, unsigned y)
            {
                auto plan = gridCandidate({int(x * sourceTile.width), int(y * sourceTile.height)}, x * y == 1, reuse);
                if (plan.grid)
                {
                    plan.materialAligned = true;
                    plan.singleMaterialGrid = x * y == 1;
                    plan.materialReuseEnabled = reuse;
                    plan.materialsPerBlockX = x;
                    plan.materialsPerBlockY = y;
                    plan.policyUsed = "material";
                    if (!reuse)
                    {
                        plan.equivalentMaterials = uint64_t(plan.count()) * x * y;
                    }
                }
                return plan;
            };
            if (firstX == 1 && firstY == 1)
            {
                auto plan = materialCandidate(1, 1);
                if (plan.grid)
                {
                    plan.equivalentMaterials = reuse ? materials.distinct : plan.count();
                    return plan;
                }
            }
            AvifGridPlan bestMaterial;
            if (materials.at && (reuse || o.gridPolicy == AvifGridPolicy::Material))
            {
                if (!reuse)
                {
                    materials.at = {}; // 禁用复用时按几何补边成本选块。
                }
                // 即使忽略目录开销，单个编码槽也必须装得下。精确预算仍由 gridCandidate 复核。
                const auto baseBytes = estimate({}, minimumThreads);
                const auto pixelLimit = (available - std::min(available, baseBytes)) / (o.depth == 8 ? 48 : 72);
                const auto maxArea = unsigned(std::min(maxPixels, pixelLimit) / pixels(sourceTile));
                const AvifMergeRange range{nx, ny, firstX, firstY, stepX, stepY, lastX, lastY, maxArea, maxBlocks};
                bestMaterial = optimizeAvifGrid(range, materialCandidate, materials, available);
            }
            else
            {
                // 未匹配时没有素材布局，只估算最小可行几何；正式导出时再按实际格位计算。
                unsigned bestArea = UINT32_MAX;
                for (unsigned x = firstX; x <= lastX; x += stepX)
                {
                    const auto rows = maxBlocks / ceilDivide(nx, x);
                    const unsigned y = ceilDivide(std::max(firstY, ceilDivide(ny, rows)), stepY) * stepY;
                    if (y <= lastY && x * y < bestArea)
                    {
                        auto plan = materialCandidate(x, y);
                        if (plan.grid)
                        {
                            bestMaterial = plan;
                            bestArea = x * y;
                        }
                    }
                }
            }
            if (bestMaterial.grid)
            {
                return bestMaterial;
            }
        }
    }
    if (singleFits)
    {
        auto plan = single();
        plan.fallbackReason = reason;
        return plan;
    }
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
        auto candidate = gridCandidate(tile, false, false);
        if (!candidate.grid)
        {
            continue;
        }
        const auto padding = pixels(tile) * candidate.count() - pixels(size);
        const auto current = best.grid ? pixels(best.tile) * best.count() - pixels(size) : UINT64_MAX;
        if (!best.grid || (candidate.workers >= best.workers && padding < current && current > pixels(size) / 16))
        {
            best = candidate;
        }
    }
    if (!best.grid)
    {
        throw std::invalid_argument("no AVIF Grid fits the tile, chroma, dimensions and output memory budget");
    }
    if (manual && !materials.positionIndependent && best.tile == sourceTile)
    {
        throw std::invalid_argument("manual AVIF Grid tile matches one material and conflicts with position-dependent output");
    }
    best.policyUsed = manual ? "manual" : "large";
    best.fallbackReason = reason;
    return best;
}

} // namespace mosaicraft
