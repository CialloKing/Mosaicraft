#include "MosaicOutput.h"
#include "OutputEncoding.h"
#include "MosaicRowWriter.h"
#include "core/output/avif/AvifWriter.h"
#include "core/runtime/HostMemory.h"
#include "core/output/writers/BigTiffWriter.h"
#include "core/output/writers/DeepZoomWriter.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/image/ImageCache.h"
#include "core/output/writers/JxlWriter.h"
#include "MosaicRegionRenderer.h"
#include "OutputCachePressure.h"
#include "OutputPlan.h"
#include "PreviewAccumulator.h"
#include "core/runtime/RuntimeContext.h"
#include "TileCompositor.h"
#include "core/runtime/WorkerPool.h"
#include "core/runtime/platform/UnicodeIO.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <mutex>
#include <numeric>
#include <optional>
#include <unordered_map>

namespace mosaicraft
{
using namespace output_detail;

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
        const auto emptyCount = exactTiles || avif ? std::count(selected.begin(), selected.end(), -1) : 0;
        const auto blank = exactTiles ? emptyCount : 0;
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
        for (size_t i = 0; i < count; ++i)
        {
            if (!exactTiles && selected[i] >= 0)
            {
                const auto id = recordAt(i).id;
                const auto uses = ++useCounts[id];
                reusableTiles += uses == (regions ? 1 : 2);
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
        AvifMaterialLayout materials;
        if (avif)
        {
            // 拼接的非空格使用独立顺序索引，普通渲染按入库 ID 共享解码。空格单独计作一种身份。
            materials.distinct = (exactTiles ? count - blank : useCounts.size()) + (emptyCount != 0);
            materials.hasRepeats = materials.distinct < count;
            materials.runtime = runtime;
            materials.at = [&](size_t i) -> int64_t
            {
                if (selected[i] < 0)
                {
                    return INT64_MIN;
                }
                return exactTiles ? selected[i] : recordAt(i).id;
            };
        }
        const auto budget = outputBudget(budgetConfig, plan, stats.overlayReferenceBytes, stats.overlayWorkingBytes,
                                         reusableTiles, memory, stats.overlayReferenceBytes + verifiedBytes, materials);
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
        const bool stream = budget.stream;
        const bool rgbOutput = regions || (stream && format == "png") || budget.png.workers;
        std::cout << "  output: " << (stream ? "stream" : "batch") << std::endl;

        std::unique_ptr<PreviewAccumulator> preview;
        output_detail::MosaicRowWriter encoder(config, plan, budget, stats, runtime, pool ? &*pool : nullptr,
                                                quality, rgbOutput);
        const auto encodedRows = [&](int rows) { encoder.encodedRows(rows); };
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

        if (stream && !regions)
        {
            encoder.openWriter();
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
                    materials.at,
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
        else if (stream)
        {
            const bool sequential = !reserveEncoder && (pngImage || config.threads > 0);
            encoder.writeStream(tilesY, tileH, sequential, fill, previewRows);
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
                encoder.openWriter();
                encoder.writeRows(canvas, 0);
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
        encoder.finish();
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
