#include "AvifWriter.h"
#include "AvifContainer.h"
#include "AvifGridWriter.h"
#include "core/runtime/RuntimeContext.h"
#include "core/runtime/platform/UnicodeIO.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <stdexcept>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace mosaicraft
{
namespace avifWriter
{
EncodedAvifTile encodeItem(const cv::Mat &rgb, const AvifGridPlan &plan,
                           const AvifEncodingOptions &options, int quality)
{
    // 边缘块也须补齐到相同编码尺寸，否则编码器可能为其选择不同的 AV1 Level。
    if (rgb.size() != plan.tile || rgb.type() != CV_8UC3 || rgb.step > UINT32_MAX)
    {
        throw std::runtime_error("invalid RGB dimensions or format for AVIF encoding");
    }
    auto tile = extractAvifTile(encodeAvif(rgb, plan, options, quality));
    // 即使所有块都相同，实际位深、单色标志和色度采样也必须符合本次彩色导出计划。
    const unsigned depth = options.depth == 12 ? 0x60 : options.depth == 10 ? 0x40 : 0;
    const unsigned chroma = plan.chroma == 420 ? 0x0c : plan.chroma == 422 ? 0x08 : 0;
    if ((tile.decoderConfig & 0x7c) != (depth | chroma))
    {
        throw std::runtime_error("AVIF av1C pixel format differs from the encoding plan");
    }
    return tile;
}
} // namespace avifWriter

namespace
{
using avifContainer::Item;
using bmff::Boxes;
using Bytes = AvifBytes;

class PartialFile
{
public:
    explicit PartialFile(const std::string &path) : destination(u8path(path))
    {
        static std::atomic<uint64_t> sequence{0};
        auto parent = destination.parent_path();
        if (parent.empty())
        {
            parent = ".";
        }
        // create_directory 占用唯一名字，保证多进程同时输出也不会截断彼此的文件。
        for (;;)
        {
            const auto time = std::chrono::steady_clock::now().time_since_epoch().count();
            work = parent / (".mosaicraft-avif-" + std::to_string(time) + "-" + std::to_string(sequence++) + ".part");
            if (std::filesystem::create_directory(work))
            {
                break;
            }
        }
    }

    ~PartialFile()
    {
        std::error_code ignored;
        std::filesystem::remove(file(), ignored);
        std::filesystem::remove(work, ignored);
    }

    std::filesystem::path file() const { return work / "image.avif"; }

    void commit()
    {
#ifdef _WIN32
        if (!MoveFileExW(file().c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            throw std::system_error(int(GetLastError()), std::system_category(), "cannot publish AVIF " + pathToUtf8(destination));
        }
#else
        std::filesystem::rename(file(), destination);
#endif
    }

private:
    std::filesystem::path destination, work;
};

void writeSingle(std::fstream &file, const EncodedAvifTile &image, cv::Size size)
{
    const auto write = [&](Bytes bytes)
    {
        file.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
    };
    const auto input = image.source->view();
    auto header = avifContainer::fileType(image.decoderConfig, size);
    if (input.size() >= header.size() && std::equal(header.begin(), header.end(), input.begin()))
    {
        write(input);
        return;
    }
    // libavif 1.4.2 仅按位深和采样声明 Profile，可能给 Level 6.0 的单图标上 MA1B。
    // 品牌数量变化时只重建单图头和绝对偏移，保留原属性及 AV1 码流，避免复制大块像素数据。
    const auto meta = bmff::findBox(input, "meta");
    bmff::Reader fields{meta};
    bmff::require(fields.number(4) == 0);
    const auto mdat = avifContainer::mediaHeader(image.payload.size());
    const auto offset = header.size() + 8 + meta.size() + mdat.size();
    header.box("meta", [&]
    {
        header.number(0, 4);
        while (!fields.bytes.empty())
        {
            const auto field = bmff::readBox(fields);
            if (field.type == "iloc")
            {
                // 仅接收 avifEncoderWrite 的单项布局，不能遗漏其他项或外部引用。
                bmff::Reader entry{field.payload};
                const auto version = entry.number(1);
                entry.take(5); // flags 和字段宽度由原始 extent 解析器读取，写出时重新选择。
                const unsigned width = version == 2 ? 4 : 2;
                bmff::require(version <= 2 && entry.number(width) == 1 && entry.number(width) == 1);
                avifContainer::writeLocations(header, {{offset, image.payload.size()}}, offset,
                                              offset + image.payload.size());
            }
            else
            {
                header.append(field.full);
            }
        }
    });
    header.append(mdat);
    bmff::require(header.size() == offset);
    write(header);
    write(image.payload);
}
} // namespace

using avifWriter::encodeGrid;
using avifWriter::encodeItem;

AvifOutputStats writeAvif(const std::string &path, const AvifGridPlan &plan, const AvifEncodingOptions &options,
                          int legacyQuality, const AvifRender &render, RuntimeContext *runtime,
                          const AvifMaterialId &materialAt, const AvifReuseFailures &reuseFailures)
{
    AvifOutputStats stats;
    if (runtime)
    {
        runtime->planAvifOutput(plan);
    }
    PartialFile partial(path);
    std::fstream file;
    file.exceptions(std::ios::badbit | std::ios::failbit);
    try
    {
        file.open(partial.file(), std::ios::binary | std::ios::in | std::ios::out | std::ios::trunc);
        if (plan.grid)
        {
            if (runtime)
            {
                runtime->advance("avif_tiles", 0, plan.count(), "tiles", true);
            }
            encodeGrid(file, plan, options, legacyQuality, render, runtime, materialAt, reuseFailures, stats);
        }
        else
        {
            cv::Mat rgb;
            render(plan.region(0), plan.tile, rgb);
            const auto start = std::chrono::steady_clock::now();
            auto output = encodeItem(rgb, plan, options, legacyQuality);
            stats.actualEncodes = stats.uniqueEncodeTasks = 1;
            stats.encodingMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            writeSingle(file, output, plan.tile);
            if (runtime)
            {
                runtime->avifMetrics(stats, uint64_t(file.tellp()));
            }
        }
        file.close();
    }
    catch (const std::ios_base::failure &error)
    {
        throw std::runtime_error("AVIF file write failed for " + path + ": " + error.what());
    }
    if (runtime)
    {
        runtime->checkCanceled();
    }
    partial.commit();
    if (runtime && plan.grid)
    {
        runtime->advance("avif_tiles", plan.count(), plan.count(), "tiles", true);
    }
    return stats;
}
} // namespace mosaicraft
