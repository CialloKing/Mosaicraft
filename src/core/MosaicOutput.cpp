#include "MosaicOutput.h"
#include "AvifWriter.h"
#include "HostMemory.h"
#include "BigTiffWriter.h"
#include "DeepZoomWriter.h"
#include "DesktopPreviewMemory.h"
#include "ImageCache.h"
#include "JpgStreamWriter.h"
#include "JxlMemory.h"
#include "JxlWriter.h"
#include "MosaicRegionRenderer.h"
#include "OutputCachePressure.h"
#include "OutputPlan.h"
#include "PngStreamWriter.h"
#include "PreviewAccumulator.h"
#include "RuntimeContext.h"
#include "TileCompositor.h"
#include "WorkerPool.h"
#include <array>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <mutex>
#include <numeric>
#include <optional>
#include <unordered_map>
#ifdef __linux__
#include <sched.h>
#endif


namespace mosaicraft
{
namespace
{
using Clock = std::chrono::steady_clock;
double milliseconds(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

bool isPngImage(const MosaicEngine::Config &config, const detail::OutputPlan &plan)
{
    return config.outputMode == OutputMode::Image && plan.format == "png";
}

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
                          HostMemorySample sample, uint64_t residentBytes, std::optional<bool> repeatedMaterials)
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
        const auto avif = planAvif({plan.width, plan.height}, {plan.tileWidth, plan.tileHeight}, config.avif,
                                   config.writeMode, threadLimit, effective - std::min(effective, fixed),
                                   // 叠加层按格位采样，素材相同也不能复用最终像素。
                                   {config.overlayStrength == 0, repeatedMaterials});
        // 编码器释放后再生成预览。复用其预算，尽量一次拼完一整行素材，避免反复解码和混合。
        const auto stripLimit = std::min<uint64_t>(64 * MiB, avif.bytes / 2);
        const auto previewRows = int(std::clamp<uint64_t>(stripLimit / (width * 3), 1, plan.tileHeight));
        const auto required = add(fixed, avif.bytes);
        const auto slack = effective - std::min(effective, required);
        const auto demand = tileBytes && reusableTiles > UINT64_MAX / tileBytes ? UINT64_MAX : tileBytes * reusableTiles;
        const auto cached = size_t(std::min<uint64_t>({demand, slack / 4, SIZE_MAX}));
        return {rawBytes, rowBytes, add(required, cached), add(required, cached), cached, previewRows, avif.grid, {},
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

static bool writeOutput(const MosaicEngine::Config &config, const std::string &requestedPath, int tilesX, int tilesY,
                        int requestedTileW, int requestedTileH, const std::function<const ImageRecord &(size_t)> &recordAt,
                        const std::vector<int> &selected, OutputStats &stats, const TargetImage &target,
                        RuntimeContext *runtime,
                        const detail::OutputPlan *prepared = nullptr, std::vector<VerifiedOutputTile> verifiedTiles = {},
                        bool exactTiles = false)
{
    try
    {
        auto now = [&]() { return config.benchmark ? Clock::now() : Clock::time_point{}; };
        auto elapsed = [&](Clock::time_point start) { return config.benchmark ? milliseconds(start) : 0.0; };
        stats = {};
        if (runtime)
        {
            runtime->stage("writing_output");
        }
        if (config.generatePreview && (config.outputMode != OutputMode::Image))
        {
            throw std::invalid_argument("--thumbnail requires image mode; incompatible with html/tiles/deepzoom");
        }
        detail::OutputPlan local;
        if (!prepared)
        {
            std::string error;
            const detail::OutputFormat format{detail::normalizeOutputFormat(config.outputFormat),
                                               config.formatExplicit ? "explicit" : "fallback"};
            if (!detail::makeOutputPlan(format, requestedPath, tilesX, tilesY, requestedTileW, requestedTileH,
                                        config.outputMode == OutputMode::Image, local, error))
            {
                throw std::invalid_argument(error);
            }
        }
        const auto &plan = prepared ? *prepared : local;
        const int quality = config.qualityFor(plan.format);
        const bool jxl = plan.format == "jxl";
        const bool retainPreview = runtime && runtime->outputPreviewRequested() && detail::isSingleImageOnlyFormat(plan.format);
        const bool needsPreview = config.generatePreview || retainPreview;
        const int tileW = plan.tileWidth, tileH = plan.tileHeight;
        const int width = plan.width, height = plan.height;
        const auto &path = plan.path;
        const bool avif = plan.format == "avif";
        const bool regions = jxl || avif;
        const size_t count = static_cast<size_t>(tilesX) * tilesY;
        if (selected.size() != count)
        {
            throw std::invalid_argument("selection count does not match output grid");
        }
        const auto blank = exactTiles ? std::count(selected.begin(), selected.end(), -1) : 0;
        if (!std::isfinite(config.overlayStrength) || config.overlayStrength < 0 || config.overlayStrength > 1)
        {
            throw std::invalid_argument("overlayStrength must be finite and between 0 and 1");
        }
        const bool pngImage = isPngImage(config, plan);
        const unsigned outputThreads = outputThreadLimit(config, plan);
        const unsigned workers = static_cast<unsigned>(std::min<size_t>(count, outputThreads));
        const auto overlayTask = imageRead(runtime, config.threads);
        std::unique_ptr<TileCompositor> compositor;
        if (config.overlayStrength > 0)
        {
            compositor = std::make_unique<TileCompositor>(target, tilesX, tilesY, cv::Size(tileW, tileH));
            stats.overlayReferenceBytes = target.residentBytes();
            stats.overlayWorkingBytes = workers * TileCompositor::workingBytes(cv::Size(tileW, tileH));
        }
        const auto *tracePath = config.benchmark && config.outputMode == OutputMode::Image
            ? std::getenv("MOSAICRAFT_OUTPUT_CACHE_TRACE") : nullptr;
        std::vector<int> accessTrace;
        if (tracePath && *tracePath)
        {
            accessTrace.reserve(count);
        }
        std::unordered_map<int, size_t> useCounts;
        uint64_t reusableTiles = 0, verifiedBytes = 0;
        bool repeatedMaterials = avif && (exactTiles ? blank > 1 : std::count(selected.begin(), selected.end(), -1) > 1);
        for (size_t i = 0; i < count; ++i)
        {
            if (!exactTiles && selected[i] >= 0)
            {
                const auto id = recordAt(i).id;
                const auto uses = ++useCounts[id];
                reusableTiles += uses == (regions ? 1 : 2);
                repeatedMaterials |= avif && uses == 2;
            }
        }
        for (const auto &tile : verifiedTiles)
        {
            verifiedBytes += tile.pixels.total() * tile.pixels.elemSize();
            reusableTiles += !regions && useCounts.at(tile.id) == 1;
        }
        const auto memory = outputHostMemory();
        auto budgetConfig = config;
        budgetConfig.generatePreview = needsPreview;
        const auto budget = outputBudget(budgetConfig, plan, stats.overlayReferenceBytes, stats.overlayWorkingBytes,
                                         reusableTiles, memory, stats.overlayReferenceBytes + verifiedBytes, repeatedMaterials);
        if (auto error = outputMemoryError(plan, budget); !error.empty())
        {
            if (runtime)
            {
                runtime->fail("out_of_memory", error, "format", path);
            }
            throw std::runtime_error(error);
        }
        const auto workingBytes = budget.stream || config.outputMode != OutputMode::Image
            ? budget.streamBytes : budget.batchBytes;
        // workingBytes 已包括缓存和 PNG 编码缓冲，交接时仅预约未驻留的部分。
        const auto resident = stats.overlayReferenceBytes + std::min<uint64_t>(budget.cacheBytes, verifiedBytes);
        std::optional<DesktopOutputReservation> reservation(std::in_place, memory,
            workingBytes - std::min(workingBytes, resident));
        const uint64_t tileBytes = uint64_t(tileW) * tileH * 3;
        // 回导交接按优先级排列，先释放超额贴图，再分配写出工作区。
        verifiedTiles.resize(std::min<uint64_t>(verifiedTiles.size(), budget.cacheBytes / tileBytes));
        if (config.benchmark && runtime && verifiedBytes)
        {
            runtime->metric("verifiedOutputTileBytes", verifiedBytes);
            runtime->metric("verifiedOutputTileBytesKept", verifiedTiles.size() * tileBytes);
        }
        stats.cacheBudgetBytes = budget.cacheBytes;
        ImageCache cache(stats.cacheBudgetBytes, config.benchmark, tracePath && *tracePath ? &accessTrace : nullptr);
        OutputCachePressure pressure(cache, stats.cacheBudgetBytes, memory.programLimit || adaptiveOutputCache());
        const auto finishCacheStats = [&]()
        {
            const auto observed = cache.stats();
            stats.cacheHits = observed.hits;
            stats.cacheDecodes = observed.decodes;
            stats.cachePeakBytes = observed.peakBytes;
            stats.cacheSharedLoads = observed.sharedLoads;
            stats.cacheEvictions = observed.evictions;
            stats.cacheFinalBudgetBytes = pressure.finalBudget();
            stats.cacheLockWaitMs = std::chrono::duration<double, std::milli>(observed.lockWait).count();
        };
        if (!regions)
        {
            cache.setUseCounts(std::move(useCounts));
        }
        // 复用现有写出缓存的预算和最后一次使用时的回收逻辑。
        for (const auto &[id, pixels] : verifiedTiles)
        {
            if (pixels.cols == tileW && pixels.rows == tileH)
            {
                cache.insertIfSpace(id, pixels);
            }
        }
        verifiedTiles.clear();
        auto finish = [&](size_t i)
        {
            if (!regions && !exactTiles && selected[i] >= 0)
            {
                cache.finishUse(recordAt(i).id, tileW, tileH);
            }
        };
        const bool reserveEncoder = budget.stream && !budget.png.workers && outputThreads > 1 &&
                                    ((pngImage && config.threads == 0) ||
                                     (MOSAICRAFT_TRIAL_STREAM && config.threads > 1 && (pngImage || plan.format == "jpg")));
        // 流式 PNG 每次只拼一条带；串行编码与拼贴重叠时也要给编码保留一个执行位。
        const unsigned placementSlots = pngImage && budget.stream ? std::min(workers, static_cast<unsigned>(tilesX)) : workers;
        const auto poolSize = reserveEncoder ? std::min(placementSlots, outputThreads - 1)
            : static_cast<unsigned>(std::max<size_t>(placementSlots, budget.png.workers));
        // 区域编码由编解码器调度，不需要额外启动一个空闲的拼贴池。
        std::optional<WorkerPool> pool;
        if (!regions)
        {
            pool.emplace(poolSize);
        }
        stats.workerSlots = jxl ? budget.jxlThreads : avif ? budget.avif.workers : pool->size();
        std::atomic<int> failures{0};
        std::atomic<int64_t> loadingNs{0}, decodeNs{0}, resizeNs{0};
        std::atomic<int64_t> samplingNs{0}, blendingNs{0};
        auto finishOverlayStats = [&]()
        {
            stats.overlaySamplingMs = samplingNs.load() / 1000000.0;
            stats.overlayBlendMs = blendingNs.load() / 1000000.0;
        };
        auto load = [&](size_t i, bool countFailure = true) -> std::shared_ptr<const cv::Mat>
        {
            if (runtime)
            {
                runtime->checkCanceled();
            }
            if (selected[i] < 0)
            {
                if (countFailure && !exactTiles)
                {
                    ++failures;
                }
                return {};
            }
            if (exactTiles)
            {
                // 图库拼接的每张图只有一个格位，解码后直接写入，保留已入库素材尺寸。
                const auto &file = recordAt(i).filePath;
                auto image = imreadUnicode(file, cv::IMREAD_COLOR);
                if (image.empty())
                {
                    throw std::runtime_error("cannot decode library image: " + file);
                }
                if (image.cols != tileW || image.rows != tileH)
                {
                    throw std::runtime_error("library image has size " + std::to_string(image.cols) + " x " +
                        std::to_string(image.rows) + ", expected " + std::to_string(tileW) + " x " +
                        std::to_string(tileH) + ": " + file);
                }
                return std::make_shared<const cv::Mat>(std::move(image));
            }
            const auto loadStart = now();
            ImageCache::LoadTimes times;
            const bool profileImage = config.benchmark && config.outputMode == OutputMode::Image;
            auto image = cache.getShared(recordAt(i).id, recordAt(i).filePath, tileW, tileH, profileImage ? &times : nullptr);
            if (profileImage)
            {
                decodeNs.fetch_add(times.decodeNs, std::memory_order_relaxed);
                resizeNs.fetch_add(times.resizeNs, std::memory_order_relaxed);
            }
            if (config.benchmark)
            {
                loadingNs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - loadStart).count();
            }
            if (!image)
            {
                if (countFailure)
                {
                    ++failures;
                }
                return {};
            }
            if (compositor)
            {
                cv::Mat reference, adjusted;
                const auto sampleStart = now();
                compositor->sample(i, reference, overlayTask);
                const auto blendStart = now();
                // 每个位置的参考图块不同，合成结果使用独立内存，缓存素材可继续共享。
                cv::addWeighted(*image, 1.0 - config.overlayStrength, reference, config.overlayStrength, 0.0, adjusted);
                if (config.benchmark)
                {
                    samplingNs += std::chrono::duration_cast<std::chrono::nanoseconds>(blendStart - sampleStart).count();
                    blendingNs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - blendStart).count();
                }
                return std::make_shared<const cv::Mat>(std::move(adjusted));
            }
            return image;
        };
        stats.path = path;
        if ((config.outputMode == OutputMode::Tiles || config.outputMode == OutputMode::DeepZoom))
        {
            const auto start = now();
            std::atomic<size_t> completed{0};
            const auto folder = path + "_files/0";
            std::filesystem::create_directories(u8path(folder));
            pool->run(count,
                     [&](size_t i)
                     {
                         if (i % 128 == 0)
                         {
                             pressure.check();
                         }
                         auto image = load(i);
                         if (image)
                         {
                             const auto tilePath =
                                 folder + "/" + std::to_string(i % tilesX) + "_" + std::to_string(i / tilesX) + ".jpg";
                             if (!imwriteUnicode(tilePath, *image, {cv::IMWRITE_JPEG_QUALITY, quality}))
                             {
                                 throw std::runtime_error("tile write failed: " + tilePath);
                             }
                         }
                         finish(i);
                         if (runtime)
                         {
                             runtime->advance("tiles", ++completed, count, "tiles");
                         }
                     });
            if (runtime)
            {
                runtime->advance("tiles", count, count, "tiles", true);
            }
            if ((config.outputMode == OutputMode::DeepZoom))
            {
                // 金字塔读取已写出的 JPEG，前一阶段的解码贴图可以全部释放。
                cache.clear();
                compositor.reset();
                reservation.reset();
                if (runtime)
                {
                    runtime->stage("building_pyramid");
                }
                if (!DeepZoomWriter::buildPyramid(folder, tileW, tileH, tilesX, tilesY, quality,
                                                   *pool, config.benchmark, runtime))
                {
                    throw std::runtime_error("DeepZoom pyramid or manifest could not be written");
                }
            }
            stats.placementMs = elapsed(start);
            finishCacheStats();
            stats.loadingMs = loadingNs.load() / 1000000.0;
            stats.failed = failures;
            stats.matched = static_cast<int>(count) - stats.failed;
            finishOverlayStats();
            if (runtime)
            {
                runtime->output(width, height, (config.outputMode == OutputMode::DeepZoom) ? "deepzoom" : "tiled",
                                stats.matched, stats.failed);
                runtime->artifact("tiles", "directory", path + "_files");
            }
            return true;
        }

        const auto &format = plan.format;
        const int rgbRows = budget.rgbRows;
        const bool stream = budget.stream;
        const bool rgbOutput = regions || (stream && format == "png") || budget.png.workers;
        std::cout << "  output: " << (stream ? "stream" : "batch") << std::endl;

        std::unique_ptr<PreviewAccumulator> preview;
        const auto encodedRows = [&](int rows)
        {
            if (runtime)
            {
                runtime->advance("output_rows", rows, height, "rows", rows == height);
            }
        };
        auto previewRows = [&](const cv::Mat &rows, int offset)
        {
            if (runtime)
            {
                runtime->checkCanceled();
                if (stream)
                {
                    encodedRows(offset + rows.rows);
                }
            }
            if (needsPreview)
            {
                const auto start = now();
                if (!preview)
                {
                    preview = std::make_unique<PreviewAccumulator>(cv::Size(width, height));
                }
                const auto inUse = stats.parallelStream ? std::min(outputThreads - 1, poolSize) : 0;
                preview->append(rows, offset, int(outputThreads - inUse));
                stats.previewMs += elapsed(start);
            }
        };

        auto place = [&](cv::Mat region, size_t index)
        {
            auto image = load(index);
            if (!image)
            {
                // Every tile is assigned before encoding. Only gaps need a background fill.
                region.setTo(cv::Scalar::all(64));
            }
            else if (rgbOutput)
            {
                // Match the encoder's channel order without converting the full strip.
                cv::cvtColor(*image, region, cv::COLOR_BGR2RGB);
            }
            else
            {
                image->copyTo(region);
            }
            finish(index);
        };

        auto fill = [&](cv::Mat &destination, int tileRow)
        {
            pressure.check();
            pool->run(tilesX,
                     [&](size_t x)
                     {
                         place(destination(cv::Rect(static_cast<int>(x) * tileW, 0, tileW, tileH)),
                               static_cast<size_t>(tileRow) * tilesX + x);
                     });
        };

        std::unique_ptr<PngStreamWriter> png;
        std::unique_ptr<ParallelPngWriter> parallelPng;
        std::unique_ptr<JpgStreamWriter> jpg;
        std::unique_ptr<BigTiffWriter> tiff;
        cv::Mat rgb;
        auto openWriter = [&]()
        {
            if (format == "png")
            {
                const bool fixedSub = stream && MOSAICRAFT_TRIAL_PNG_SUB && config.pngCompressionLevel == 1;
                if (budget.png.workers)
                {
                    try
                    {
                        parallelPng = std::make_unique<ParallelPngWriter>(stats.path, width, height,
                                                                        config.pngCompressionLevel, fixedSub, budget.png, *pool);
                    }
                    catch (const std::bad_alloc &)
                    {
                        // 并行写入器在打开文件前分配缓冲，失败可以安全回退。
                    }
                    if (parallelPng)
                    {
                        stats.pngWorkerSlots = budget.png.workers;
                        stats.pngBufferBytes = budget.png.bufferBytes;
                        std::cout << "  PNG compression workers: " << stats.pngWorkerSlots << std::endl;
                        return;
                    }
                }
                stats.pngWorkerSlots = 1;
                // 显式提高压缩级别时保留自适应滤波以优先文件大小。
                png = std::make_unique<PngStreamWriter>(stats.path, width, height, config.pngCompressionLevel,
                    fixedSub ? PNG_FILTER_SUB : PNG_ALL_FILTERS,
                    stream && MOSAICRAFT_TRIAL_PNG_FINAL_FLUSH);
            }
            else if (format == "jpg")
            {
                jpg = std::make_unique<JpgStreamWriter>(stats.path, width, height, quality);
            }
            else
            {
                tiff = std::make_unique<BigTiffWriter>(stats.path, width, height, true, MOSAICRAFT_TRIAL_TIFF_STRIPS);
            }
        };
        auto writeRows = [&](const cv::Mat &rows, int offset)
        {
            if (parallelPng)
            {
                const auto codecStart = now();
                parallelPng->writeRows(rows.data, rows.step, rows.rows);
                stats.codecMs += elapsed(codecStart);
                return;
            }
            if (png)
            {
                const auto encodeRows = [&](const cv::Mat &pixels)
                {
                    const auto codecStart = now();
                    const bool ok = png->writeRows(pixels.data, pixels.step, pixels.rows);
                    stats.codecMs += elapsed(codecStart);
                    if (!ok)
                    {
                        throw std::runtime_error("PNG rows write failed");
                    }
                };
                if (rgbOutput)
                {
                    encodeRows(rows);
                    if (!stream)
                    {
                        encodedRows(offset + rows.rows);
                    }
                }
                else
                {
                    for (int y = 0; y < rows.rows; y += rgbRows)
                    {
                        const int count = std::min(rgbRows, rows.rows - y);
                        const auto colorStart = now();
                        cv::cvtColor(rows.rowRange(y, y + count), rgb, cv::COLOR_BGR2RGB);
                        stats.colorMs += elapsed(colorStart);
                        encodeRows(rgb);
                        if (!stream)
                        {
                            encodedRows(offset + y + count);
                        }
                    }
                }
                return;
            }
            for (int y = 0; y < rows.rows; ++y)
            {
                // TIFF 行接口内部完成转换，避免在公共流程中再转换一次。
                const auto colorStart = now();
                if (!tiff)
                {
                    cv::cvtColor(rows.row(y), rgb, cv::COLOR_BGR2RGB);
                }
                stats.colorMs += elapsed(colorStart);
                const auto codecStart = now();
                const bool ok = jpg ? jpg->writeRow(rgb.data) : tiff->writeRow(offset + y, rows.ptr<uint8_t>(y));
                stats.codecMs += elapsed(codecStart);
                if (!ok)
                {
                    throw std::runtime_error("image row write failed");
                }
            }
        };
        if (stream && !regions)
        {
            openWriter();
            if (runtime)
            {
                runtime->advance("output_rows", 0, height, "rows");
            }
        }
        if (regions)
        {
            MosaicRegionRenderer renderer({tileW, tileH}, tilesX, count, [&](size_t index)
            {
                return load(index, false);
            });
            auto render = [&](cv::Rect rectangle, cv::Mat &rgb)
            {
                pressure.check();
                renderer.render(rectangle, rgb, jxl ? budget.jxlThreads : workers);
            };
            if (runtime)
            {
                runtime->stage("encoding_output");
            }
            const auto encodeStart = now();
            if (avif)
            {
                stats.avif = writeAvif(stats.path, budget.avif, config.avif, quality,
                    [&](cv::Rect rectangle, cv::Size padded, cv::Mat &rgb)
                    {
                        pressure.check();
                        renderer.renderPadded(rectangle, padded, rgb, budget.avif.threads);
                    }, runtime,
                    [&](size_t i) -> int64_t
                    {
                        // 图库拼接直接读文件，以顺序索引区分素材。普通渲染按入库 ID 共享解码。
                        if (selected[i] < 0)
                        {
                            return INT64_MIN;
                        }
                        return exactTiles ? selected[i] : recordAt(i).id;
                    },
                    [&](cv::Rect source, cv::Rect destination)
                    {
                        renderer.reuseFailures(source, destination);
                    });
            }
            else
            {
                writeJxl(stats.path, {width, height},
                         {quality, config.jxlEffort, budget.jxlThreads, budget.jxlBytes, stream}, render, runtime);
            }
            stats.encodingMs = elapsed(encodeStart);
            if (needsPreview)
            {
                if (runtime)
                {
                    runtime->stage("writing_preview");
                }
                const int rows = budget.rgbRows;
                cv::Mat strip(rows, width, CV_8UC3);
                for (int offset = 0; offset < height;)
                {
                    const int count = std::min(rows, height - offset);
                    auto part = strip.rowRange(0, count);
                    render({0, offset, width, count}, part);
                    previewRows(part, offset);
                    offset += count;
                }
            }
            failures += renderer.failures();
        }
        else if (stream && !reserveEncoder && (pngImage || config.threads > 0))
        {
            // PNG 拼贴与并行编码复用同一线程池，不在同一时刻各占一套线程。
            // 显式线程预算的串行编码也保留现有的分阶段行为。
            cv::Mat rows(tileH, width, CV_8UC3);
            for (int y = 0; y < tilesY; ++y)
            {
                const auto start = now();
                fill(rows, y);
                stats.placementMs += elapsed(start);
                const auto writing = now();
                writeRows(rows, y * tileH);
                previewRows(rows, y * tileH);
                stats.encodingMs += elapsed(writing);
            }
        }
        else if (stream)
        {
            stats.parallelStream = true;
            std::array<cv::Mat, 2> rows{cv::Mat(tileH, width, CV_8UC3), cv::Mat(tileH, width, CV_8UC3)};
            std::array<bool, 2> ready{false, false};
            std::mutex mutex;
            std::condition_variable changed;
            bool stop = false;
            std::exception_ptr error;
            // 一条生产线程协调固定工作池；两个槽位限制预取内存和背压。
            std::thread producer(
                [&]()
                {
                    try
                    {
                        for (int y = 0; y < tilesY; ++y)
                        {
                            const int slot = y % 2;
                            std::unique_lock<std::mutex> lock(mutex);
                            const auto waitStart = now();
                            changed.wait(lock, [&]() { return stop || !ready[slot]; });
                            stats.producerWaitMs += elapsed(waitStart);
                            if (stop)
                            {
                                return;
                            }
                            lock.unlock();
                            const auto start = now();
                            fill(rows[slot], y);
                            stats.placementMs += elapsed(start);
                            lock.lock();
                            ready[slot] = true;
                            changed.notify_all();
                        }
                    }
                    catch (...)
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        error = std::current_exception();
                        changed.notify_all();
                    }
                });
            try
            {
                for (int y = 0; y < tilesY; ++y)
                {
                    const int slot = y % 2;
                    std::unique_lock<std::mutex> lock(mutex);
                    const auto waitStart = now();
                    changed.wait(lock, [&]() { return ready[slot] || error; });
                    stats.consumerWaitMs += elapsed(waitStart);
                    if (error)
                    {
                        std::rethrow_exception(error);
                    }
                    lock.unlock();
                    const auto start = now();
                    writeRows(rows[slot], y * tileH);
                    previewRows(rows[slot], y * tileH);
                    stats.encodingMs += elapsed(start);
                    lock.lock();
                    ready[slot] = false;
                    changed.notify_all();
                }
            }
            catch (...)
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    stop = true;
                }
                changed.notify_all();
                producer.join();
                throw;
            }
            producer.join();
        }
        else
        {
            if (runtime)
            {
                runtime->stage("composing_output");
                runtime->advance("tiles", 0, count, "tiles");
            }
            std::atomic<size_t> completed{0};
            const auto progressBatch = std::max<size_t>(1, count / 100);
            const auto start = now();
            cv::Mat canvas(height, width, CV_8UC3);
            pool->run(count,
                     [&](size_t i)
                     {
                         if (i % 128 == 0)
                         {
                             pressure.check();
                         }
                         place(canvas(cv::Rect(static_cast<int>(i % tilesX) * tileW,
                                               static_cast<int>(i / tilesX) * tileH, tileW, tileH)), i);
                         if (runtime)
                         {
                             const auto placed = completed.fetch_add(1, std::memory_order_relaxed) + 1;
                             if (placed % progressBatch == 0)
                             {
                                 runtime->advance("tiles", placed, count, "tiles");
                             }
                         }
                     });
            stats.placementMs = elapsed(start);
            if (runtime)
            {
                runtime->advance("tiles", count, count, "tiles", true);
                // 单次编码接口无法提供可靠的完成比例，进入独立阶段避免停在拼贴的 100%。
                runtime->stage("encoding_output");
            }
            // 画布已持有全部像素，编码前释放缓存，避免和编码缓冲叠加。
            cache.clear();
            const auto encodeStart = now();
            previewRows(canvas, 0);
            if (format == "png")
            {
                encodedRows(0);
                openWriter();
                writeRows(canvas, 0);
            }
            else if (format == "tiff")
            {
                encodedRows(0);
                BigTiffWriter writer(stats.path, width, height);
                if (!writer.writeMat(canvas.data, static_cast<int>(canvas.step), encodedRows) || !writer.close())
                {
                    throw std::runtime_error("TIFF write failed");
                }
            }
            else if (!imwriteUnicode(
                         stats.path, canvas,
                         {format == "jpg" ? cv::IMWRITE_JPEG_QUALITY : cv::IMWRITE_WEBP_QUALITY, quality}))
            {
                throw std::runtime_error("image write failed");
            }
            stats.encodingMs = elapsed(encodeStart);
        }
        stats.rowCodec = parallelPng || png || jpg || tiff;
        stats.rowColorConversion = (png && !rgbOutput) || jpg;
        if (runtime && stats.rowCodec)
        {
            runtime->stage("finishing_encoding");
        }
        const auto closeStart = now();
        if ((parallelPng && !parallelPng->close()) || (png && !png->close()) ||
            (jpg && !jpg->close()) || (tiff && !tiff->close()))
        {
            throw std::runtime_error("image close failed");
        }
        parallelPng.reset();
        tiff.reset();
        stats.encodingMs += elapsed(closeStart);
        if (runtime)
        {
            runtime->output(width, height, format, static_cast<int>(count - blank) - failures.load(), failures.load());
            runtime->artifact("main", "image", stats.path, "image/" + (format == "jpg" ? std::string("jpeg") : format));
        }
        if (preview)
        {
            if (runtime)
            {
                runtime->stage("writing_preview");
            }
            const auto start = now();
            std::string previewPath;
            try
            {
                const auto &pixels = preview->image();
                cv::Mat bgr;
                if (rgbOutput)
                {
                    cv::cvtColor(pixels, bgr, cv::COLOR_RGB2BGR);
                }
                const auto &displayPixels = rgbOutput ? bgr : pixels;
                if (retainPreview)
                {
                    runtime->outputPreview(displayPixels);
                }
                if (config.generatePreview)
                {
                    auto previewFile = u8path(stats.path);
                    previewFile.replace_extension();
                    previewFile += "_preview.jpg";
                    previewPath = pathToUtf8(previewFile);
                    if (!imwriteUnicode(previewPath, displayPixels, {cv::IMWRITE_JPEG_QUALITY, PreviewAccumulator::kJpegQuality}))
                    {
                        throw std::runtime_error("JPEG could not be written");
                    }
                }
            }
            catch (const std::exception &error)
            {
                throw std::runtime_error("preview write failed: " + previewPath + "; main image saved: " +
                                         stats.path + "; " + error.what());
            }
            const double previewWriteMs = elapsed(start);
            stats.previewMs += previewWriteMs;
            stats.encodingMs += previewWriteMs;
            stats.previewPath = previewPath;
            if (runtime && !previewPath.empty())
            {
                runtime->artifact("preview", "preview", previewPath, "image/jpeg");
            }
        }
        finishCacheStats();
        if (tracePath && *tracePath)
        {
            // 只在计时之外写轨迹，避免文件 I/O 改变工作线程获取缓存锁的顺序。
            std::ofstream trace(u8path(tracePath));
            trace << uint64_t(tileW) * tileH * 3 << ' ' << stats.cacheBudgetBytes << '\n';
            for (const int id : accessTrace)
            {
                trace << id << '\n';
            }
            trace.close();
            if (!trace)
            {
                std::cerr << "Could not write output cache trace: " << tracePath << '\n';
            }
        }
        stats.loadingMs = loadingNs.load() / 1000000.0;
        stats.decodeMs = decodeNs.load() / 1000000.0;
        stats.resizeMs = resizeNs.load() / 1000000.0;
        stats.failed = failures;
        stats.matched = static_cast<int>(count - blank) - stats.failed;
        finishOverlayStats();
        return true;
    }
    catch (const std::exception &error)
    {
        if (runtime && runtime->snapshot().diagnostic.code.empty())
        {
            runtime->fail(runtime->snapshot().progress.stage == "writing_preview" ? "preview_write_failed"
                                                                                  : "output_write_failed",
                          error.what(), "outputPath", stats.path.empty() ? requestedPath : stats.path);
        }
        else if (!runtime)
        {
            std::cerr << "ERROR: output failed: " << error.what() << std::endl;
        }
        return false;
    }
}

