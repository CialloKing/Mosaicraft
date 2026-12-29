#include "MosaicPlanning.h"
#include "core/output/avif/AvifTileEncoder.h"
#include "core/output/avif/AvifWriter.h"
#include "core/output/MosaicRegionRenderer.h"
#include "core/output/writers/DeepZoomLayout.h"
#include "core/image/ImageCache.h"
#include "core/output/writers/JxlWriter.h"
#include "MosaicSelection.h"
#include "core/output/TileCompositor.h"
#include "core/runtime/platform/UnicodeIO.h"
#include <opencv2/imgcodecs.hpp>

namespace mosaicraft
{
ServiceResult sampleMosaicSize(const MosaicRequest &request, const MosaicSelection &selection,
                               FileSizeSample &sample, RuntimeContext *runtime)
{
    if (runtime)
    {
        runtime->stage("validating");
    }
    if (request.config.outputMode == OutputMode::Html)
    {
        return ServiceResult::failure(1, "HTML size is estimated from unique assets, not image compression samples",
                                      "sample_unavailable");
    }
    const std::unique_lock<std::mutex> pipeline(pipelineMutex(), std::try_to_lock);
    if (!pipeline.owns_lock())
    {
        return ServiceResult::failure(1, "another task is running", "library_busy");
    }
    sample = {};
    MosaicPlan plan;
    if (auto result = planMosaic(request, plan, &selection, runtime); !result.ok)
    {
        return result;
    }
    const auto &cfg = request.config;
    if (!MosaicEngine::selectionCurrent(request.inputPath, resolveDbPathForService(request.dbPath), cfg, selection))
    {
        return ServiceResult::failure(1, "preview has changed", "preview_stale");
    }
    const auto finish = [&](long double estimate, bool complete)
    {
        estimate = std::min<long double>(estimate, std::numeric_limits<uint64_t>::max() / 4);
        const uint64_t previewBudget = cfg.generatePreview ? 8ULL * 1024 * 1024 : 0;
        sample.bytes = {static_cast<uint64_t>(estimate * (complete ? 0.97 : 0.65)),
                        static_cast<uint64_t>(estimate * (complete ? 1.03 : 1.50)) + previewBudget};
        return runtime ? runtimeResult(ServiceResult::success(), *runtime) : ServiceResult::success();
    };
    const auto &out = plan.output;
    const int64_t tilePixels = int64_t(out.tileWidth) * out.tileHeight;
    const bool pyramid = plan.mode == "deepzoom";
    // 极窄的样本每层最多缩减一半，给所有低分辨率层预留同等像素预算。
    const int64_t maxPixels = pyramid ? 1950000 : 4000000;
    if (tilePixels > maxPixels)
    {
        return ServiceResult::failure(1, "one output tile exceeds the sample budget", "sample_unavailable");
    }
    const auto task = imageRead(runtime, cfg.threads);
    std::unique_ptr<TileCompositor> compositor;
    if (cfg.overlayStrength > 0)
    {
        // selectionCurrent 已核对目标版本。
        const auto target = selection.restoreTarget(request, task, true);
        if (target.empty())
        {
            return ServiceResult::failure(1, "target grid changed", "preview_stale");
        }
        compositor = std::make_unique<TileCompositor>(target, selection.columns, selection.rows,
                                                     cv::Size(out.tileWidth, out.tileHeight));
    }
    const int quality = cfg.qualityFor(out.format);
    ImageCache cache(32 * 1024 * 1024);
    uint64_t placedTiles = 0;
    const auto load = [&](size_t position) -> ImageCache::Image
    {
        const int id = selection.imageIds[position];
        const auto found = selection.assets.find(id);
        if (found == selection.assets.end())
        {
            return {};
        }
        auto image = cache.getShared(id, found->second.path, out.tileWidth, out.tileHeight);
        if (image)
        {
            ++placedTiles;
            if (compositor)
            {
                cv::Mat reference, adjusted;
                compositor->sample(position, reference, task);
                cv::addWeighted(*image, 1.0 - cfg.overlayStrength, reference, cfg.overlayStrength, 0.0, adjusted);
                return std::make_shared<const cv::Mat>(std::move(adjusted));
            }
        }
        return image;
    };
    if (runtime)
    {
        runtime->stage("sampling_size");
        if (plan.avif)
        {
            runtime->planAvifOutput(*plan.avif);
        }
    }
    if (plan.avif && plan.avif->grid)
    {
        try
        {
            MosaicRegionRenderer renderer({out.tileWidth, out.tileHeight}, selection.columns, selection.imageIds.size(),
                [&](size_t position)
                {
                    if (runtime)
                    {
                        runtime->checkCanceled();
                    }
                    return load(position);
                });
            const auto grid = measureAvifGrid(*plan.avif, cfg.avif, quality,
                [&](cv::Rect region, cv::Size padded, cv::Mat &rgb)
                {
                    renderer.renderPadded(region, padded, rgb, 1);
                }, runtime, [&](size_t position) { return selection.imageIds[position]; }, maxPixels);
            if (!placedTiles)
            {
                return ServiceResult::failure(1, "not enough sample regions", "sample_unavailable");
            }
            sample.regions = int(grid.regions);
            sample.pixels = grid.pixels;
            return finish(grid.bytes, grid.complete);
        }
        catch (const std::exception &error)
        {
            if (runtime && runtime->cancellationRequested())
            {
                return ServiceResult::failure(1, "sampling canceled", "preview_canceled");
            }
            return ServiceResult::failure(1, error.what(), "sample_unavailable");
        }
    }
    const bool full = (plan.mode != "tiled" || selection.imageIds.size() == 1) &&
                      int64_t(out.width) * out.height <= maxPixels;
    const int strata = std::min<int64_t>(4, std::sqrt(maxPixels / tilePixels));
    const int side = std::max(1, static_cast<int>(std::sqrt(maxPixels / (strata * strata * tilePixels))));
    const int regionW = full ? selection.columns : plan.mode == "tiled" ? 1 : std::min(side, selection.columns);
    const int regionH = full ? selection.rows : plan.mode == "tiled" ? 1 : std::min(side, selection.rows);
    const int strataX = full ? 1 : std::min(strata, (selection.columns + regionW - 1) / regionW);
    const int strataY = full ? 1 : std::min(strata, (selection.rows + regionH - 1) / regionH);

    std::vector<int> codec;
    if (out.format == "png")
    {
        codec = {cv::IMWRITE_PNG_COMPRESSION, cfg.pngCompressionLevel};
    }
    else if (out.format == "tiff")
    {
        codec = {cv::IMWRITE_TIFF_COMPRESSION, plan.rawBytes < 400ULL * 1024 * 1024 ? 5 : 1};
    }
    else
    {
        codec = {out.format == "webp" ? cv::IMWRITE_WEBP_QUALITY : cv::IMWRITE_JPEG_QUALITY, quality};
    }
    uint64_t encodedBytes = 0;
    uint64_t primaryPixels = 0;
    const auto levels = pyramid ? deepZoomLevels(out.width, out.height) : std::vector<DeepZoomLevel>{};
    std::vector<uint64_t> levelPayload(levels.size()), levelPixels(levels.size());
    std::vector<unsigned char> encoded;
    size_t jpegOverhead = 0;
    if (pyramid)
    {
        cv::imencode(".jpg", cv::Mat(1, 1, CV_8UC3, cv::Scalar()), encoded, codec);
        jpegOverhead = encoded.size();
    }
    const int regionCount = strataX * strataY;
    if (runtime)
    {
        runtime->advance("sample_regions", 0, regionCount, "regions", true);
    }
    for (int ry = 0; ry < strataY; ++ry)
    {
        for (int rx = 0; rx < strataX; ++rx)
        {
            const int left = rx * (selection.columns - regionW) / std::max(1, strataX - 1);
            const int top = ry * (selection.rows - regionH) / std::max(1, strataY - 1);
            cv::Mat pixels(regionH * out.tileHeight, regionW * out.tileWidth, CV_8UC3, cv::Scalar());
            for (int y = 0; y < regionH; ++y)
            {
                for (int x = 0; x < regionW; ++x)
                {
                    if (runtime && runtime->cancellationRequested())
                    {
                        return ServiceResult::failure(1, "sampling canceled", "preview_canceled");
                    }
                    const size_t position = size_t(top + y) * selection.columns + left + x;
                    if (auto image = load(position))
                    {
                        image->copyTo(pixels(cv::Rect(x * out.tileWidth, y * out.tileHeight, out.tileWidth, out.tileHeight)));
                    }
                }
            }
            if (out.format == "jxl")
            {
                try
                {
                    encodedBytes += measureJxl(pixels.size(), quality, cfg.jxlEffort, plan.writeMode == "stream",
                        [&](cv::Rect rect, cv::Mat &rgb)
                        {
                            cv::cvtColor(pixels(rect), rgb, cv::COLOR_BGR2RGB);
                        }, runtime, cfg.threads);
                }
                catch (const std::exception &error)
                {
                    return ServiceResult::failure(1, error.what(), "sample_unavailable");
                }
            }
            else if (plan.avif)
            {
                try
                {
                    cv::Mat rgb;
                    cv::cvtColor(pixels, rgb, cv::COLOR_BGR2RGB);
                    encodedBytes += encodeAvif(rgb, *plan.avif, cfg.avif, quality)->data.size;
                }
                catch (const std::exception &error)
                {
                    return ServiceResult::failure(1, error.what(), "sample_unavailable");
                }
            }
            else if (!cv::imencode("." + out.format, pixels, encoded, codec))
            {
                return ServiceResult::failure(1, "sample encoding failed", "sample_unavailable");
            }
            else
            {
                encodedBytes += encoded.size();
            }
            sample.pixels += pixels.total();
            primaryPixels += pixels.total();
            ++sample.regions;
            if (pyramid)
            {
                // 按层分别测有效负载，以该层的实际 JPEG 数量补回固定开销。
                for (size_t level = 0; level < levels.size(); ++level)
                {
                    if (runtime && runtime->cancellationRequested())
                    {
                        return ServiceResult::failure(1, "sampling canceled", "preview_canceled");
                    }
                    levelPixels[level] += pixels.total();
                    levelPayload[level] += encoded.size() - std::min(encoded.size(), jpegOverhead);
                    if (level + 1 == levels.size())
                    {
                        break;
                    }
                    const cv::Size half(pixels.cols / 2 + pixels.cols % 2, pixels.rows / 2 + pixels.rows % 2);
                    cv::resize(pixels, pixels, half, 0, 0, cv::INTER_AREA);
                    if (!cv::imencode(".jpg", pixels, encoded, codec))
                    {
                        return ServiceResult::failure(1, "sample encoding failed", "sample_unavailable");
                    }
                    sample.pixels += pixels.total();
                }
            }
            if (runtime)
            {
                runtime->advance("sample_regions", sample.regions, regionCount, "regions", sample.regions == regionCount);
            }
        }
    }
    if ((!full && sample.regions < 2) || placedTiles == 0)
    {
        return ServiceResult::failure(1, "not enough sample regions", "sample_unavailable");
    }
    const long double outputPixels = static_cast<long double>(out.width) * out.height;
    long double estimate = static_cast<long double>(encodedBytes) / primaryPixels * outputPixels;
    if (pyramid)
    {
        estimate = 4096; // DZI 清单和查看页。
        for (size_t i = 0; i < levels.size(); ++i)
        {
            const auto &level = levels[i];
            estimate += static_cast<long double>(levelPayload[i]) / levelPixels[i] * level.width * level.height +
                        static_cast<long double>(jpegOverhead) * level.files();
        }
    }
    return finish(estimate, full && out.format != "tiff" && out.format != "jxl" && plan.writeMode == "batch");
}
} // namespace mosaicraft
