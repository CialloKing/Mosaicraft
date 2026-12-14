#pragma once
#include "ImageSource.h"
#include "UnicodeIO.h"
#include <cstdio>
#include <mutex>

namespace mosaicraft
{
// 所有解码器持有同一打开句柄，延迟读取不会因路径被替换而串到另一文件。
class ImageFile
{
public:
    explicit ImageFile(const std::string &path);
    void read(uint64_t offset, void *out, size_t count);
    std::string_view format();
    cv::Mat decode(int flags = cv::IMREAD_COLOR);

    // imdecode 需要把压缩字节表示为单行 Mat，超过列数范围时改用文件接口。
    bool needsFileDecoder() const
    {
        return length > INT_MAX;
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
