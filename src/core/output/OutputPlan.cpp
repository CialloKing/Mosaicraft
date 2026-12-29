#include "OutputPlan.h"
#include "core/runtime/ExecutionOptions.h"
#include "core/runtime/platform/UnicodeIO.h"
#include <algorithm>
#include <cctype>
#include <limits>

namespace mosaicraft
{
namespace detail
{
namespace
{
std::string extensionFormat(const std::string &path)
{
    const auto extension = pathToUtf8(u8path(path).extension());
    return normalizeOutputFormat(extension.empty() ? std::string{} : extension.substr(1));
}
} // namespace

bool isSingleImageOnlyFormat(const std::string &format)
{
    return format == "jxl" || format == "avif";
}

int defaultOutputQuality(const std::string &format)
{
    return format == "jxl" || format == "avif" ? 70 : 100;
}

bool isSingleImageFormat(const std::string &format)
{
    return format == "jpg" || format == "png" || format == "webp" || format == "tiff" || isSingleImageOnlyFormat(format);
}

std::string normalizeOutputFormat(std::string format)
{
    std::transform(format.begin(), format.end(), format.begin(),
                   [](unsigned char value)
                   {
                       return static_cast<char>(std::tolower(value));
                   });
    if (format == "jpeg")
    {
        return "jpg";
    }
    if (format == "tif")
    {
        return "tiff";
    }
    return format;
}

bool resolveOutputFormat(const std::string &inputPath, const std::string &outputPath,
                         const std::string &requestedFormat, bool explicitFormat, bool singleImage,
                         OutputFormat &result, std::string &error, std::string *field)
{
    result = {};
    if (explicitFormat || !singleImage)
    {
        result = {normalizeOutputFormat(requestedFormat), explicitFormat ? "explicit" : "fallback"};
    }
    else if (!u8path(outputPath).extension().empty())
    {
        result = {extensionFormat(outputPath), "output_extension"};
    }
    else
    {
        result = {extensionFormat(inputPath), "input_extension"};
        if (!isSingleImageFormat(result.format))
        {
            result = {"png", "fallback"};
        }
    }
    const bool imageOnly = !singleImage && isSingleImageOnlyFormat(result.format);
    if (!isSingleImageFormat(result.format) || imageOnly)
    {
        if (field)
        {
            *field = result.source == "output_extension" ? "outputPath" : "format";
        }
        error = imageOnly ? "JXL and AVIF require single-image output"
                          : "output format must be jpg, png, webp, tiff, jxl or avif";
        return false;
    }
    return true;
}

std::string outputPathForFormat(const std::string &path, const std::string &format)
{
    // 合法别名及大小写属于用户文件名；只有缺失或冲突时才改后缀。
    if (extensionFormat(path) == format)
    {
        return path;
    }
    auto result = u8path(path);
    result.replace_extension("." + format);
    return pathToUtf8(result);
}

std::string mosaicOutputBase(const std::string &path, bool directoryOutput, OutputMode mode)
{
    if (directoryOutput && (mode == OutputMode::Tiles || mode == OutputMode::DeepZoom))
    {
        // 目录是发布单元；图块和查看页共享其中的 index 基名。
        return pathToUtf8(u8path(path) / "index");
    }
    return path;
}

bool makeOutputPlan(const OutputFormat &format, const std::string &path, int tilesX, int tilesY,
                    int tileWidth, int tileHeight, bool singleImage, OutputPlan &result, std::string &error,
                    bool preserveTileSize)
{
    result = {};
    if (tilesX <= 0 || tilesY <= 0 || tileWidth <= 0 || tileHeight <= 0 || !isSingleImageFormat(format.format) ||
        (!singleImage && isSingleImageOnlyFormat(format.format)))
    {
        error = "invalid output grid, tile dimensions or format";
        return false;
    }
    result.formatSource = format.source;
    result.requestedFormat = result.format = format.format;
    result.originalTileWidth = result.tileWidth = tileWidth;
    result.originalTileHeight = result.tileHeight = tileHeight;
    result.tilesX = tilesX;
    result.tilesY = tilesY;
    result.originalWidth = static_cast<int64_t>(tilesX) * tileWidth;
    result.originalHeight = static_cast<int64_t>(tilesY) * tileHeight;
    const int limit = format.format == "jpg" ? 65500 : format.format == "webp" ? 16383 : 0;
    const int64_t longest = std::max(result.originalWidth, result.originalHeight);
    if (format.format == "avif" && longest > 256LL * 8192)
    {
        error = "output dimension exceeds the maximum AVIF Grid coverage";
        return false;
    }
    if (format.format == "jxl")
    {
        constexpr int64_t maxAxis = 1LL << 30;
        constexpr int64_t maxPixels = 1LL << 40;
        if (longest > maxAxis || result.originalWidth > maxPixels / result.originalHeight)
        {
            error = std::to_string(result.originalWidth) + " x " + std::to_string(result.originalHeight) +
                    " exceeds the " + format.format + " output limit of " + std::to_string(maxAxis) +
                    " pixels per side and " + std::to_string(maxPixels) + " pixels total. Choose " +
                    "PNG or TIFF for full size.";
            return false;
        }
    }
    if (singleImage && limit && longest > limit)
    {
        if (preserveTileSize)
        {
            error = std::to_string(result.originalWidth) + " x " + std::to_string(result.originalHeight) +
                    " exceeds the " + format.format + " limit of " + std::to_string(limit) +
                    " pixels per side. Choose a compatible format such as PNG or TIFF.";
            return false;
        }
        if (format.source != "explicit")
        {
            result.format = "png";
            result.formatChanged = true;
        }
        else
        {
            // 每块至少占一个像素；块数超限时不能靠 clamp(1) 假装适配成功。
            if (tilesX > limit || tilesY > limit)
            {
                error = "output grid exceeds " + format.format + " dimension limit " + std::to_string(limit) +
                        "; tiles cannot shrink below one pixel. Choose --format png/tiff or --mode tiles.";
                return false;
            }
            // 同一缩放比例用整数计算，避免浮点临界值使向下取整出现一像素误差。
            result.tileWidth = static_cast<int>(std::max<int64_t>(1, static_cast<int64_t>(tileWidth) * limit / longest));
            result.tileHeight = static_cast<int>(std::max<int64_t>(1, static_cast<int64_t>(tileHeight) * limit / longest));
            result.scaled = true;
        }
    }
    const int64_t width = static_cast<int64_t>(tilesX) * result.tileWidth;
    const int64_t height = static_cast<int64_t>(tilesY) * result.tileHeight;
    if (width > std::numeric_limits<int>::max() || height > std::numeric_limits<int>::max() ||
        (singleImage && limit && result.format != "png" && (width > limit || height > limit)))
    {
        error = "output dimensions exceed the selected encoder or INT_MAX limit";
        return false;
    }
    result.width = static_cast<int>(width);
    result.height = static_cast<int>(height);
    result.path = singleImage ? outputPathForFormat(path, result.format) : path;
    return true;
}

} // namespace detail
} // namespace mosaicraft