bool writeMosaicOutput(const MosaicEngine::Config &config, const std::string &path, int tilesX, int tilesY, int tileW,
                       int tileH, const std::vector<ImageRecord> &records, const std::vector<int> &selected,
                       OutputStats &stats,
                       const TargetImage &target, RuntimeContext *runtime)
{
    return writeOutput(
        config, path, tilesX, tilesY, tileW, tileH,
        [&](size_t i) -> const ImageRecord &
        {
            return records.at(i);
        },
        selected, stats, target, runtime);
}

bool writeIndexedMosaicOutput(const MosaicEngine::Config &config, const std::string &path, int tilesX, int tilesY,
                              int tileW, int tileH, const std::vector<ImageRecord> &library,
                              const std::vector<int> &selected,
                              OutputStats &stats,
                              const TargetImage &target, RuntimeContext *runtime, std::vector<VerifiedOutputTile> verifiedTiles)
{
    const ImageRecord missing;
    return writeOutput(
        config, path, tilesX, tilesY, tileW, tileH,
        [&](size_t i) -> const ImageRecord &
        {
            return selected.at(i) < 0 ? missing : library.at(selected[i]);
        },
        selected, stats, target, runtime, nullptr, std::move(verifiedTiles));
}

bool writeIndexedMosaicOutput(const MosaicEngine::Config &config, const detail::OutputPlan &plan,
                              const std::vector<ImageRecord> &library, const std::vector<int> &selected,
                              OutputStats &stats,
                              const TargetImage &target, RuntimeContext *runtime)
{
    const ImageRecord missing;
    return writeOutput(
        config, plan.path, plan.tilesX, plan.tilesY, plan.tileWidth, plan.tileHeight,
        [&](size_t i) -> const ImageRecord &
        {
            return selected.at(i) < 0 ? missing : library.at(selected[i]);
        },
        selected, stats, target, runtime, &plan);
}

bool writeLibraryGridOutput(const MosaicEngine::Config &config, const detail::OutputPlan &plan,
                            const std::vector<ImageRecord> &ordered, OutputStats &stats, RuntimeContext &runtime)
{
    std::vector<int> selected(static_cast<size_t>(plan.tilesX) * plan.tilesY, -1);
    if (ordered.size() > selected.size())
    {
        throw std::invalid_argument("library does not fit the output grid");
    }
    std::iota(selected.begin(), selected.begin() + ordered.size(), 0);
    return writeOutput(config, plan.path, plan.tilesX, plan.tilesY, plan.tileWidth, plan.tileHeight,
        [&](size_t i) -> const ImageRecord &
        {
            return ordered[i];
        },
        selected, stats, cv::Mat(), &runtime, &plan, {}, true);
}

} // namespace mosaicraft
