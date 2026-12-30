#include "MosaicRegionRenderer.h"

namespace mosaicraft
{

MosaicRegionRenderer::MosaicRegionRenderer(cv::Size tile, int columns, size_t count, Load load)
    : tile_(tile), columns_(columns), load_(std::move(load)), missing_(count)
{
}

void MosaicRegionRenderer::render(cv::Rect region, cv::Mat &rgb, unsigned workers)
{
    rgb.create(region.size(), CV_8UC3);
    const int lastX = (region.x + region.width - 1) / tile_.width;
    const int lastY = (region.y + region.height - 1) / tile_.height;
    const int firstX = region.x / tile_.width, firstY = region.y / tile_.height;
    const int columns = lastX - firstX + 1, total = columns * (lastY - firstY + 1);
    const auto paint = [&](const cv::Range &range)
    {
        for (int i = range.start; i < range.end; ++i)
        {
            const int x = firstX + i % columns, y = firstY + i / columns;
            const size_t index = static_cast<size_t>(y) * columns_ + x;
            const cv::Rect tile(x * tile_.width, y * tile_.height, tile_.width, tile_.height);
            const auto overlap = region & tile;
            auto part = rgb(overlap - region.tl());
            if (auto image = load_(index))
            {
                // 保持整块贴图的缩放与叠图坐标，避免输出块交界改变像素。
                cv::cvtColor((*image)(overlap - tile.tl()), part, cv::COLOR_BGR2RGB);
            }
            else
            {
                part.setTo(cv::Scalar::all(64));
                std::lock_guard lock(mutex_);
                if (!missing_[index])
                {
                    missing_[index] = 1;
                    ++failures_;
                }
            }
        }
    };
    // JXL 常规编码逐个请求大区块，按互不重叠的素材格并行准备像素。
    // 快速无损编码会并发请求 256×256 小块，避免在回调内再次分派工作。
    if (workers > 1 && total > 1 && rgb.total() > 256 * 256)
    {
        cv::parallel_for_({0, total}, paint, double(workers));
    }
    else
    {
        paint({0, total});
    }
}

void MosaicRegionRenderer::renderPadded(cv::Rect region, cv::Size paddedSize, cv::Mat &rgb, unsigned workers)
{
    rgb.create(paddedSize, CV_8UC3);
    auto valid = rgb(cv::Rect({}, region.size()));
    render(region, valid, workers);
    if (region.size() != paddedSize)
    {
        cv::copyMakeBorder(valid, rgb, 0, paddedSize.height - region.height,
                           0, paddedSize.width - region.width, cv::BORDER_REPLICATE | cv::BORDER_ISOLATED);
    }
}

void MosaicRegionRenderer::reuseFailures(cv::Rect source, cv::Rect destination)
{
    std::lock_guard lock(mutex_);
    if (!failures_)
    {
        return;
    }
    // 引用块可能只显示代表块的左上区域，裁掉的格位不参与缺失统计。
    const auto start = [&](cv::Point point)
    {
        return size_t(point.y / tile_.height) * columns_ + point.x / tile_.width;
    };
    const auto from = start(source.tl()), to = start(destination.tl());
    for (int y = 0; y < destination.height / tile_.height; ++y)
    {
        for (int x = 0; x < destination.width / tile_.width; ++x)
        {
            const auto offset = size_t(y) * columns_ + x;
            if (missing_[from + offset] && !missing_[to + offset])
            {
                missing_[to + offset] = 1;
                ++failures_;
            }
        }
    }
}

} // namespace mosaicraft
