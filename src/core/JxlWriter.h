#pragma once

#include <cstddef>
#include <functional>
#include <iosfwd>
#include <opencv2/core.hpp>
#include <string>

namespace mosaicraft
{
class RuntimeContext;

// render supplies RGB8 for the requested rectangle and may throw on failure.
void writeJxl(std::ostream &output, cv::Size size, int quality, unsigned threads, size_t memoryBudget,
              const std::function<void(cv::Rect, cv::Mat &)> &render, RuntimeContext *runtime);
void writeJxl(const std::string &path, cv::Size size, int quality, unsigned threads, size_t memoryBudget,
              const std::function<void(cv::Rect, cv::Mat &)> &render, RuntimeContext *runtime);
} // namespace mosaicraft
