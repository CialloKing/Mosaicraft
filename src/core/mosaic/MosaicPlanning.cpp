#include "MosaicPlanning.h"

#include "core/library/storage/Database.h"
#include "core/image/ImageSource.h"
#include "core/output/writers/DeepZoomLayout.h"
#include "core/mosaic/matching/MatchingBatch.h"
#include "core/output/MosaicOutput.h"
#include "MosaicSelection.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/runtime/NumericParsing.h"
#include "core/app/RequestValidation.h"
#include "core/output/TileCompositor.h"
#include "core/runtime/platform/UnicodeIO.h"
#include <opencv2/imgproc.hpp>

#include <charconv>
#include <array>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace mosaicraft
{
namespace
{
constexpr uint64_t MiB = 1024 * 1024;

uint64_t boundedBytes(long double value)
{
    constexpr auto maximum = std::numeric_limits<uint64_t>::max();
    return value >= static_cast<long double>(maximum) ? maximum : static_cast<uint64_t>(value);
}

uint64_t divUp(uint64_t value, uint64_t divisor)
{
    return value / divisor + (value % divisor != 0);
}

// 仅缓存最近一张目标图的头部信息，调整表单参数时不重复解析容器。
cv::Size sourceSize(const std::string &input, std::string &format)
{
    const auto path = std::filesystem::absolute(u8path(input)).lexically_normal();
    std::error_code error;
    const auto bytes = std::filesystem::file_size(path, error);
    if (error)
    {
        return {};
    }
    const auto modified = std::filesystem::last_write_time(path, error);
    if (error)
    {
        return {};
    }
    static std::mutex mutex;
    static std::filesystem::path cachedPath;
    static std::filesystem::file_time_type cachedModified;
    static uintmax_t cachedBytes = 0;
    static cv::Size cachedSize;
    static std::string cachedFormat;
    const std::lock_guard<std::mutex> lock(mutex);
    if (path == cachedPath && modified == cachedModified && bytes == cachedBytes)
    {
        format = cachedFormat;
        return cachedSize;
    }
    try
    {
        const auto source = openImageSource(pathToUtf8(path));
        const auto size = source->metadata().size();
        format = cachedFormat = source->metadata().format;
        cachedPath = path;
        cachedModified = modified;
        cachedBytes = bytes;
        cachedSize = size;
        return size;
    }
    catch (const std::exception &)
    {
        return {};
    }
}

void estimateFileRange(MosaicPlan &plan, const MosaicEngine::Config &config, bool ownershipMarker)
{
    uint64_t width = plan.output.width, height = plan.output.height;
    long double pixels = static_cast<long double>(width) * height;
    uint64_t metadataFiles = ownershipMarker ? 1 : 0;
    plan.files = plan.mode == "single" ? 1 : uint64_t(plan.output.tilesX) * plan.output.tilesY;
    if (plan.mode == "deepzoom")
    {
        metadataFiles += 2; // DZI 清单和查看页。
        plan.files = 0;
        pixels = 0;
        for (const auto &level : deepZoomLevels(plan.output.width, plan.output.height))
        {
            plan.files += level.files();
            pixels += static_cast<long double>(level.width) * level.height;
        }
    }
    plan.files += metadataFiles;
    if (config.generatePreview)
    {
        ++plan.files;
    }

    const auto &format = plan.output.format;
    if (detail::isSingleImageOnlyFormat(format))
    {
        // 新编码器的压缩率未校准；仍可用实际抽样估算文件体积。
        return;
    }
    const double compression = config.pngCompressionLevel / 9.0;
    // 平色、渐变和随机纹理实测的每像素字节数加余量，供尚无选图时预估。
    double low = 0.003, high = 3.2;
    if (format == "jpg" || format == "webp")
    {
        constexpr std::array<int, 5> quality{1, 25, 50, 75, 100};
        constexpr std::array<double, 5> jpg{0.065, 0.29, 0.48, 0.71, 2.30};
        constexpr std::array<double, 5> webp{0.21, 0.49, 0.62, 0.74, 1.32};
        const auto &bounds = format == "jpg" ? jpg : webp;
        const int level = config.qualityFor(format);
        const auto end = std::lower_bound(quality.begin() + 1, quality.end(), level) - quality.begin();
        const double t = double(level - quality[end - 1]) / (quality[end] - quality[end - 1]);
        high = bounds[end - 1] + t * (bounds[end] - bounds[end - 1]);
        low = format == "jpg" ? 0.012 : 0.001;
    }
    else if (format == "png")
    {
        low = 0.005 - 0.002 * compression;
    }
    else if (plan.rawBytes >= 400 * MiB)
    {
        // BigTIFF 在此阈值后使用未压缩条带。
        plan.fileBytes = {plan.rawBytes, boundedBytes(pixels * 3 + height * 24.0L + 8.0L * MiB)};
        return;
    }
    else
    {
        low = 0.015;
        high = 4.7;
    }
    const uint64_t jpegFiles = format == "jpg" ? plan.files - metadataFiles - config.generatePreview : 0;
    const long double headers = 700.0L * jpegFiles + 512.0L * (plan.files - jpegFiles) +
                                (plan.mode == "deepzoom" ? 4096.0L : 0);
    const long double preview = config.generatePreview ? 8.0L * MiB : 0;
    plan.fileBytes = {boundedBytes(pixels * low + 600.0L * jpegFiles),
                      boundedBytes(pixels * high + headers + preview)};
}
} // namespace

bool resolveTargetGeometry(int width, int height, const MosaicEngine::Config &config,
                           TargetGeometry &geometry, std::string &error)
{
    if (!validImageSize(width, height, kMaxImageDimension * kMaxImageDimension))
    {
        error = "Invalid target size or axis exceeds 1 million pixels.";
        return false;
    }
    // 便携工程会保留原尺寸的独立目标资源，在读取像素和匹配之前检查其格式上限。
    if (config.outputMode == OutputMode::Html && !validImageSize(width, height))
    {
        error = "HTML project target exceeds 100 million pixels";
        return false;
    }
    int64_t workingWidth = width, workingHeight = height;
    if (config.targetPercentMilli > 0)
    {
        constexpr int64_t denominator = 100 * kTargetPercentUnit, half = denominator / 2;
        // Bound the product before multiplying, allowing values that round down to the axis limit.
        constexpr int64_t maxNumerator = kMaxImageDimension * denominator + half - 1;
        if (config.targetPercentMilli > maxNumerator / std::max(width, height))
        {
            error = "Target resize exceeds 1 million pixels on an axis.";
            return false;
        }
        workingWidth = std::max<int64_t>(1, (width * config.targetPercentMilli + half) / denominator);
        workingHeight = std::max<int64_t>(1, (height * config.targetPercentMilli + half) / denominator);
    }
    else
    {
        workingWidth = config.outW > 0 ? config.outW : config.outH > 0
            ? std::max<int64_t>(1, std::llround(static_cast<double>(width) * config.outH / height)) : width;
        workingHeight = config.outH > 0 ? config.outH : config.outW > 0
            ? std::max<int64_t>(1, std::llround(static_cast<double>(height) * config.outW / width)) : height;
    }
    if (!validImageSize(workingWidth, workingHeight, kMaxResizedTargetPixels))
    {
        error = "Target resize exceeds 1 million pixels on an axis or 10 billion pixels in total.";
        return false;
    }
    geometry = {static_cast<int>(workingWidth), static_cast<int>(workingHeight),
                static_cast<int>(divUp(workingWidth, config.tileW)), static_cast<int>(divUp(workingHeight, config.tileH))};
    return true;
}

void resizeTarget(cv::Mat &target, const TargetGeometry &geometry)
{
    if (target.cols != geometry.width || target.rows != geometry.height)
    {
        cv::resize(target, target, cv::Size(geometry.width, geometry.height), 0, 0, cv::INTER_AREA);
    }
}

void padTarget(cv::Mat &target, const MosaicEngine::Config &config, int columns, int rows)
{
    const int right = columns * config.tileW - target.cols;
    const int bottom = rows * config.tileH - target.rows;
    if (right > 0 || bottom > 0)
    {
        cv::copyMakeBorder(target, target, 0, bottom, 0, right, cv::BORDER_REFLECT);
    }
}

bool readLibraryDimensions(Database &database, int &width, int &height)
{
    const auto w = database.getMeta("feature_w");
    const auto h = database.getMeta("feature_h");
    const auto parseWidth = std::from_chars(w.data(), w.data() + w.size(), width);
    const auto parseHeight = std::from_chars(h.data(), h.data() + h.size(), height);
    return parseWidth.ec == std::errc{} && parseWidth.ptr == w.data() + w.size() &&
           parseHeight.ec == std::errc{} && parseHeight.ptr == h.data() + h.size() &&
           width <= 8192 && height <= 8192 && validImageSize(width, height);
}

bool orientOutputTile(MosaicEngine::Config &config, int libraryWidth, int libraryHeight)
{
    if (!config.outputTileExplicit && config.nativeTileW == 180 && config.nativeTileH == 320 && libraryWidth > libraryHeight)
    {
        config.nativeTileW = 320;
        config.nativeTileH = 180;
        return true;
    }
    return false;
}

ServiceResult planMosaic(MosaicRequest request, MosaicPlan &plan, const MosaicSelection *selection,
                         RuntimeContext *runtime)
{
    plan = {};
    std::string error, field;
    if (!validateMosaicRequest(request, error, &field))
    {
        return ServiceResult::failure(1, error, "invalid_argument", field);
    }
    std::error_code pathError;
    if (!request.directoryOutput && std::filesystem::is_directory(u8path(request.outputPath), pathError))
    {
        return ServiceResult::failure(1, "outputPath is a directory", "invalid_argument", "outputPath");
    }
    const auto size = sourceSize(request.inputPath, plan.sourceFormat);
    if (size.empty())
    {
        return ServiceResult::failure(1, "cannot read target image", "input_unreadable", "inputPath");
    }
    auto &config = request.config;
    plan.sourceWidth = size.width;
    plan.sourceHeight = size.height;
    if (!resolveTargetGeometry(size.width, size.height, config, plan.target, error))
    {
        return ServiceResult::failure(1, error, "invalid_argument", "config");
    }
    Database database(resolveDbPathForService(request.dbPath), Database::OpenMode::ReadOnly);
    if (!database.isOpen())
    {
        return ServiceResult::failure(2, database.error(), database.errorCode(), "dbPath");
    }
    plan.libraryCount = database.totalCount();
    if (!readLibraryDimensions(database, plan.libraryWidth, plan.libraryHeight))
    {
        return ServiceResult::failure(2, "invalid library feature dimensions", "library_incompatible", "dbPath");
    }
    if (plan.libraryCount <= 0)
    {
        return ServiceResult::failure(2, "database is empty", "library_unavailable", "dbPath");
    }
    orientOutputTile(config, plan.libraryWidth, plan.libraryHeight);
    const bool single = config.outputMode == OutputMode::Image;
    const bool directoryPublication = request.atomicOutput && request.directoryOutput;
    const auto base = detail::mosaicOutputBase(request.outputPath, directoryPublication, config.outputMode);
    detail::OutputFormat format;
    if (!detail::resolveOutputFormat(request.inputPath, request.outputPath, config.outputFormat, config.formatExplicit,
                                     single, format, error, &field) ||
        !detail::makeOutputPlan(format, base, plan.target.columns, plan.target.rows,
                                config.nativeTileW, config.nativeTileH, single, plan.output, error))
    {
        return ServiceResult::failure(1, error, "invalid_argument", field.empty() ? "format" : field);
    }
    plan.mode = config.outputMode == OutputMode::Html       ? "html"
                : config.outputMode == OutputMode::DeepZoom ? "deepzoom"
                : config.outputMode == OutputMode::Tiles    ? "tiled"
                                                            : "single";
    if (!single && config.outputMode != OutputMode::Html)
    {
        plan.output.format = "jpg"; // 分块与 DeepZoom 的实际编码器固定为 JPEG。
        plan.output.path += (config.outputMode == OutputMode::DeepZoom) ? ".dzi" : "_files/0";
    }
    if (plan.output.scaled)
    {
        plan.warnings.push_back("output_scaled");
    }
    if (plan.output.formatChanged)
    {
        plan.warnings.push_back("output_format_changed");
    }
    if (std::abs(double(plan.libraryWidth) / plan.libraryHeight - double(plan.output.tileWidth) / plan.output.tileHeight) > 0.02)
    {
        plan.warnings.push_back("tile_aspect_mismatch");
    }
    const double targetAspect = double(plan.target.width) / plan.target.height;
    const double outputAspect = double(plan.output.width) / plan.output.height;
    if (std::abs(outputAspect / targetAspect - 1.0) > 0.02)
    {
        plan.warnings.push_back("output_aspect_mismatch");
    }

    const uint64_t count = uint64_t(plan.target.columns) * plan.target.rows;
    if (selection && (selection->columns != plan.target.columns || selection->rows != plan.target.rows ||
                      selection->imageIds.size() != count))
    {
        return ServiceResult::failure(1, "target grid changed", "preview_stale");
    }
    const uint64_t targetBytes = uint64_t(plan.target.columns) * plan.target.rows * config.tileW * config.tileH * 3;
    const auto workingBytes = std::min(targetBytes, ImageRead{}.budget());
    const int candidates = std::min(config.candidates, plan.libraryCount);
    const auto limits = hostMatchingLimits();
    const auto rows = std::min<uint64_t>(count, matchingBatchRows(limits, plan.libraryWidth, plan.libraryHeight,
                                                                  candidates, plan.libraryCount, false));
    const uint64_t basicMatching = workingBytes + count * sizeof(int) + cpuMatchingBufferBytes(rows, candidates);
    plan.matchingRam = {basicMatching, basicMatching + limits.hostBytes +
                         std::min<uint64_t>(limits.featureBytes, uint64_t(plan.libraryCount) * LibraryFeatureStore::Reader::rowBytes) +
                         uint64_t(plan.libraryCount) * 1536};
    if (config.outputMode == OutputMode::Html)
    {
        // 未完成匹配时只能给唯一素材数量的范围；不用整幅图片压缩率估算工程。
        std::vector<uint64_t> sizes;
        for (const auto &record : database.metadataRecords(false))
        {
            std::error_code error;
            const auto bytes = std::filesystem::file_size(u8path(record.filePath), error);
            if (!error)
            {
                sizes.push_back(bytes);
            }
        }
        std::sort(sizes.begin(), sizes.end(), std::greater<uint64_t>());
        const size_t unique = std::min<uint64_t>(count, sizes.size());
        uint64_t originals = 0;
        for (size_t i = 0; i < unique; ++i)
        {
            originals += sizes[i];
        }
        const uint64_t pixels = uint64_t(plan.libraryWidth) * plan.libraryHeight;
        plan.files = 5 + unique * 4;
        plan.fileBytes = {
            sizes.empty() ? 0 : sizes.back(),
            boundedBytes(originals +
                         static_cast<long double>(unique) * (pixels * 3 + (32 * 32 + 128 * 128) * 3 + 2048) +
                         targetBytes * 1.1L + count * 24.0L + 16 * MiB)};
        plan.output.format = "html";
        plan.output.path = request.outputPath;
        plan.rawBytes = uint64_t(plan.output.width) * plan.output.height * 3;
        plan.writeMode = "project";
        plan.writingRam = {targetBytes + 16 * MiB, targetBytes + 64 * MiB + pixels * 6};
        return ServiceResult::success();
    }
#ifdef MOSAICRAFT_CUDA
    if (config.useGpu)
    {
        const uint64_t imageBytes = uint64_t(plan.libraryWidth) * plan.libraryHeight * 3;
        const auto scratch = gpuMatchingBufferBytes(rows, imageBytes, candidates, config.analyze);
        plan.matchingVram = ByteRange{scratch, scratch + std::min<uint64_t>(512 * MiB, imageBytes * plan.libraryCount)};
    }
#endif
    const uint64_t overlay = config.overlayStrength > 0 ? TileCompositor::workingBytes({plan.output.tileWidth, plan.output.tileHeight}) : 0;
    const auto workers = std::min<uint64_t>(count, outputThreadLimit(config, plan.output));
    // 至少使用两次的素材才会进入缓存，选图之前用图库和格数给出上界。
    OutputBudget budget{};
    try
    {
        AvifMaterialLayout materials;
        if (selection && plan.output.format == "avif" && config.overlayStrength == 0)
        {
            // 手动替换后 assets 可能还保留旧素材。只看最终格位，空格也和写出时一样参与判重。
            std::unordered_set<int> seen;
            for (const int id : selection->imageIds)
            {
                seen.insert(id);
            }
            materials.hasRepeats = seen.size() < selection->imageIds.size();
            materials.distinct = seen.size();
            materials.at = [&](size_t i)
            {
                return selection->imageIds[i];
            };
            materials.runtime = runtime;
        }
        const auto reusable = std::min<uint64_t>(plan.libraryCount,
            detail::isSingleImageOnlyFormat(plan.output.format) ? count : count / 2);
        budget = outputBudget(config, plan.output, config.overlayStrength > 0 ? workingBytes : 0,
                              overlay * workers, reusable, outputHostMemory(), 0, materials);
    }
    catch (const std::invalid_argument &error)
    {
        return ServiceResult::failure(1, error.what(), "invalid_argument", "format");
    }
    if (plan.output.format == "avif")
    {
        plan.avif = budget.avif;
        if (budget.avif.grid)
        {
            plan.warnings.push_back("avif_grid_viewer_limits");
        }
    }
    if (auto error = outputMemoryError(plan.output, budget); !error.empty())
    {
        return ServiceResult::failure(3, error, "out_of_memory", "format");
    }
    plan.rawBytes = budget.rawBytes;
    plan.writeMode = single ? (budget.stream ? "stream" : "batch") : "tiles";
    const auto minimum = plan.avif ? uint64_t(plan.avif->tile.width) * plan.avif->tile.height * 3
        : plan.output.format == "jxl" ? uint64_t(plan.output.tileWidth) * plan.output.tileHeight * 3
                                                    : budget.stream ? budget.rowBytes : budget.rawBytes;
    plan.writingRam = single ? ByteRange{minimum,
                                         budget.stream ? budget.streamBytes : budget.batchBytes}
                             : ByteRange{uint64_t(plan.output.tileWidth) * plan.output.tileHeight * 3, budget.streamBytes};
    estimateFileRange(plan, config, directoryPublication);
    return ServiceResult::success();
}
} // namespace mosaicraft
