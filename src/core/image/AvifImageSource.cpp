#include "AvifInput.h"
#include "core/runtime/HostMemory.h"
#include "core/runtime/ProcessResources.h"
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

    cv::Mat pixels(cv::Size expected, CpuActivity &cpu, int requested)
    {
        auto *d = decoder.get();
        auto *image = d->image;
        bmff::require(image->width == unsigned(expected.width) && image->height == unsigned(expected.height));
        const uint64_t pixels = uint64_t(expected.width) * expected.height;
        HostAllocation allocation;
        const auto working = pixels * ((image->depth > 8 ? 15 : 10) + (d->alphaPresent ? 6 : 0));
        if (pixels > hostMiB && !allocation.grow(working) && working > ImageRead{}.budget() * 4)
        {
            throw std::runtime_error("insufficient available memory for an individual AVIF item");
        }
        // AOM 开启行并行时会额外保留整帧中间数据，并非每线程只多一条带。
        // 预留不足时沿用解码器的串行路径，不能为了并行把原本能读的图变成内存错误。
        const auto desired = cpuWorkers(1 + (pixels - 1) / (128 * 1024), requested);
        const auto scratch = pixels * 64 * (d->alphaPresent ? 2 : 1);
        HostAllocation parallel;
        if (desired > 1 && scratch <= hostBufferBudget(2) && parallel.grow(scratch))
        {
            d->maxThreads = int(cpu.expand(desired));
            if (d->maxThreads == 1)
            {
                parallel.release();
            }
        }
        check(avifDecoderNextImage(d), d);
        image = d->image;
        bmff::require(image->width == unsigned(expected.width) && image->height == unsigned(expected.height));
        // 直接请求 BGR 时 libavif 会先乘透明度。先取直通 BGRA 再丢弃透明通道，与 JXL 一致。
        const bool alpha = image->alphaPlane != nullptr;
        cv::Mat bgr(expected, alpha ? CV_8UC4 : CV_8UC3);
        avifRGBImage rgb;
        avifRGBImageSetDefaults(&rgb, image);
        rgb.maxThreads = d->maxThreads;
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
    struct DecodeSlot
    {
        std::mutex mutex;
        bmff::Boxes lastPayload;
        size_t lastKey = 0;
    };

    AvifGrid grid;
    std::mutex mutex;
    std::vector<DecodeSlot> decoding;
    std::unique_ptr<Decoder> single;
    cv::Mat decoded;
    std::atomic_uint64_t count{0};
    std::list<std::pair<size_t, cv::Mat>> recent;
    std::unordered_map<size_t, decltype(recent)::iterator> cache;
    uint64_t cached = 0;

    cv::Mat tile(const AvifCell &item, uint64_t budget, int threads)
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
        CpuActivity activity;
        {
            const std::lock_guard lock(mutex);
            if (auto pixels = lookup(item.key); !pixels.empty())
            {
                return pixels;
            }
        }
        const auto payload = grid.single(item);
        // 旧版 Grid 会把重复素材写在不同偏移。小容器按内容选择同一个解码槽，
        // 哈希只用于分流，复用仍要求完整容器逐字节相同且原像素仍在 LRU 中。
        const bool smallPayload = payload.size() <= 64 * 1024;
        const auto hash = smallPayload ? std::hash<std::string_view>()(
            std::string_view(reinterpret_cast<const char *>(payload.data()), payload.size())) : item.key;
        auto &slot = decoding[hash % decoding.size()];
        const std::lock_guard decodingLock(slot.mutex);
        const bool comparable = smallPayload && payload.size() <= budget / 64 / decoding.size();
        {
            const std::lock_guard lock(mutex);
            if (auto pixels = lookup(item.key); !pixels.empty())
            {
                return pixels;
            }
            if (comparable && payload == slot.lastPayload)
            {
                if (auto pixels = lookup(slot.lastKey); !pixels.empty())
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
        auto pixels = input.pixels(grid.tile, activity, threads);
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
                slot.lastPayload = payload;
                slot.lastKey = item.key;
            }
        }
        return pixels;
    }

    template<class Paint>
    void paintCells(cv::Rect region, const ImageRead &task, Paint paint)
    {
        const int w = grid.tile.width, h = grid.tile.height;
        const int x0 = region.x / w, y0 = region.y / h;
        const int columns = (region.br().x - 1) / w - x0 + 1;
        const int total = ((region.br().y - 1) / h - y0 + 1) * columns;
        const auto budget = task.budget();
        const auto capacity = budget / (uint64_t(w) * h * 24);
        const auto workers = cpuWorkers(std::min<uint64_t>(total, capacity), task.threads);
        const auto perItem = int(cpuLimit(task.threads) / workers);
        std::mutex progress;
        int done = 0;
        const auto batch = [&](const cv::Range &range)
        {
            for (int i = range.start; i < range.end; ++i)
            {
                const int x = x0 + i % columns, y = y0 + i / columns;
                const cv::Rect cell(x * w, y * h, w, h);
                const auto clip = region & cell;
                // 总览中投影为空的格子无需读取压缩数据。
                paint(clip, [&]
                {
                    return tile(grid.cells.at(y * grid.columns + x), budget, perItem)(clip - cell.tl());
                });
                if (task.check || task.progress)
                {
                    const std::lock_guard lock(progress);
                    task.update("avif_items", ++done, total);
                }
            }
        };
        // 视口已按图块并行时不再嵌套派发；总览与独立读取则复用 OpenCV 工作池。
        if (workers > 1 && !CpuActivity::onWorker())
        {
            cv::parallel_for_({0, total}, batch, double(workers));
        }
        else
        {
            batch({0, total});
        }
    }

    cv::Mat overview(cv::Size limit, const ImageRead &task) override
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
        paintCells(crop, task, [&](cv::Rect clip, auto pixels)
        {
            const cv::Rect dest(project(clip.tl()), project(clip.br()));
            if (!dest.empty())
            {
                cv::resize(pixels(), result(dest), dest.size(), 0, 0, cv::INTER_LINEAR);
            }
        });
        return grid.view.orient(result);
    }

    cv::Mat read(cv::Rect area, const ImageRead &task) override
    {
        if (!info.supportsEfficientRegionRead)
        {
            CpuActivity activity;
            const std::lock_guard lock(mutex);
            if (decoded.empty())
            {
                task.update("image_decode", 0, 1);
                auto *image = single->decoder->image;
                const auto pixels = single->pixels({int(image->width), int(image->height)}, activity, task.threads);
                decoded = grid.view.orient(pixels(grid.view.crop));
                single.reset();
                ++count;
                task.update("image_decode", 1, 1);
            }
            return decoded(area);
        }
        const auto region = grid.view.original(area);
        cv::Mat output(region.size(), CV_8UC3);
        paintCells(region, task, [&](cv::Rect clip, auto pixels)
        {
            pixels().copyTo(output(clip - region.tl()));
        });
        return grid.view.orient(output);
    }

public:
    AvifSource(ImageInput file, const ImageRead &task)
    {
        grid.file = file;
        if (grid.parse(info, task))
        {
            decoding = std::vector<DecodeSlot>(cpuWorkers(grid.cells.size()));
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
