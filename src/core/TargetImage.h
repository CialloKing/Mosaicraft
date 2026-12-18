#pragma once
#include "ImageSource.h"

namespace mosaicraft
{
// 工作图既可驻留，也可只保存到源像素的映射。坐标始终包含匹配网格的镜像补边。
class TargetImage final : public ImageSource
{
public:
    TargetImage() = default;
    TargetImage(cv::Mat pixels);
    TargetImage(std::shared_ptr<ImageSource> source, cv::Size work, const ImageRead &task = {});
    void pad(cv::Size padded);
    // 任务只属于这一次读取，不能随像素缓存到下一次预览。
    cv::Mat readTile(size_t position, cv::Size grid, const ImageRead &task);
    const cv::Mat &resident() const
    {
        return image;
    }
    cv::Size size() const
    {
        return {cols, rows};
    }
    bool empty() const
    {
        return !cols || !rows;
    }
    uint64_t residentBytes() const
    {
        return image.total() * image.elemSize();
    }
    int cols = 0, rows = 0;

private:
    cv::Mat read(cv::Rect r, const ImageRead &task) override
    {
        return region(r, task);
    }
    cv::Mat region(cv::Rect r, const ImageRead &task) const;
    cv::Mat image;
    std::shared_ptr<ImageSource> input;
    cv::Size working;
};
} // namespace mosaicraft
