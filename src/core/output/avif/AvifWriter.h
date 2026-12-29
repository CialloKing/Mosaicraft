#pragma once

#include "AvifGridPlanner.h"
#include <functional>

namespace mosaicraft
{
class RuntimeContext;
using AvifRender = std::function<void(cv::Rect, cv::Size, cv::Mat &)>;
using AvifMaterialId = std::function<int64_t(size_t)>;
using AvifReuseFailures = std::function<void(cv::Rect, cv::Rect)>;

struct AvifOutputStats
{
    unsigned gridCells = 0, uniqueEncodeTasks = 0, actualEncodes = 0;
    unsigned materialReuseHits = 0, payloadDedupHits = 0;
    uint64_t dedupSavedBytes = 0, metadataBytes = 0;
    double encodingMs = 0, muxingMs = 0, dedupMs = 0;
};

struct AvifGridSample
{
    uint64_t bytes = 0, pixels = 0;
    unsigned regions = 0;
    bool complete = false;
};

AvifGridSample measureAvifGrid(const AvifGridPlan &plan, const AvifEncodingOptions &options, int quality,
                               const AvifRender &render, RuntimeContext *runtime, const AvifMaterialId &materialAt,
                               unsigned maxPixels);

AvifOutputStats writeAvif(const std::string &path, const AvifGridPlan &plan, const AvifEncodingOptions &options,
                          int legacyQuality, const AvifRender &render, RuntimeContext *runtime,
                          const AvifMaterialId &materialAt = {}, const AvifReuseFailures &reuseFailures = {});
} // namespace mosaicraft
