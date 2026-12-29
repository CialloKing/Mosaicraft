#pragma once

#include <opencv2/core.hpp>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mosaicraft
{
class RuntimeContext;

struct ImageMetadata
{
    uint64_t width = 0, height = 0;
    uint32_t channels = 3, bitDepth = 8;
    std::string format;
    bool hasAlpha = false, isAnimated = false, supportsEfficientRegionRead = false;
    std::string colorSpace;
    std::vector<uint8_t> icc;

    cv::Size size() const;
    cv::Size thumbnailSize(cv::Size limit) const;
    uint64_t bytes() const
    {
        return width * height * 3;
    }
};

struct ImageRead
{
    std::function<void()> check;
    std::function<void(const char *, uint64_t, uint64_t)> progress;
    // 可选的任务上限。系统余量仍会动态收紧。
    uint64_t cacheLimit = UINT64_MAX;
    int threads = 0;

    void update(const char *phase, uint64_t done, uint64_t total) const;
    uint64_t budget() const;
};

ImageRead imageRead(RuntimeContext *runtime, int threads);
using ImageRect64 = cv::Rect_<int64_t>;
using RowConsumer = std::function<void(const cv::Mat &)>;

// 所有坐标均为应用方向变换后的像素。返回的 BGR8 区域可共享缓存，调用方按只读使用。
class ImageSource
{
public:
    virtual ~ImageSource() = default;
    const ImageMetadata &metadata() const
    {
        return info;
    }
    cv::Mat readRegion(ImageRect64 region, const ImageRead &task = {});
    cv::Mat readScaledRegion(ImageRect64 region, cv::Size output, const ImageRead &task = {});
    cv::Mat readThumbnail(cv::Size limit, const ImageRead &task = {});
    // 仅用于交互时的低清底图。允许稀疏采样，不改变归一化和成品缩放的精度。
    cv::Mat readOverview(cv::Size limit, const ImageRead &task = {});
    void readRows(uint64_t first, uint32_t count, const RowConsumer &consume, const ImageRead &task = {});
    // 以全图为基准计算缩放权重，保证任意相邻工作区的像素连续。
    cv::Mat scaledWindow(cv::Size full, cv::Rect window, const ImageRead &task = {});
    virtual uint64_t decodeCount() const
    {
        return 0;
    }
    virtual uint64_t diskBytes() const
    {
        return 0;
    }
    virtual uint64_t decoderPeakBytes() const
    {
        return 0;
    }
    virtual uint64_t decoderMappedBytes() const
    {
        return 0;
    }

protected:
    ImageMetadata info;
    virtual cv::Mat read(cv::Rect rect, const ImageRead &task) = 0;

private:
    virtual cv::Mat overview(cv::Size limit, const ImageRead &task)
    {
        return readThumbnail(limit, task);
    }
    cv::Mat scale(cv::Rect input, cv::Size full, cv::Rect window, const ImageRead &task);
};

std::shared_ptr<ImageSource> openImageSource(const std::string &path, const ImageRead &task = {});
std::string_view signedImageFormat(std::string_view header);
std::string_view imageFileFormat(const std::string &path);
} // namespace mosaicraft
