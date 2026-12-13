#include "ImageFile.h"
#include "DesktopPreviewMemory.h"
#include "RuntimeContext.h"
#include <opencv2/imgproc.hpp>
#include <cmath>

namespace mosaicraft
{
cv::Size ImageMetadata::size() const
{
    if (!width || !height || width > 1'000'000 || height > 1'000'000)
    {
        throw std::runtime_error("invalid image dimensions or axis exceeds 1 million pixels");
    }
    return {int(width), int(height)};
}

void ImageRead::update(const char *phase, uint64_t done, uint64_t total) const
{
    if (check)
    {
        check();
    }
    if (progress)
    {
        progress(phase, done, total);
    }
}

uint64_t ImageRead::budget() const
{
    // 备用工作集只占可用量的一小部分，避免低于系统保留线时连同一素材也反复解码。
    const auto memory = desktopMemorySample();
    const auto minimum = memory.available > 512 * hostMiB ? (memory.available - 512 * hostMiB) / 64 : 0;
    return std::min(cacheLimit, std::max(minimum, hostMemoryHeadroom(memory.total, memory.available) / 8));
}

ImageRead imageRead(RuntimeContext &runtime)
{
    return {[&runtime] { runtime.checkCanceled(); },
        [&runtime](const char *phase, uint64_t done, uint64_t total)
        {
            const std::string_view id(phase);
            const char *unit = id == "jxl_pixels" ? "pixels" : id == "avif_items" ? "tiles" :
                               id == "image_decode" ? "images" : "rows";
            runtime.advance(phase, done, total ? int64_t(total) : -1, unit, done == total && id != "avif_items");
        }};
}

std::shared_ptr<ImageSource> openImageSource(const std::string &path, const ImageRead &task)
{
    auto file = std::make_shared<ImageFile>(path);
    const auto header = file->bytes(0, std::min<uint64_t>(256, file->length));
    const auto format = signedImageFormat({reinterpret_cast<const char *>(header.data()), header.size()});
    if (format.empty())
    {
        throw std::runtime_error("unrecognized image signature");
    }
    auto source = format == ".jxl" ? openJxl(file, task) : format == ".avif" ? openAvif(file, task)
                                                                       : openStandardImage(file, format);
    source->metadata().size();
    return source;
}

cv::Mat imreadUnicode(const std::string &path, int flags)
{
    try
    {
        bool native = false;
        const auto bytes = readBytesUnicode(path, &native);
        if (!native)
        {
            return decodeImageBytes(bytes, flags);
        }
        auto source = openImageSource(path);
        const auto &meta = source->metadata();
        if (flags != cv::IMREAD_COLOR || meta.width * meta.height > 100'000'000)
        {
            return {};
        }
        return source->readRegion({{}, meta.size()});
    }
    catch (const std::exception &)
    {
        return {};
    }
}

namespace
{
cv::Rect checked(ImageRect64 r, cv::Size size)
{
    if (r.x < 0 || r.y < 0 || r.width <= 0 || r.height <= 0 ||
        r.x > size.width - r.width || r.y > size.height - r.height)
    {
        throw std::out_of_range("image region exceeds bounds");
    }
    return cv::Rect(r);
}

ImageRead stripTask(const ImageRead &parent)
{
    auto task = parent;
    if (parent.progress)
    {
        // 每次读取的 Grid 相交块数不同，分带任务按总行数报告，不反复把局部完成当作全图完成。
        task.progress = [progress = parent.progress](const char *id, uint64_t done, uint64_t total)
        {
            if (std::string_view(id) != "avif_items")
            {
                progress(id, done, total);
            }
        };
    }
    return task;
}

int stripRows(int width, const ImageRead &task)
{
    const auto bytes = std::clamp<uint64_t>(task.budget() / 8, hostMiB, 32 * hostMiB);
    return std::clamp(int(bytes / (3 * width)), 1, 512);
}

// 与 INTER_AREA 的全局像素覆盖区间一致，避免对各格独立取整。
struct Axis
{
    int first, end;
    double start, stop, scale;

    Axis(int index, int source, int dest)
    {
        scale = 1.0 / (double(dest) / source);
        start = index * scale;
        stop = std::min(double(source), start + scale);
        first = std::clamp(int(std::floor(start + 1e-3)), 0, source - 1);
        end = std::clamp(int(std::ceil(stop - 1e-3)), first + 1, source);
    }

