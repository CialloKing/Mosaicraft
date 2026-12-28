#pragma once

#include "core/MosaicOutput.h"

#include <chrono>

namespace mosaicraft::output_detail
{
using Clock = std::chrono::steady_clock;

inline double milliseconds(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

inline bool isPngImage(const MosaicEngine::Config &config, const detail::OutputPlan &plan)
{
    return config.outputMode == OutputMode::Image && plan.format == "png";
}
} // namespace mosaicraft::output_detail
