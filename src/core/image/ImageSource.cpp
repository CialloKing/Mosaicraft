#include "ImageFile.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/runtime/RuntimeContext.h"
#include <opencv2/imgproc.hpp>
#include <cmath>

namespace mosaicraft
{
ImageFile::ImageFile(const std::string &path)
{
#ifdef _WIN32
    stream.reset(_wfopen(u8path(path).c_str(), L"rb"));
    const auto end = stream && !_fseeki64(stream.get(), 0, SEEK_END) ? _ftelli64(stream.get()) : -1;
#else
    stream.reset(std::fopen(path.c_str(), "rb"));
    const auto end = stream && !fseeko(stream.get(), 0, SEEK_END) ? ftello(stream.get()) : -1;
#endif
    if (end <= 0)
    {
        throw std::runtime_error("cannot read image or file is empty");
    }
    length = uint64_t(end);
}

void ImageFile::read(uint64_t offset, void *out, size_t count)
{
    std::lock_guard lock(mutex);
    if (offset > length || count > length - offset)
    {
        throw std::runtime_error("invalid image extent");
    }
#ifdef _WIN32
    const auto error = _fseeki64(stream.get(), offset, SEEK_SET);
#else
    const auto error = fseeko(stream.get(), off_t(offset), SEEK_SET);
#endif
    if (error || (count && std::fread(out, 1, count, stream.get()) != count))
    {
        throw std::runtime_error("truncated image data");
    }
}

std::string_view ImageFile::format()
{
    char header[256];
    const auto count = size_t(std::min<uint64_t>(sizeof(header), length));
    read(0, header, count);
    return signedImageFormat({header, count});
}

cv::Size ImageMetadata::size() const
{
    // 匹配块补边后的内部画布可能略宽于文件上限。这里只检查坐标能否安全转为 int。
    if (!width || !height || width > INT_MAX || height > INT_MAX)
    {
        throw std::runtime_error("invalid image dimensions");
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

ImageRead imageRead(RuntimeContext *runtime, int threads)
{
    ImageRead task;
    task.threads = threads;
    if (runtime)
    {
        task.check = [runtime]
        {
            runtime->checkCanceled();
        };
        task.progress = [runtime](const char *phase, uint64_t done, uint64_t total)
        {
            const std::string_view id(phase);
            const char *unit = id == "jxl_pixels" ? "pixels" : id == "avif_items" ? "tiles" :
                               id == "image_version" ? "bytes" : id == "image_decode" ? "images" : "rows";
            // 分带操作已在 stripTask 屏蔽局部图块计数。独立区域的最后一次通知不能被限频丢弃。
            runtime->advance(phase, done, total ? int64_t(total) : -1, unit, done == total);
        };
    }
    return task;
}

static std::shared_ptr<ImageSource> openSource(ImageInput file, std::string_view format, const ImageRead &task)
{
    if (format.empty())
    {
        throw std::runtime_error("unrecognized image signature");
    }
    auto source = format == ".jxl" ? openJxl(file, task) : format == ".avif" ? openAvif(file, task)
                                                                       : openStandardImage(file, format);
    const auto size = source->metadata().size();
    if (std::max(size.width, size.height) > 1'000'000)
    {
        throw std::runtime_error("image axis exceeds 1 million pixels");
    }
    return source;
}

std::shared_ptr<ImageSource> openImageSource(const std::string &path, const ImageRead &task)
{
    auto file = std::make_shared<ImageFile>(path);
    return openSource(file, file->format(), task);
}

cv::Mat imreadUnicode(const std::string &path, int flags)
{
    try
    {
        auto file = std::make_shared<ImageFile>(path);
        const auto format = file->format();
        if (format != ".jxl" && format != ".avif")
        {
            return file->decode(flags);
        }
        if (flags != cv::IMREAD_COLOR)
        {
            return {};
        }
        auto source = openSource(file, format, {});
        return source->readRegion({{}, source->metadata().size()});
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

// INTER_AREA 任一轴放大时采用 11 位定点双线性插值。沿用全局相位和分步取整，
// 否则同一张图在整图与窗口两条路径上可能相差一个灰阶，影响匹配顺序。
struct LinearAxis
{
    int first, second, w0, w1;

    LinearAxis(int index, int source, int dest)
    {
        const double ratio = double(dest) / source;
        first = cvFloor(index * (1.0 / ratio));
        second = std::min(first + 1, source - 1);
        const float f = float(index + 1 - (first + 1) * ratio);
        const float weight = f <= 0 || first == second ? 0.f : f - cvFloor(f);
        w0 = cvRound((1.f - weight) * 2048);
        w1 = cvRound(weight * 2048);
    }
};

cv::Mat enlargeWindow(ImageSource &source, cv::Rect input, cv::Size full, cv::Rect window, const ImageRead &task)
{
    std::vector<LinearAxis> xs;
    xs.reserve(window.width);
    for (int x = window.x; x < window.br().x; ++x)
    {
        xs.emplace_back(x, input.width, full.width);
    }
    const int left = xs.front().first, width = xs.back().second - left + 1;
    const int rows = std::max(2, stripRows(width, task));
    const int bottom = LinearAxis(window.br().y - 1, input.height, full.height).second + 1;
    const auto request = stripTask(task);
    cv::Mat strip, output(window.size(), CV_8UC3);
    int start = -1;
    for (int y = 0; y < window.height; ++y)
    {
        const LinearAxis v(y + window.y, input.height, full.height);
        if (start < 0 || v.second >= start + strip.rows)
        {
            start = v.first;
            strip = source.readRegion({input.x + left, input.y + start, width, std::min(rows, bottom - start)}, request);
        }
        const auto *top = strip.ptr<cv::Vec3b>(v.first - start);
        const auto *next = strip.ptr<cv::Vec3b>(v.second - start);
        auto *dest = output.ptr<cv::Vec3b>(y);
        for (int x = 0; x < window.width; ++x)
        {
            const auto &h = xs[x];
            const int a = h.first - left, b = h.second - left;
            for (int c = 0; c < 3; ++c)
            {
                const int u = (top[a][c] * h.w0 + top[b][c] * h.w1) >> 4;
                const int l = (next[a][c] * h.w0 + next[b][c] * h.w1) >> 4;
                dest[x][c] = uchar((((u * v.w0) >> 16) + ((l * v.w1) >> 16) + 2) >> 2);
            }
        }
        task.update("image_scale", y + 1, window.height);
    }
    return output;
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

cv::Size ImageMetadata::thumbnailSize(cv::Size limit) const
{
    const auto full = size();
    const auto factor = std::min({1.0, double(limit.width) / full.width, double(limit.height) / full.height});
    return {std::max(1, cvRound(full.width * factor)), std::max(1, cvRound(full.height * factor))};
}

cv::Mat ImageSource::readThumbnail(cv::Size limit, const ImageRead &task)
{
    return readScaledRegion({{}, info.size()}, info.thumbnailSize(limit), task);
}

cv::Mat ImageSource::readOverview(cv::Size limit, const ImageRead &task)
{
    // 快速总览可能直接命中缓存，既不经过 readRegion，也不产生解码进度。
    if (task.check)
    {
        task.check();
    }
    auto pixels = overview(limit, task);
    if (task.check)
    {
        task.check();
    }
    return pixels;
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
    if (input.width < full.width || input.height < full.height)
    {
        return enlargeWindow(*this, input, full, window, task);
    }
    cv::Mat output(window.size(), CV_8UC3);
    const bool integer = input.width % full.width == 0 && input.height % full.height == 0;
    std::vector<Axis> xs;
    xs.reserve(window.width);
    for (int x = 0; x < window.width; ++x)
    {
        xs.emplace_back(x + window.x, input.width, full.width);
    }
    const int left = xs.front().first, width = xs.back().end - left;
    const int rows = stripRows(width, task);
    const auto request = stripTask(task);
    const int bottom = Axis(window.y + window.height - 1, input.height, full.height).end;
    cv::Mat strip;
    int start = -1;
    std::vector<cv::Vec3f> sums(window.width);
    std::vector<cv::Vec3d> exact(integer ? window.width : 0);
    const uint64_t area = uint64_t(input.width / full.width) * (input.height / full.height);
    for (int y = 0; y < window.height; ++y)
    {
        const auto vertical = Axis(y + window.y, input.height, full.height);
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
                        // 与 OpenCV 的 INTER_AREA 横向累加保持同一表达式。
                        // 先构造加权向量会提前舍入，ARM64 上可能与融合乘加相差一个灰阶。
                        const auto &pixel = line[sx - left];
                        const float weight = h.weight(sx);
                        for (int c = 0; c < 3; ++c)
                        {
                            sum[c] += pixel[c] * weight;
                        }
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
