#pragma once

#include "ImageFile.h"
#include "Bmff.h"
#include <avif/avif.h>
#include <map>

namespace mosaicraft
{
struct AvifView
{
    cv::Rect crop;
    unsigned rotation = 0;
    int mirror = -1;
    void aperture(const avifCleanApertureBox &box);
    cv::Size size() const;
    cv::Rect original(cv::Rect area) const;
    cv::Mat orient(cv::Mat pixels) const;
};

struct AvifItem
{
    std::string type;
    std::vector<std::pair<uint64_t, uint64_t>> extents;
    std::vector<unsigned> properties, children;
    unsigned alpha = 0, premultipliedBy = 0;
};

struct AvifCell
{
    unsigned color, alpha;
    bool premultiplied;
    size_t key;
};

// 只保留元数据和原文件的范围。临时单图容器由当前图块的原始属性及 AV1 数据构成。
struct AvifGrid
{
    ImageInput file;
    std::map<unsigned, AvifItem> items;
    std::vector<bmff::Box> properties;
    std::vector<AvifCell> cells;
    std::vector<uint8_t> propertyData;
    unsigned primary = 0;
    int columns = 0;
    cv::Size tile;
    AvifView view;

    bool parse(ImageMetadata &info, const ImageRead &task);
    bmff::Boxes single(const AvifCell &cell) const;
};
} // namespace mosaicraft
