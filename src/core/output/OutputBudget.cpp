#include "MosaicOutput.h"
#include "OutputEncoding.h"
#include "core/runtime/HostMemory.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/image/ImageCache.h"
#include "core/image/JxlMemory.h"
#include "core/output/writers/JxlWriter.h"
#include "OutputCachePressure.h"
#include "PreviewAccumulator.h"
#include "core/runtime/WorkerPool.h"

#include <algorithm>
#include <limits>
#include <optional>

namespace mosaicraft
{
using namespace output_detail;

namespace
{
constexpr uint64_t MiB = 1024ULL * 1024;
} // namespace

unsigned outputThreadLimit(const MosaicEngine::Config &config, const detail::OutputPlan &plan)
{
    (void)plan;
    return cpuLimit(config.threads);
}

size_t outputCacheBudget(uint64_t total, uint64_t available, uint64_t writerBytes, uint64_t tileBytes,
                         uint64_t reusableTiles)
{
    const auto headroom = hostMemoryHeadroom(total, available);
    uint64_t limit = headroom - std::min(headroom, writerBytes);
    limit = std::min<uint64_t>(limit, std::numeric_limits<size_t>::max());
    const auto demand = tileBytes && reusableTiles > limit / tileBytes ? limit : tileBytes * reusableTiles;
    return static_cast<size_t>(std::min(limit, demand));
}

OutputBudget outputBudget(const MosaicEngine::Config &config, const detail::OutputPlan &plan,
                          uint64_t referenceBytes, uint64_t overlayWorkingBytes, uint64_t reusableTiles)
{
    return outputBudget(config, plan, referenceBytes, overlayWorkingBytes, reusableTiles, outputHostMemory());
}

OutputBudget outputBudget(const MosaicEngine::Config &config, const detail::OutputPlan &plan,
                          uint64_t referenceBytes, uint64_t overlayWorkingBytes, uint64_t reusableTiles,
                          HostMemorySample sample, uint64_t residentBytes, AvifMaterialLayout materials)
{
    const uint64_t width = plan.width, height = plan.height;
    const uint64_t rawBytes = width * height * 3;
    const uint64_t rowBytes = width * plan.tileHeight * 3;
    const int rgbRows = static_cast<int>(std::max<uint64_t>(1, std::min<uint64_t>(64, (1024 * 1024) / (width * 3))));
    const uint64_t conversionBytes = width * 3 * (plan.format == "png" ? rgbRows : 1);
    const cv::Size previewSize = config.generatePreview ? PreviewAccumulator::outputSize({plan.width, plan.height}) : cv::Size();
    const uint64_t previewBytes = config.generatePreview
        ? static_cast<uint64_t>(previewSize.area()) * 6 + width * 12 + previewSize.width * 36ULL : 0;
    const auto maximum = std::numeric_limits<uint64_t>::max();
    const auto add = [](uint64_t a, uint64_t b)
    {
        return a + std::min(std::numeric_limits<uint64_t>::max() - a, b);
    };
    const bool adaptive = sample.programLimit || adaptiveOutputCache();
    const bool image = config.outputMode == OutputMode::Image;
    const uint64_t total = adaptive ? sample.total : 0;
    // 只加回本预算会接管的已驻留像素，可用内存已经扣除了其他占用。
    const uint64_t available = add(sample.available, residentBytes - std::min(residentBytes, sample.excess));
    const uint64_t memory = total ? hostMemoryHeadroom(total, available) : available;
    const uint64_t tileBytes = uint64_t(plan.tileWidth) * plan.tileHeight * 3;
    const auto threadLimit = outputThreadLimit(config, plan);
    const auto workers = std::min<uint64_t>(uint64_t(plan.tilesX) * plan.tilesY, threadLimit);
    // 预留各 worker 正在解码和缩放的贴图，两条带可与编码同时存活。
    const uint64_t workerBytes = adaptive && workers ? std::min(tileBytes, maximum / 2 / workers) * 2 * workers : 0;
    uint64_t fixed = add(conversionBytes + 16 * MiB, previewBytes);
    fixed = add(add(add(fixed, referenceBytes), overlayWorkingBytes), workerBytes);
    if (image && detail::isSingleImageOnlyFormat(plan.format))
    {
        const bool known = sample.total || sample.available;
        const uint64_t limit = sample.total ? hostMemoryHeadroom(sample.total, available) : available;
        if (plan.format == "jxl")
        {
            fixed = add(add(fixed, uint64_t(plan.tilesX) * plan.tilesY),
                        jxlCoverageBytes({plan.width, plan.height}));
            const auto availableForCodec = limit - std::min(limit, fixed);
            // 流式写出按 DC 组编码，最大输入矩形为 2048×2048。为 RGB、变换平面和组目录留空间。
            const auto chunkPixels = std::min<uint64_t>(width, 2048) * std::min<uint64_t>(height, 2048);
            const auto groups = jxlGroups(width, height);
            const auto groupDirectory = groups * 4 * sizeof(uint64_t);
            const auto streamEstimate = chunkPixels * (3 + 3 * sizeof(float) + 3 * sizeof(int32_t)) + groupDirectory;
            const auto batchEstimate = add(streamEstimate, add(rawBytes, rawBytes));
            const bool stream = config.writeMode == "stream" ||
                (config.writeMode == "auto" && (!known || batchEstimate > availableForCodec / 2));
            // 预览在编码结束后重用工作区。压缩数据在内存中的上限随系统余量和贴图缓存预算变化。
            const auto previewRows = std::clamp<uint64_t>((availableForCodec / 8) / (width * 3), 1, plan.tileHeight);
            const auto previewStrip = config.generatePreview ? width * 3 * previewRows : 0;
            const auto previewWork = previewStrip + std::min<uint64_t>(PreviewAccumulator::kBatchBytes,
                (width + previewSize.width) * sizeof(cv::Vec3f) * (config.generatePreview ? previewRows - 1 : 0));
            const auto minStreamBytes = add(fixed, std::max(streamEstimate, previewWork));
            const auto minBatchBytes = add(fixed, std::max(batchEstimate, previewWork));
            const auto required = stream ? minStreamBytes : minBatchBytes;
            const auto slack = limit - std::min(limit, required);
            const auto cache = outputCacheBudget(sample.total, available, limit - slack / 4, tileBytes, reusableTiles);
            const auto codec = known ? availableForCodec - std::min<uint64_t>(availableForCodec, cache) : SIZE_MAX;
            const auto threads = jxlWorkers(groups, codec, config.threads);
            return {rawBytes, previewStrip, add(minBatchBytes, cache), add(minStreamBytes, cache), cache, int(previewRows),
                    stream, {}, limit, static_cast<size_t>(std::min<uint64_t>(codec, SIZE_MAX)), threads,
                    !known || required <= limit};
        }
        fixed = add(fixed, uint64_t(plan.tilesX) * plan.tilesY);
        // AVIF 能减少编码槽位，保留当前可用内存的一半即可继续按块输出。
        const auto headroom = known ? std::max(limit, available / 2) : 512 * MiB;
        const auto effective = config.avif.memoryMiB && config.avif.memoryMiB <= UINT64_MAX / MiB
            ? std::min(headroom, config.avif.memoryMiB * MiB) : headroom;
        // 叠加层按格位采样，素材相同也不能复用最终像素。
        materials.positionIndependent = config.overlayStrength == 0;
        const auto avif = planAvif({plan.width, plan.height}, {plan.tileWidth, plan.tileHeight}, config.avif,
                                   config.writeMode, threadLimit, effective - std::min(effective, fixed),
                                   materials);
        // 编码器释放后再生成预览。复用其预算，尽量一次拼完一整行素材，避免反复解码和混合。
        const auto stripLimit = std::min<uint64_t>(64 * MiB, avif.bytes / 2);
        const auto previewRows = int(std::clamp<uint64_t>(stripLimit / (width * 3), 1, plan.tileHeight));
        const auto required = add(fixed, avif.bytes);
        const auto slack = effective - std::min(effective, required);
        const auto demand = tileBytes && reusableTiles > UINT64_MAX / tileBytes ? UINT64_MAX : tileBytes * reusableTiles;
        const auto cached = size_t(std::min<uint64_t>({demand, slack / 4, SIZE_MAX}));
        const auto peak = std::max(add(required, cached), add(fixed, avif.searchBytes));
        return {rawBytes, rowBytes, peak, peak, cached, previewRows, avif.grid, {},
                effective, 0, 0, true, avif};
    }
    if (config.generatePreview && threadLimit > 1)
    {
        // 基础预算已包含一行；水平并行缩小还会同时保留同批的其余行。
        fixed = add(fixed, std::min<uint64_t>(PreviewAccumulator::kBatchBytes,
            (width + previewSize.width) * sizeof(cv::Vec3f) * (height - 1)));
    }
    const uint64_t streamBytes = add(add(fixed, rowBytes), rowBytes);
    const uint64_t batchBytes = add(add(streamBytes, rawBytes), rawBytes);
    const size_t initialCache = adaptive ? outputCacheBudget(0, 0, 0, tileBytes, reusableTiles) : ImageCache::kDefaultBudget;
    const bool stream = image && plan.format != "webp" && (config.writeMode == "stream" ||
        (config.writeMode == "auto" && ((total || memory) ? add(batchBytes, initialCache) > memory : true)));
    ParallelPngPlan png;
    if (isPngImage(config, plan))
    {
        // 编码缓冲和像素条带/画布同时存在，内存不足时缩减并行度或保留旧编码器。
        const auto base = add(stream ? streamBytes : batchBytes, initialCache);
        const uint64_t budget = (memory - std::min(memory, base)) / 4;
        png = planParallelPng(plan.width, plan.height, outputThreadLimit(config, plan), budget);
    }
    const auto writerBytes = image ? (stream ? streamBytes : batchBytes) : fixed;
    const auto cacheBytes = adaptive ? outputCacheBudget(total, available, add(writerBytes, png.bufferBytes),
                                                         tileBytes, reusableTiles) : initialCache;
    const auto buffers = add(cacheBytes, png.bufferBytes);
    const auto required = add(writerBytes, buffers);
    return {rawBytes, rowBytes, add(batchBytes, buffers), add(streamBytes, buffers), cacheBytes, rgbRows, stream, png,
            memory, 0, 0, !sample.programLimit || required <= memory};
}

std::string outputMemoryError(const detail::OutputPlan &plan, const OutputBudget &budget)
{
    if (budget.fits)
    {
        return {};
    }
    const auto requiredBytes = budget.stream ? budget.streamBytes : budget.batchBytes;
    const auto requiredMiB = requiredBytes / MiB + (requiredBytes % MiB != 0);
    const auto advice = detail::isSingleImageOnlyFormat(plan.format)
        ? (plan.format == "avif" ? "Choose JXL, PNG or TIFF for full size." : "Choose PNG or TIFF for full size.")
        : "Free memory or increase the program memory limit.";
    return plan.format + " output at " + std::to_string(plan.width) + " x " + std::to_string(plan.height) +
           " needs about " + std::to_string(requiredMiB) + " MiB with only " +
           std::to_string(budget.availableBytes / MiB) + " MiB available for output. " + advice;
}
} // namespace mosaicraft
