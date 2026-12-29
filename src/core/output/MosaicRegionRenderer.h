#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <opencv2/imgproc.hpp>
#include <vector>

namespace mosaicraft
{

class MosaicRegionRenderer
{
public:
    using Load = std::function<std::shared_ptr<const cv::Mat>(size_t)>;

    MosaicRegionRenderer(cv::Size tile, int columns, size_t count, Load load);
    void render(cv::Rect region, cv::Mat &rgb, unsigned workers);
    void renderPadded(cv::Rect region, cv::Size paddedSize, cv::Mat &rgb, unsigned workers);
    void reuseFailures(cv::Rect source, cv::Rect destination);
    int failures() const { return failures_; }

private:
    cv::Size tile_;
    int columns_;
    Load load_;
    std::mutex mutex_;
    std::vector<uint8_t> missing_;
    int failures_ = 0;
};

} // namespace mosaicraft
