#include "AvifInput.h"
#include "HostMemory.h"
#include "ProcessResources.h"
#include <array>
#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <atomic>
#include <list>
#include <unordered_map>

namespace mosaicraft
{
void AvifView::aperture(const avifCleanApertureBox &box)
{
    avifCropRect r{};
    avifDiagnostics diag{};
    bmff::require(avifCropRectFromCleanApertureBox(&r, &box, crop.width, crop.height, &diag));
    crop = {int(r.x), int(r.y), int(r.width), int(r.height)};
}

cv::Size AvifView::size() const
{
    return rotation % 2 ? cv::Size(crop.height, crop.width) : crop.size();
}

cv::Rect AvifView::original(cv::Rect area) const
{
    if (mirror == 0)
    {
        area.y = size().height - area.br().y;
    }
    if (mirror == 1)
    {
        area.x = size().width - area.br().x;
    }
    auto dimensions = size();
    for (unsigned i = 0; i < rotation; ++i)
    {
        area = {dimensions.height - area.br().y, area.x, area.height, area.width};
        std::swap(dimensions.width, dimensions.height);
    }
    return area + crop.tl();
}

cv::Mat AvifView::orient(cv::Mat pixels) const
{
    if (rotation)
    {
        cv::Mat rotated;
        cv::rotate(pixels, rotated, rotation == 1 ? cv::ROTATE_90_COUNTERCLOCKWISE :
                                    rotation == 2 ? cv::ROTATE_180 : cv::ROTATE_90_CLOCKWISE);
        pixels = rotated;
    }
    if (mirror >= 0)
    {
        cv::Mat flipped;
        cv::flip(pixels, flipped, mirror);
        pixels = flipped;
    }
    return pixels;
}

namespace
{
void check(avifResult result, avifDecoder *decoder)
{
    if (result != AVIF_RESULT_OK)
    {
        throw std::runtime_error(std::string("AVIF: ") + avifResultToString(result) + " " + decoder->diag.error);
    }
}

struct Decoder
{
    avifIO io{};
    ImageInput file;
    std::vector<uint8_t> buffer;
    std::unique_ptr<avifDecoder, decltype(&avifDecoderDestroy)> decoder{avifDecoderCreate(), avifDecoderDestroy};

    Decoder()
    {
        if (!decoder)
        {
            throw std::bad_alloc();
        }
        decoder->maxThreads = 1;
        decoder->ignoreExif = decoder->ignoreXMP = AVIF_TRUE;
    }

    void parse(ImageInput input)
    {
        file = std::move(input);
        io.data = this;
        io.sizeHint = file->length;
        io.read = [](avifIO *io, uint32_t flags, uint64_t offset, size_t size, avifROData *out)
        {
            if (flags || offset > io->sizeHint)
            {
                return AVIF_RESULT_IO_ERROR;
            }
            auto &self = *static_cast<Decoder *>(io->data);
            try
            {
                const auto n = size_t(std::min<uint64_t>(size, io->sizeHint - offset));
                if (n > std::max<uint64_t>(hostBufferBudget(4), hostMiB))
                {
                    return AVIF_RESULT_OUT_OF_MEMORY;
                }
                self.buffer.resize(n);
                if (n)
                {
                    self.file->read(offset, self.buffer.data(), n);
                }
                *out = {self.buffer.data(), n};
                return AVIF_RESULT_OK;
            }
            catch (...)
            {
                return AVIF_RESULT_IO_ERROR;
            }
        };
        avifDecoderSetIO(decoder.get(), &io);
        check(avifDecoderParse(decoder.get()), decoder.get());
    }

