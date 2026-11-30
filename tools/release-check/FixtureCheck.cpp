#include <png.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace
{
constexpr int cropWidth = 180, cropHeight = 320;

struct Image
{
    int width = 0;
    std::vector<unsigned char> rgb;

    const unsigned char *row(int y) const
    {
        return rgb.data() + static_cast<std::size_t>(y) * width * 3;
    }
};

struct PngReader
{
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png ? png_create_info_struct(png) : nullptr;

    ~PngReader()
    {
        if (png)
        {
            png_destroy_read_struct(&png, &info, nullptr);
        }
    }
};

Image readPng(const fs::path &path)
{
#ifdef _WIN32
    std::unique_ptr<FILE, decltype(&std::fclose)> file(_wfopen(path.c_str(), L"rb"), std::fclose);
#else
    std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(path.c_str(), "rb"), std::fclose);
#endif
    PngReader reader;
    // Libpng uses longjmp on malformed input. Keep mutable buffers on the heap.
    auto image = std::make_unique<Image>();
    auto rows = std::make_unique<std::vector<png_bytep>>();
    if (!file || !reader.info || setjmp(png_jmpbuf(reader.png)))
    {
        throw std::runtime_error("Cannot decode fixture PNG: " + path.u8string());
    }
    png_init_io(reader.png, file.get());
    png_read_info(reader.png, reader.info);
    const auto width = png_get_image_width(reader.png, reader.info);
    const auto height = png_get_image_height(reader.png, reader.info);
    if (width < cropWidth || width > std::numeric_limits<int>::max() / 3 || height != cropHeight)
    {
        throw std::runtime_error("Invalid fixture PNG dimensions: " + path.u8string());
    }
    const auto color = png_get_color_type(reader.png, reader.info);
    const auto depth = png_get_bit_depth(reader.png, reader.info);
    const bool gray16 = color == PNG_COLOR_TYPE_GRAY && depth == 16;
    // Compare samples in RGB without applying profiles or compositing transparency.
    if (color == PNG_COLOR_TYPE_PALETTE)
    {
        png_set_palette_to_rgb(reader.png);
    }
    if (color == PNG_COLOR_TYPE_GRAY || color == PNG_COLOR_TYPE_GRAY_ALPHA)
    {
        png_set_expand_gray_1_2_4_to_8(reader.png);
        png_set_gray_to_rgb(reader.png);
    }
    if (depth == 16 && !gray16)
    {
        png_set_strip_16(reader.png);
    }
    png_set_strip_alpha(reader.png);
    png_set_interlace_handling(reader.png);
    png_read_update_info(reader.png, reader.info);
    const auto stride = png_get_rowbytes(reader.png, reader.info);
    if (stride != static_cast<std::size_t>(width) * (gray16 ? 6 : 3) ||
        stride > std::numeric_limits<std::size_t>::max() / height)
    {
        throw std::runtime_error("Unexpected fixture PNG pixel layout: " + path.u8string());
    }
    image->width = static_cast<int>(width);
    image->rgb.resize(stride * height);
    rows->resize(height);
    for (std::size_t y = 0; y < height; ++y)
    {
        (*rows)[y] = image->rgb.data() + y * stride;
    }
    png_read_image(reader.png, rows->data());
    png_read_end(reader.png, reader.info);
    if (gray16)
    {
        // Match the previous RGB conversion of integer grayscale samples.
        const auto count = image->rgb.size() / 2;
        for (std::size_t i = 0; i < count; ++i)
        {
            image->rgb[i] = image->rgb[2 * i] ? 255 : image->rgb[2 * i + 1];
        }
        image->rgb.resize(count);
    }
    return std::move(*image);
}

bool matches(const Image &source, const Image &candidate, int offset)
{
    for (int y = 0; y < cropHeight; ++y)
    {
        const auto *row = candidate.row(y);
        if (!std::equal(row, row + cropWidth * 3, source.row(y) + offset * 3))
        {
            return false;
        }
    }
    return true;
}

void verify(const Image &source, const Image &center, const Image &smart, const std::array<int, 4> &face)
{
    const auto [left, top, right, bottom] = face;
    if (left < 0 || left >= right || right > source.width || top < 0 || top >= bottom || bottom > cropHeight ||
        right - left > cropWidth || source.width <= cropWidth || center.width != cropWidth || smart.width != cropWidth)
    {
        throw std::runtime_error("Invalid annotated fixture or normalized dimensions");
    }
    const int middle = (source.width - cropWidth) / 2;
    if (!matches(source, center, middle) || (middle <= left && right <= middle + cropWidth))
    {
        throw std::runtime_error("Fixture must reproduce center crop and expose a clipped main face");
    }
    const int row = (top + bottom) / 2;
    const auto *anchor = smart.row(row);
    const int first = std::max(0, right - cropWidth), last = std::min(left, source.width - cropWidth);
    for (int x = first; x <= last; ++x)
    {
        // Filter by one scanline before verifying the entire output pixel by pixel.
        if (std::equal(anchor, anchor + cropWidth * 3, source.row(row) + x * 3) && matches(source, smart, x))
        {
            return;
        }
    }
    throw std::runtime_error("Smart crop did not fully preserve the annotated face");
}
}

#ifdef _WIN32
int wmain(int argc, wchar_t **argv)
#else
int main(int argc, char **argv)
#endif
{
    try
    {
        if (argc != 8)
        {
            throw std::runtime_error("Usage: mosaicraft_fixture_check <source.png> <center.png> <smart.png> <left> <top> <right> <bottom>");
        }
        std::array<int, 4> face{};
        for (std::size_t i = 0; i < face.size(); ++i)
        {
            const auto text = fs::path(argv[i + 4]).u8string();
            const auto *end = text.data() + text.size();
            const auto result = std::from_chars(text.data(), end, face[i]);
            if (result.ec != std::errc{} || result.ptr != end)
            {
                throw std::runtime_error("Invalid annotated face coordinate: " + text);
            }
        }
        verify(readPng(argv[1]), readPng(argv[2]), readPng(argv[3]), face);
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
