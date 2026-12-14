#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <opencv2/core.hpp>
#include <string>

namespace mosaicraft
{
class RuntimeContext;

struct JxlEncodingOptions
{
    int quality, effort;
    unsigned threads;
    size_t memoryBudget;
    bool seek;
};

uint64_t jxlCoverageBytes(cv::Size size);

// render supplies RGB8 for the requested rectangle and may throw on failure.
void writeJxl(const std::string &path, cv::Size size, const JxlEncodingOptions &options,
              const std::function<void(cv::Rect, cv::Mat &)> &render, RuntimeContext *runtime);
uint64_t measureJxl(cv::Size size, int quality, int effort, bool seek,
                    const std::function<void(cv::Rect, cv::Mat &)> &render,
                    RuntimeContext *runtime, int requestedThreads = 0);
} // namespace mosaicraft