    cv::Mat pixels(cv::Size expected)
    {
        auto *d = decoder.get();
        auto *image = d->image;
        bmff::require(image->width == unsigned(expected.width) && image->height == unsigned(expected.height));
        const uint64_t bytes = uint64_t(expected.width) * expected.height;
        HostAllocation allocation;
        const auto working = bytes * ((image->depth > 8 ? 15 : 10) + (d->alphaPresent ? 6 : 0));
        if (bytes > hostMiB && !allocation.grow(working) && working > ImageRead{}.budget() * 4)
        {
            throw std::runtime_error("insufficient available memory for an individual AVIF item");
        }
        check(avifDecoderNextImage(d), d);
        image = d->image;
        bmff::require(image->width == unsigned(expected.width) && image->height == unsigned(expected.height));
        // 直接请求 BGR 时 libavif 会先乘透明度。先取直通 BGRA 再丢弃透明通道，与 JXL 一致。
        const bool alpha = image->alphaPlane != nullptr;
        cv::Mat bgr(expected, alpha ? CV_8UC4 : CV_8UC3);
        avifRGBImage rgb;
        avifRGBImageSetDefaults(&rgb, image);
        rgb.depth = 8;
        rgb.format = alpha ? AVIF_RGB_FORMAT_BGRA : AVIF_RGB_FORMAT_BGR;
        rgb.rowBytes = uint32_t(bgr.step);
        rgb.pixels = bgr.data;
        rgb.avoidLibYUV = image->matrixCoefficients == AVIF_MATRIX_COEFFICIENTS_IDENTITY;
        check(avifImageYUVToRGB(image, &rgb), d);
        if (alpha)
        {
            cv::Mat color;
            cv::cvtColor(bgr, color, cv::COLOR_BGRA2BGR);
            return color;
        }
        return bgr;
    }
};

class AvifSource final : public ImageSource
{
    AvifGrid grid;
    std::mutex mutex;
    std::array<std::mutex, 8> decoding;
    std::unique_ptr<Decoder> single;
    cv::Mat decoded;
    std::atomic_uint64_t count{0};
    std::list<std::pair<size_t, cv::Mat>> recent;
    std::unordered_map<size_t, decltype(recent)::iterator> cache;
    uint64_t cached = 0;
    bmff::Boxes lastPayload;
    size_t lastKey = 0;

    cv::Mat tile(const AvifCell &item, uint64_t budget)
    {
        // 相同键只允许一个解码者。LRU 锁只保护索引，复制像素期间由 Mat 引用保活。
        const auto bytes = uint64_t(grid.tile.width) * grid.tile.height * 3;
        const auto trim = [&](uint64_t extra)
        {
            while (!recent.empty() && cached + extra > budget)
            {
                cache.erase(recent.back().first);
                recent.pop_back();
                cached -= bytes;
            }
        };
        const auto lookup = [&](size_t key) -> cv::Mat
        {
            const auto found = cache.find(key);
            if (found == cache.end())
            {
                return {};
            }
            recent.splice(recent.begin(), recent, found->second);
            auto pixels = found->second->second;
            trim(0);
            return pixels;
        };
        const CpuActivity activity;
        const std::lock_guard decodingLock(decoding[item.key % decoding.size()]);
        {
            const std::lock_guard lock(mutex);
            if (auto pixels = lookup(item.key); !pixels.empty())
            {
                return pixels;
            }
        }
        const auto payload = grid.single(item);
        // 旧版 Grid 会把重复素材写在不同偏移。只比较一份小容器，包含颜色、透明度和解码属性；
        // 逐字节相同且原像素仍在 LRU 中才复用，不额外持有已淘汰的解码结果。
        const bool comparable = payload.size() <= std::min<uint64_t>(64 * 1024, budget / 64);
        {
            const std::lock_guard lock(mutex);
            if (comparable && payload == lastPayload)
            {
                if (auto pixels = lookup(lastKey); !pixels.empty())
                {
                    return pixels;
                }
            }
            trim(bytes);
        }
        Decoder input;
        auto *d = input.decoder.get();
        check(avifDecoderSetIOMemory(d, payload.data(), payload.size()), d);
        check(avifDecoderParse(d), d);
        auto pixels = input.pixels(grid.tile);
        ++count;
        if (bytes <= budget)
        {
            const std::lock_guard lock(mutex);
            trim(bytes);
            recent.emplace_front(item.key, pixels);
            cache.emplace(item.key, recent.begin());
            cached += bytes;
            if (comparable)
            {
                lastPayload = payload;
                lastKey = item.key;
            }
        }
        return pixels;
    }

    cv::Mat readOverview(cv::Size limit, const ImageRead &task) override
    {
        if (!info.supportsEfficientRegionRead)
        {
            return readThumbnail(limit, task);
        }
        auto size = info.thumbnailSize(limit);
        if (grid.view.rotation % 2)
        {
            std::swap(size.width, size.height);
        }
        const auto crop = grid.view.crop;
        const auto project = [&](cv::Point p)
        {
            return cv::Point(cvRound(double(p.x - crop.x) * size.width / crop.width),
                             cvRound(double(p.y - crop.y) * size.height / crop.height));
        };
        // 每格只访问一次，边界共用同一套舍入。避免分带缩放时反复解码整行 Grid。
        cv::Mat result(size, CV_8UC3);
        const auto w = grid.tile.width, h = grid.tile.height;
        for (int y = crop.y / h; y <= (crop.br().y - 1) / h; ++y)
        {
            for (int x = crop.x / w; x <= (crop.br().x - 1) / w; ++x)
            {
                const cv::Rect cell(x * w, y * h, w, h);
                const auto clip = cell & crop;
                const cv::Rect dest(project(clip.tl()), project(clip.br()));
                if (!dest.empty())
                {
                    if (task.check)
                    {
                        task.check();
                    }
                    const auto pixels = tile(grid.cells.at(y * grid.columns + x), task.budget());
                    cv::resize(pixels(clip - cell.tl()), result(dest), dest.size(), 0, 0, cv::INTER_LINEAR);
                }
            }
        }
        return grid.view.orient(result);
    }

