#pragma once

#include "AvifGridPlanner.h"
#include <functional>

namespace mosaicraft
{
class RuntimeContext;
using AvifRender = std::function<void(cv::Rect, cv::Size, cv::Mat &)>;
void writeAvif(const std::string &path, const AvifGridPlan &plan, const AvifEncodingOptions &options,
               int legacyQuality, const AvifRender &render, RuntimeContext *runtime);
} // namespace mosaicraft
