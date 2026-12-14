#include "ImageFile.h"
#include <algorithm>
#include <cstring>
#ifdef _WIN32
#include <io.h>
#elif defined(__APPLE__)
#include <fcntl.h>
#endif

namespace mosaicraft
{
#ifdef _WIN32
// OpenCV 的文件入口使用窄字符 fopen。只接受能无损往返的路径，避免读到同名替代字符文件。
static std::string narrowPath(const std::filesystem::path &path)
{
    try
    {
        const auto name = path.string();
        if (std::filesystem::path(name) == path)
        {
            return name;
        }
    }
    catch (const std::system_error &)
    {
    }
    return {};
}

static cv::Mat decodeLargeFile(std::FILE *file, int flags)
{
    namespace fs = std::filesystem;
    const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file)));
    std::wstring path(GetFinalPathNameByHandleW(handle, nullptr, 0, 0), L'\0');
    const auto length = GetFinalPathNameByHandleW(handle, path.data(), DWORD(path.size()), 0);
    if (!length || length >= path.size())
    {
        throw std::runtime_error("cannot resolve open image path");
    }
    path.resize(length);
    if (auto name = narrowPath(path); !name.empty())
    {
        return cv::imread(name, flags);
    }
    std::wstring shortPath(GetShortPathNameW(path.c_str(), nullptr, 0), L'\0');
    const auto count = GetShortPathNameW(path.c_str(), shortPath.data(), DWORD(shortPath.size()));
    if (count && count < shortPath.size())
    {
        shortPath.resize(count);
        if (auto name = narrowPath(shortPath); !name.empty())
        {
            return cv::imread(name, flags);
        }
    }
    // 禁用短文件名时借用临时硬链接；跨卷时才需要文件副本，不在内存中拼接整个文件。
    const auto alias = u8path(cv::tempfile());
    const auto name = narrowPath(alias);
    if (name.empty())
    {
        throw std::runtime_error("OpenCV cannot access the temporary directory");
    }
    std::error_code error;
    fs::create_hard_link(path, alias, error);
    if (error)
    {
        fs::copy_file(path, alias);
    }
    struct Cleanup
    {
        const fs::path &file;
        ~Cleanup()
        {
            std::error_code ignored;
            fs::remove(file, ignored);
        }
    } cleanup{alias};
    return cv::imread(name, flags);
}
#endif

cv::Mat ImageFile::decode(int flags)
{
    if (!needsFileDecoder(length))
    {
        return decodeImageBytes(bytes(0, length), flags);
    }
    // 从已打开的句柄定位原图，延迟预览不能因为工作目录变化或原路径被替换而串图。
#ifdef _WIN32
    return decodeLargeFile(stream.get(), flags);
#elif defined(__APPLE__)
    char path[PATH_MAX];
    if (fcntl(fileno(stream.get()), F_GETPATH, path) < 0)
    {
        throw std::runtime_error("cannot resolve open image path");
    }
    return cv::imread(path, flags);
#else
    return cv::imread("/proc/self/fd/" + std::to_string(fileno(stream.get())), flags);
#endif
}

std::string_view signedImageFormat(std::string_view header)
{
    const auto starts = [&](std::string_view signature)
    {
        return header.substr(0, signature.size()) == signature;
    };
    if (starts("\xff\x0a") || starts({"\0\0\0\x0cJXL \r\n\x87\n", 12}))
    {
        return ".jxl";
    }
    if (header.size() >= 12 && header.substr(4, 4) == "ftyp")
    {
        for (size_t i = 8; i + 4 <= header.size(); i += 4)
        {
            const auto brand = header.substr(i, 4);
            if (brand == "avif" || brand == "avis")
            {
                return ".avif";
            }
        }
    }
    if (starts("\xff\xd8\xff"))
    {
        return ".jpg";
    }
    if (starts("\x89PNG\r\n\x1a\n"))
    {
        return ".png";
    }
    if (header.size() >= 12 && starts("RIFF") && header.substr(8, 4) == "WEBP")
    {
        return ".webp";
    }
    if (starts("BM"))
    {
        return ".bmp";
    }
    if (starts({"II\x2a\0", 4}) || starts({"MM\0\x2a", 4}) ||
        starts({"II\x2b\0", 4}) || starts({"MM\0\x2b", 4}))
    {
        return ".tiff";
    }
    return {};
}

std::string_view imageFileFormat(const std::string &path)
{
    std::ifstream stream(u8path(path), std::ios::binary);
    char header[256];
    stream.read(header, sizeof(header));
    return signedImageFormat({header, size_t(stream.gcount())});
}

