#include "TargetImage.h"
#include <opencv2/imgproc.hpp>
#include <algorithm>

namespace mosaicraft
{
TargetImage::TargetImage(cv::Mat pixels) : cols(pixels.cols), rows(pixels.rows), image(std::move(pixels))
{
    info.width = cols;
    info.height = rows;
}

TargetImage::TargetImage(std::shared_ptr<ImageSource> source, cv::Size work, const ImageRead &task)
    : cols(work.width), rows(work.height), working(work)
{
    info.width = cols;
    info.height = rows;
    const auto &meta = source->metadata();
    // Grid 不展开原画布。缩小后工作图能驻留时一次生成，避免重复计算缩放权重。
    if (info.bytes() <= task.budget() && (!meta.supportsEfficientRegionRead || work != meta.size()))
    {
        image = source->scaledWindow(work, {{}, work}, task);
    }
    else
    {
        input = std::move(source);
        info.supportsEfficientRegionRead = true;
        if (meta.format == "jxl")
        {
            // 顺序解码留在可取消的准备阶段，不在第一个特征工作线程里隐式触发。
            input->readRegion({0, 0, 1, 1}, task);
        }
    }
}

void TargetImage::pad(cv::Size padded)
{
    if (size() == padded)
    {
        return;
    }
    if (padded.width < cols || padded.height < rows)
    {
        throw std::invalid_argument("invalid padded target size");
    }
    if (!image.empty() && uint64_t(padded.width) * padded.height * 3 > ImageRead{}.budget())
    {
        // 狭长目标配大匹配块时，补边本身也可能超过可用内存。
        working = image.size();
        input = std::make_shared<TargetImage>(image);
        image.release();
        info.supportsEfficientRegionRead = true;
    }
    if (!image.empty())
    {
        cv::copyMakeBorder(image, image, 0, padded.height - rows, 0, padded.width - cols,
                           cv::BORDER_REFLECT | cv::BORDER_ISOLATED);
    }
    cols = padded.width;
    rows = padded.height;
    info.width = cols;
    info.height = rows;
}

cv::Mat TargetImage::readTile(size_t position, cv::Size grid, const ImageRead &task)
{
    if (grid.empty() || empty() || cols % grid.width || rows % grid.height ||
        position / grid.width >= size_t(grid.height))
    {
        throw std::out_of_range("invalid target tile or grid");
    }
    const int w = cols / grid.width, h = rows / grid.height;
    return readRegion({int(position % grid.width) * w, int(position / grid.width) * h, w, h}, task);
}

cv::Mat TargetImage::region(cv::Rect r, const ImageRead &task) const
{
    if (!image.empty())
    {
        return image(r);
    }
    if (r.br().x <= working.width && r.br().y <= working.height)
    {
        return input->scaledWindow(working, r, task);
    }
    // 越过右下边缘的插值邻居也按全图反射。一个维度不足一个格子时可多次折返。
    const auto indices = [](int start, int length, int extent)
    {
        std::vector<int> result(length);
        for (int i = 0; i < length; ++i)
        {
            result[i] = cv::borderInterpolate((start + i) % (2 * extent), extent, cv::BORDER_REFLECT);
        }
        return result;
    };
    const auto xs = indices(r.x, r.width, working.width);
    const auto ys = indices(r.y, r.height, working.height);
    const auto [x0, x1] = std::minmax_element(xs.begin(), xs.end());
    const auto [y0, y1] = std::minmax_element(ys.begin(), ys.end());
    const auto src = input->scaledWindow(working, {*x0, *y0, *x1 - *x0 + 1, *y1 - *y0 + 1}, task);
    cv::Mat result(r.size(), CV_8UC3);
    for (int y = 0; y < r.height; ++y)
    {
        const auto *from = src.ptr<cv::Vec3b>(ys[y] - *y0);
        auto *to = result.ptr<cv::Vec3b>(y);
        for (int x = 0; x < r.width; ++x)
        {
            to[x] = from[xs[x] - *x0];
        }
    }
    return result;
}
} // namespace mosaicraft
