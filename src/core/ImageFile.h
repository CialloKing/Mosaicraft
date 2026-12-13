#pragma once
#include "ImageSource.h"
#include "UnicodeIO.h"
#include <mutex>

namespace mosaicraft
{
// 所有解码器持有同一打开句柄，延迟读取不会因路径被替换而串到另一文件。
class ImageFile
{
public:
    explicit ImageFile(const std::string &path) : stream(u8path(path), std::ios::binary | std::ios::ate)
    {
        const auto end = stream.tellg();
        if (end <= 0)
        {
            throw std::runtime_error("cannot read image or file is empty");
        }
        length = uint64_t(end);
    }

    void read(uint64_t offset, void *out, size_t count)
    {
        std::lock_guard lock(mutex);
        if (offset > length || count > length - offset ||
            !stream.seekg(std::streamoff(offset)) || !stream.read(static_cast<char *>(out), std::streamsize(count)))
        {
            throw std::runtime_error("truncated image data");
        }
    }

    std::vector<uint8_t> bytes(uint64_t offset, uint64_t count)
    {
        if (offset > length || count > length - offset || count > SIZE_MAX)
        {
            throw std::runtime_error("invalid image extent");
        }
        std::vector<uint8_t> data(static_cast<size_t>(count));
        read(offset, data.data(), data.size());
        return data;
    }

    uint64_t length;

private:
    std::ifstream stream;
    std::mutex mutex;
};

using ImageInput = std::shared_ptr<ImageFile>;
std::shared_ptr<ImageSource> openJxl(ImageInput file, const ImageRead &task);
std::shared_ptr<ImageSource> openAvif(ImageInput file, const ImageRead &task);
std::shared_ptr<ImageSource> openStandardImage(ImageInput file, std::string_view format);
} // namespace mosaicraft