    cv::Mat read(cv::Rect area, const ImageRead &task) override
    {
        if (!info.supportsEfficientRegionRead)
        {
            const CpuActivity activity;
            const std::lock_guard lock(mutex);
            if (decoded.empty())
            {
                task.update("image_decode", 0, 1);
                auto *image = single->decoder->image;
                const auto pixels = single->pixels({int(image->width), int(image->height)});
                decoded = grid.view.orient(pixels(grid.view.crop));
                single.reset();
                ++count;
                task.update("image_decode", 1, 1);
            }
            return decoded(area);
        }
        const auto region = grid.view.original(area);
        const int w = grid.tile.width, h = grid.tile.height;
        const int x0 = region.x / w, y0 = region.y / h;
        const int x1 = (region.br().x - 1) / w, y1 = (region.br().y - 1) / h;
        cv::Mat output(region.size(), CV_8UC3);
        const auto budget = task.budget();
        std::mutex progress;
        int done = 0;
        const int columns = x1 - x0 + 1, total = (y1 - y0 + 1) * columns;
        const auto paint = [&](const cv::Range &range)
        {
            for (int i = range.start; i < range.end; ++i)
            {
                const int x = x0 + i % columns, y = y0 + i / columns;
                const auto &item = grid.cells.at(y * grid.columns + x);
                const cv::Rect cell(x * w, y * h, w, h);
                const auto clip = region & cell;
                tile(item, budget)(clip - cell.tl()).copyTo(output(clip - region.tl()));
                if (task.check || task.progress)
                {
                    const std::lock_guard lock(progress);
                    task.update("avif_items", ++done, total);
                }
            }
        };
        // Qt 和特征线程已有 CPU 配额，避免嵌套并行。独立任务走项目的 OpenCV 工作池。
        const auto workers = std::min<uint64_t>({decoding.size(), cpuLimit(task.threads), budget / (uint64_t(w) * h * 24)});
        if (total > 1 && workers > 1 && !CpuActivity::onWorker())
        {
            cv::parallel_for_({0, total}, paint, double(workers));
        }
        else
        {
            paint({0, total});
        }
        return grid.view.orient(output);
    }

public:
    AvifSource(ImageInput file, const ImageRead &task)
    {
        grid.file = file;
        if (grid.parse(info, task))
        {
            return;
        }
        single = std::make_unique<Decoder>();
        single->parse(file);
        const auto &d = *single->decoder;
        const auto &image = *d.image;
        auto &view = grid.view;
        view.crop = {0, 0, int(image.width), int(image.height)};
        if (image.transformFlags & AVIF_TRANSFORM_CLAP)
        {
            view.aperture(image.clap);
        }
        if (image.transformFlags & AVIF_TRANSFORM_IROT)
        {
            view.rotation = image.irot.angle;
        }
        if (image.transformFlags & AVIF_TRANSFORM_IMIR)
        {
            view.mirror = image.imir.axis;
        }
        info.format = "avif";
        info.width = view.size().width;
        info.height = view.size().height;
        info.bitDepth = image.depth;
        info.hasAlpha = d.alphaPresent;
        info.channels = (image.yuvFormat == AVIF_PIXEL_FORMAT_YUV400 ? 1 : 3) + info.hasAlpha;
        info.isAnimated = d.imageCount > 1;
        info.colorSpace = "nclx " + std::to_string(image.colorPrimaries) + "/" +
                          std::to_string(image.transferCharacteristics) + "/" + std::to_string(image.matrixCoefficients);
        if (image.icc.size)
        {
            info.icc.assign(image.icc.data, image.icc.data + image.icc.size);
        }
    }

    uint64_t decodeCount() const override
    {
        return count.load();
    }
};
} // namespace

std::shared_ptr<ImageSource> openAvif(ImageInput file, const ImageRead &task)
{
    return std::make_shared<AvifSource>(std::move(file), task);
}
} // namespace mosaicraft