namespace
{
uint64_t number(const uint8_t *data, int n, bool little = true)
{
    uint64_t value = 0;
    for (int i = 0; i < n; ++i)
    {
        value = (value << 8) | data[little ? n - i - 1 : i];
    }
    return value;
}

// JPEG 的 EXIF 和 TIFF 共用首个 IFD。只读取内联标量，不跟随任意的子目录链。
int directory(ImageFile &file, uint64_t base, uint64_t length, ImageMetadata *info)
{
    if (length < 8)
    {
        return 1;
    }
    const auto header = file.bytes(base, std::min<uint64_t>(16, length));
    const bool le = header[0] == 'I';
    const bool big = number(header.data() + 2, 2, le) == 43;
    if (big && length < 16)
    {
        return 1;
    }
    const auto offset = number(header.data() + (big ? 8 : 4), big ? 8 : 4, le);
    const unsigned countBytes = big ? 8 : 2, entry = big ? 20 : 12;
    if (offset > length - countBytes)
    {
        return 1;
    }
    const auto count = number(file.bytes(base + offset, countBytes).data(), countBytes, le);
    if (count > 65535 || count > (length - offset - countBytes) / entry)
    {
        return 1;
    }
    const auto data = file.bytes(base + offset + countBytes, count * entry);
    int orientation = 1;
    for (size_t i = 0; i < count; ++i)
    {
        const auto *p = data.data() + i * entry;
        const auto type = number(p + 2, 2, le);
        if (number(p + 4, big ? 8 : 4, le) != 1 || (type != 3 && type != 4 && !(big && type == 16)))
        {
            continue;
        }
        const auto tag = number(p, 2, le);
        const auto value = number(p + (big ? 12 : 8), type == 3 ? 2 : type == 4 ? 4 : 8, le);
        if (tag == 274 && value <= 8)
        {
            orientation = int(value);
        }
        if (info)
        {
            switch (tag)
            {
            case 256: info->width = value; break;
            case 257: info->height = value; break;
            case 258: info->bitDepth = uint32_t(value); break;
            case 277: info->channels = uint32_t(value); break;
            }
        }
    }
    return orientation;
}

int jpeg(ImageFile &file, ImageMetadata &info)
{
    int orientation = 1;
    uint64_t pos = 2;
    for (unsigned i = 0; i < 65536 && pos < file.length; ++i)
    {
        uint8_t m[4];
        file.read(pos, m, 4);
        const auto length = number(m + 2, 2, false);
        if (m[1] == 255)
        {
            ++pos;
            continue;
        }
        if (m[0] != 255 || m[1] == 0xda || length < 2 || length > file.length - pos - 2)
        {
            break;
        }
        if (m[1] == 0xe1 && length >= 16 && !std::memcmp(file.bytes(pos + 4, 6).data(), "Exif\0", 6))
        {
            orientation = directory(file, pos + 10, length - 8, nullptr);
        }
        if (m[1] >= 0xc0 && m[1] <= 0xcf && m[1] != 0xc4 && m[1] != 0xc8 && m[1] != 0xcc && length >= 8)
        {
            uint8_t frame[6];
            file.read(pos + 4, frame, 6);
            info.bitDepth = frame[0];
            info.height = number(frame + 1, 2, false);
            info.width = number(frame + 3, 2, false);
            info.channels = frame[5];
        }
        pos += length + 2;
    }
    return orientation;
}

class StandardImage final : public ImageSource
{
public:
    StandardImage(ImageInput input, std::string_view format) : file(std::move(input))
    {
        info.format = format.substr(1);
        int orientation = 1;
        if (format == ".jpg")
        {
            orientation = jpeg(*file, info);
        }
        else if (format == ".tiff")
        {
            orientation = directory(*file, 0, file->length, &info);
        }
        else if (format == ".png")
        {
            const auto h = file->bytes(0, 29);
            info.width = number(&h[16], 4, false);
            info.height = number(&h[20], 4, false);
            info.bitDepth = h[24];
            info.channels = h[25] == 6 ? 4 : h[25] == 4 ? 2 : h[25] == 0 ? 1 : 3;
        }
        else if (format == ".bmp")
        {
            const auto h = file->bytes(0, 26);
            const bool core = number(&h[14], 4) == 12;
            info.width = number(&h[18], core ? 2 : 4);
            info.height = core ? number(&h[20], 2) : std::abs(int64_t(int32_t(number(&h[22], 4))));
        }
        else if (format == ".webp")
        {
            const auto h = file->bytes(0, std::min<uint64_t>(file->length, 30));
            if (h.size() >= 25 && h[15] == 'L')
            {
                const auto bits = number(&h[21], 4);
                info.width = 1 + (bits & 16383);
                info.height = 1 + ((bits >> 14) & 16383);
                info.channels = (bits & (1 << 28)) ? 4 : 3;
            }
            else if (h.size() == 30 && h[15] == 'X')
            {
                info.width = 1 + number(&h[24], 3);
                info.height = 1 + number(&h[27], 3);
                info.channels = (h[20] & 16) ? 4 : 3;
                info.isAnimated = (h[20] & 2) != 0;
            }
            else if (h.size() == 30 && h[15] == ' ')
            {
                info.width = number(&h[26], 2) & 16383;
                info.height = number(&h[28], 2) & 16383;
            }
        }
        if (orientation >= 5)
        {
            std::swap(info.width, info.height);
        }
        info.hasAlpha = info.channels == 2 || (info.channels == 4 && format != ".jpg");
    }

private:
    cv::Mat read(cv::Rect rect, const ImageRead &task) override
    {
        std::lock_guard lock(mutex);
        if (decoded.empty())
        {
            task.update("image_decode", 0, 1);
            auto pixels = file->decode();
            if (pixels.empty() || pixels.size() != info.size())
            {
                throw std::runtime_error("cannot decode image or inconsistent image dimensions");
            }
            decoded = std::move(pixels);
            task.update("image_decode", 1, 1);
        }
        return decoded(rect);
    }

    ImageInput file;
    std::mutex mutex;
    cv::Mat decoded;
};
} // namespace

std::shared_ptr<ImageSource> openStandardImage(ImageInput file, std::string_view format)
{
    return std::make_shared<StandardImage>(std::move(file), format);
}
} // namespace mosaicraft
