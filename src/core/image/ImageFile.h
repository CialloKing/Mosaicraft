#pragma once
#include "ImageSource.h"
#include "core/runtime/platform/UnicodeIO.h"
#include <algorithm>
#include <climits>
#include <cstdio>
#include <mutex>

namespace mosaicraft
{
// imdecode 需要把压缩字节表示为单行 Mat，超过列数范围时改用文件接口。
inline bool needsFileDecoder(uint64_t bytes)
{
    return bytes > INT_MAX;
}

// 所有解码器持有同一打开句柄，延迟读取不会因路径被替换而串到另一文件。
class ImageFile
{
public:
    explicit ImageFile(const std::string &path);
    void read(uint64_t offset, void *out, size_t count);
    std::string_view format();
    cv::Mat decode(int flags = cv::IMREAD_COLOR);

    template<class Consume>
    bool readBlocks(Consume consume)
    {
        std::vector<uint8_t> buffer(1024 * 1024);
        for (uint64_t offset = 0; offset < length; )
        {
            const auto count = size_t(std::min<uint64_t>(buffer.size(), length - offset));
            read(offset, buffer.data(), count);
            if (!consume(buffer.data(), count))
            {
                return false;
            }
            offset += count;
        }
        return true;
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
    std::unique_ptr<std::FILE, decltype(&std::fclose)> stream{nullptr, std::fclose};
    std::mutex mutex;
};

using ImageInput = std::shared_ptr<ImageFile>;
std::shared_ptr<ImageSource> openJxl(ImageInput file, const ImageRead &task);
std::shared_ptr<ImageSource> openAvif(ImageInput file, const ImageRead &task);
std::shared_ptr<ImageSource> openStandardImage(ImageInput file, std::string_view format);
} // namespace mosaicraft
