#pragma once

#include "AvifGridPlanner.h"

namespace mosaicraft
{
struct AvifMergeRange
{
    unsigned width, height, firstX, firstY, stepX, stepY, lastX, lastY, maxArea, maxBlocks;
};

using AvifGridCandidate = std::function<AvifGridPlan(unsigned, unsigned)>;

// 合法性和并发预算由规划器统一决定，搜索只读取最终素材身份。
AvifGridPlan optimizeAvifGrid(const AvifMergeRange &range, const AvifGridCandidate &candidate,
                              const AvifMaterialLayout &materials, uint64_t available);
} // namespace mosaicraft