    float weight(int pixel) const
    {
        return float((std::min(stop, pixel + 1.0) - std::max(start, double(pixel))) / scale);
    }
};
} // namespace

cv::Mat ImageSource::readRegion(ImageRect64 rect, const ImageRead &task)
{
    if (task.check)
    {
        task.check();
    }
    return read(checked(rect, info.size()), task);
}

void ImageSource::readRows(uint64_t first, uint32_t count, const RowConsumer &consume, const ImageRead &task)
{
    if (first > info.height || count > info.height - first)
    {
        throw std::out_of_range("image rows exceed bounds");
    }
    const int rows = stripRows(int(info.width), task);
    const auto strip = stripTask(task);
    for (int y = int(first), end = int(first + count); y < end; y += rows)
    {
        const int n = std::min(rows, end - y);
        consume(readRegion({0, y, int(info.width), n}, strip));
        task.update("image_rows", y + n - first, count);
    }
}

cv::Mat ImageSource::readScaledRegion(ImageRect64 rect, cv::Size output, const ImageRead &task)
{
    return scale(checked(rect, info.size()), output, {{}, output}, task);
}

cv::Mat ImageSource::scaledWindow(cv::Size full, cv::Rect window, const ImageRead &task)
{
    return scale({{}, info.size()}, full, window, task);
}

cv::Mat ImageSource::readThumbnail(cv::Size limit, const ImageRead &task)
{
    const auto size = info.size();
    const auto factor = std::min({1.0, double(limit.width) / size.width, double(limit.height) / size.height});
    return readScaledRegion({{}, size}, {std::max(1, cvRound(size.width * factor)),
                                         std::max(1, cvRound(size.height * factor))}, task);
}

cv::Mat ImageSource::scale(cv::Rect input, cv::Size full, cv::Rect window, const ImageRead &task)
{
    checked(window, full);
    if (input.size() == full)
    {
        return readRegion(window + input.tl(), task);
    }
    if (window.size() == full && !info.supportsEfficientRegionRead && info.bytes() <= task.budget() &&
        int64_t(input.width / full.width) * (input.height / full.height) < 8'000'000)
    {
        cv::Mat result;
        cv::resize(readRegion(input, task), result, full, 0, 0, cv::INTER_AREA);
        return result;
    }
    cv::Mat output(window.size(), CV_8UC3);
    const bool enlarge = input.width < full.width || input.height < full.height;
    const bool integer = input.width % full.width == 0 && input.height % full.height == 0;
    const auto axis = [enlarge](int index, int source, int dest)
    {
        Axis a(index, source, dest);
        if (enlarge)
        {
            // OpenCV 混合缩放使用面积模式的双线性插值。
            a.first = int(int64_t(index) * source / dest);
            a.end = std::min(source, a.first + 2);
            const double f = (index + 1) - (a.first + 1) * (double(dest) / source);
            a.start = a.first + (a.end == a.first + 1 || f <= 0 ? 0 : f - std::floor(f));
            a.stop = a.start + 1;
            a.scale = 1;
        }
        return a;
    };
    std::vector<Axis> xs;
    for (int x = 0; x < window.width; ++x)
    {
        xs.push_back(axis(x + window.x, input.width, full.width));
    }
    const int left = xs.front().first, width = xs.back().end - left;
    const int rows = stripRows(width, task);
    const auto request = stripTask(task);
    const int bottom = axis(window.y + window.height - 1, input.height, full.height).end;
    cv::Mat strip;
    int start = -1;
    std::vector<cv::Vec3f> sums(window.width);
    std::vector<cv::Vec3d> exact(integer ? window.width : 0);
    const uint64_t area = uint64_t(input.width / full.width) * (input.height / full.height);
    for (int y = 0; y < window.height; ++y)
    {
        const auto vertical = axis(y + window.y, input.height, full.height);
        for (int sy = vertical.first; sy < vertical.end; ++sy)
        {
            if (start < 0 || sy >= start + strip.rows)
            {
                start = sy;
                strip = readRegion({input.x + left, input.y + sy, width, std::min(rows, bottom - sy)}, request);
            }
            const auto *line = strip.ptr<cv::Vec3b>(sy - start);
            for (int x = 0; x < window.width; ++x)
            {
                const auto &h = xs[x];
                if (integer)
                {
                    cv::Vec3i sum{};
                    for (int sx = h.first; sx < h.end; ++sx)
                    {
                        sum += cv::Vec3i(line[sx - left]);
                    }
                    exact[x] += cv::Vec3d(sum);
                }
                else
                {
                    cv::Vec3f sum{};
                    for (int sx = h.first; sx < h.end; ++sx)
                    {
                        sum += cv::Vec3f(line[sx - left]) * h.weight(sx);
                    }
                    sums[x] += sum * vertical.weight(sy);
                }
            }
        }
        auto *dest = output.ptr<cv::Vec3b>(y);
        for (int x = 0; x < window.width; ++x)
        {
            if (integer)
            {
                const bool half = input.width == 2 * full.width && input.height == 2 * full.height;
                for (int c = 0; c < 3; ++c)
                {
                    dest[x][c] = half ? uchar((int(exact[x][c]) + 2) / 4)
                                     : cv::saturate_cast<uchar>(float(exact[x][c]) * (1.f / float(area)));
                }
                exact[x] = {};
            }
            else
            {
                dest[x] = cv::Vec3b(sums[x]);
                sums[x] = {};
            }
        }
        task.update("image_scale", y + 1, window.height);
    }
    return output;
}
} // namespace mosaicraft
