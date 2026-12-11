#include "MosaicRegionRenderer.h"

namespace mosaicraft
{

MosaicRegionRenderer::MosaicRegionRenderer(cv::Size tile, int columns, size_t count, Load load)
    : tile_(tile), columns_(columns), load_(std::move(load)), missing_(count)
{
}

void MosaicRegionRenderer::render(cv::Rect region, cv::Mat &rgb)
{
    rgb.create(region.size(), CV_8UC3);
    const int lastX = (region.x + region.width - 1) / tile_.width;
    const int lastY = (region.y + region.height - 1) / tile_.height;
    for (int y = region.y / tile_.height; y <= lastY; ++y)
    {
        for (int x = region.x / tile_.width; x <= lastX; ++x)
        {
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
    }
}

void MosaicRegionRenderer::renderPadded(cv::Rect region, cv::Size paddedSize, cv::Mat &rgb)
{
    rgb.create(paddedSize, CV_8UC3);
    auto valid = rgb(cv::Rect({}, region.size()));
    render(region, valid);
    if (region.size() != paddedSize)
    {
        cv::copyMakeBorder(valid, rgb, 0, paddedSize.height - region.height,
                           0, paddedSize.width - region.width, cv::BORDER_REPLICATE | cv::BORDER_ISOLATED);
    }
}

} // namespace mosaicraft
