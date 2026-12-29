#include "AvifTileEncoder.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace mosaicraft
{
namespace
{
using namespace bmff;

Bytes extent(Bytes input, Bytes iloc, uint64_t primary)
{
    Reader reader{iloc};
    const auto version = reader.number(1);
    require(version <= 2);
    reader.take(3);
    const auto sizes = reader.number(1), extra = reader.number(1);
    const auto count = reader.number(version == 2 ? 4 : 2);
    for (uint64_t index = 0; index < count; ++index)
    {
        const auto id = reader.number(version == 2 ? 4 : 2);
        const auto method = version ? reader.number(2) : 0;
        const auto reference = reader.number(2);
        const auto base = reader.number(unsigned(extra >> 4));
        const auto extents = reader.number(2);
        for (uint64_t e = 0; e < extents; ++e)
        {
            reader.number(version ? unsigned(extra & 15) : 0);
            const auto offset = reader.number(unsigned(sizes >> 4));
            const auto length = reader.number(unsigned(sizes & 15));
            if (id == primary)
            {
                require(method == 0 && reference == 0 && extents == 1 && base <= input.size() &&
                        offset <= input.size() - base && length && length <= input.size() - base - offset);
                return input.subspan(size_t(base + offset), size_t(length));
            }
        }
    }
    throw std::runtime_error("libavif did not return a primary AV1 extent");
}
} // namespace

std::unique_ptr<AvifData> encodeAvif(const cv::Mat &rgb, const AvifGridPlan &plan,
                                     const AvifEncodingOptions &o, int legacyQuality)
{
    const auto format = plan.chroma == 420 ? AVIF_PIXEL_FORMAT_YUV420 :
                        plan.chroma == 422 ? AVIF_PIXEL_FORMAT_YUV422 : AVIF_PIXEL_FORMAT_YUV444;
    std::unique_ptr<avifImage, decltype(&avifImageDestroy)> image(
        avifImageCreate(rgb.cols, rgb.rows, o.depth, format), avifImageDestroy);
    std::unique_ptr<avifEncoder, decltype(&avifEncoderDestroy)> encoder(avifEncoderCreate(), avifEncoderDestroy);
    if (!image || !encoder)
    {
        throw std::bad_alloc();
    }
    image->colorPrimaries = AVIF_COLOR_PRIMARIES_BT709;
    image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_SRGB;
    const bool legacyLossless = o.quality == -1 && legacyQuality == 100 && o.depth == 8 &&
        plan.chroma == 444 && o.range == "auto" && o.matrix == "auto";
    image->matrixCoefficients = o.lossless || legacyLossless || o.matrix == "identity" ? AVIF_MATRIX_COEFFICIENTS_IDENTITY :
        o.matrix == "bt709" ? AVIF_MATRIX_COEFFICIENTS_BT709 : AVIF_MATRIX_COEFFICIENTS_BT601;
    image->yuvRange = o.range == "limited" ? AVIF_RANGE_LIMITED : AVIF_RANGE_FULL;
    avifRGBImage input;
    avifRGBImageSetDefaults(&input, image.get());
    input.depth = 8;
    input.format = AVIF_RGB_FORMAT_RGB;
    input.pixels = rgb.data;
    input.rowBytes = uint32_t(rgb.step);
    input.avoidLibYUV = image->matrixCoefficients == AVIF_MATRIX_COEFFICIENTS_IDENTITY;
    auto result = avifImageRGBToYUV(image.get(), &input);
    if (result != AVIF_RESULT_OK)
    {
        throw std::runtime_error(std::string("AVIF RGB conversion: ") + avifResultToString(result));
    }
    encoder->codecChoice = o.lossless ? AVIF_CODEC_CHOICE_AOM : avifCodecChoiceFromName(o.codec.c_str());
    encoder->quality = o.lossless ? AVIF_QUALITY_LOSSLESS : o.quality < 0 ? legacyQuality : o.quality;
    encoder->speed = o.speed;
    encoder->maxThreads = int(plan.threads);
    encoder->autoTiling = o.tileRowsLog2 < 0 && o.tileColsLog2 < 0;
    encoder->tileRowsLog2 = std::max(0, o.tileRowsLog2);
    encoder->tileColsLog2 = std::max(0, o.tileColsLog2);
    auto output = std::make_unique<AvifData>();
    result = avifEncoderWrite(encoder.get(), image.get(), &output->data);
    if (result != AVIF_RESULT_OK)
    {
        throw std::runtime_error(std::string("AVIF encoding: ") + avifResultToString(result) + " " + encoder->diag.error);
    }
    return output;
}

EncodedAvifTile extractAvifTile(std::unique_ptr<AvifData> image)
{
    const auto input = image->view();
    const auto meta = findBox(input, "meta");
    require(meta.size() >= 4);
    const auto body = meta.subspan(4);
    Reader pitm{findBox(body, "pitm")};
    const auto pitmVersion = pitm.number(1);
    require(pitmVersion <= 1);
    pitm.take(3);
    const auto primary = pitm.number(pitmVersion ? 4 : 2);
    EncodedAvifTile tile;
    tile.source = std::move(image);
    tile.payload = extent(input, findBox(body, "iloc"), primary);
    const auto properties = findBox(body, "iprp");
    Reader propertyBoxes{findBox(properties, "ipco")};
    std::vector<Box> boxes;
    while (!propertyBoxes.bytes.empty())
    {
        boxes.push_back(readBox(propertyBoxes));
    }
    Reader associations{findBox(properties, "ipma")};
    const auto version = associations.number(1);
    const auto wide = associations.number(3) & 1;
    const auto count = associations.number(4);
    for (uint64_t entry = 0; entry < count; ++entry)
    {
        const auto id = associations.number(version ? 4 : 2);
        const auto size = associations.number(1);
        for (uint64_t a = 0; a < size; ++a)
        {
            const auto index = associations.number(wide ? 2 : 1) & (wide ? 32767 : 127);
            if (id == primary && index)
            {
                require(index <= boxes.size());
                const auto &box = boxes[size_t(index - 1)];
                if (box.type == "av1C")
                {
                    if (!tile.config.empty())
                    {
                        throw std::runtime_error("multiple av1C properties on an AVIF image item");
                    }
                    // libavif 从本块的 AV1 序列头提取 av1C；必须保留它与原码流的对应关系。
                    tile.decoderConfig = av1DecoderConfig(box.payload);
                    tile.config.assign(box.full.begin(), box.full.end());
                    continue;
                }
                auto *destination = box.type == "colr" ? &tile.color :
                    box.type == "pixi" ? &tile.pixels : box.type == "ispe" ? &tile.dimensions : nullptr;
                if (destination)
                {
                    destination->assign(box.full.begin(), box.full.end());
                }
            }
        }
    }
    if (tile.config.empty())
    {
        throw std::runtime_error("missing av1C property on an AVIF image item");
    }
    require(!tile.pixels.empty() && !tile.color.empty() && !tile.dimensions.empty());
    return tile;
}

} // namespace mosaicraft
