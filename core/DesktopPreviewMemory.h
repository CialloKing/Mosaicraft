#pragma once

#include "HostMemory.h"

#include <algorithm>
#include <cstddef>
#include <limits>

namespace mosaicraft
{
enum class PreviewPixels
{
    Canvas,
    Worker,
    Snapshot
};

inline uint64_t desktopPreviewMemoryLimit(uint64_t total, int percent)
{
    const auto ratio = static_cast<uint64_t>(std::clamp(percent, 1, 100));
    return total / 100 * ratio + total % 100 * ratio / 100;
}

// 在桌面预览的像素预算内优先保留已经驻留的像素。
inline size_t desktopPixelBudget(PreviewPixels owner, int percent, uint64_t total, uint64_t available, uint64_t resident)
{
    constexpr uint64_t MiB = 1024 * 1024, GiB = 1024 * MiB;
    if (total == 0)
    {
        // 系统余量未知时，快照走磁盘，像素缓存仍使用保守上限。
        return owner == PreviewPixels::Snapshot ? 0 : 64 * MiB;
    }
    const auto share = [owner](uint64_t bytes)
    {
        // 压缩快照最多占后台份额的一半，为合成保留解码空间。
        if (owner == PreviewPixels::Snapshot)
        {
            return bytes / 8;
        }
        return owner == PreviewPixels::Worker ? bytes / 4 : bytes - bytes / 4;
    };
    const auto configured = desktopPreviewMemoryLimit(total, percent);
    const uint64_t cap = share(std::min(configured, uint64_t(std::numeric_limits<size_t>::max())));
    const uint64_t reserve = std::clamp(total / 5, 512 * MiB, 6 * GiB);
    resident = std::min(resident, cap);
    if (available < reserve)
    {
        return static_cast<size_t>(resident - std::min(resident, reserve - available));
    }
    // 系统余量已扣除了驻留像素，正常情况下只对新增长的空间分配份额。
    return static_cast<size_t>(resident + std::min(cap - resident, share(available - reserve)));
}

HostMemorySample desktopMemorySample();

inline size_t desktopPixelBudget(PreviewPixels owner, int percent, uint64_t resident)
{
    const auto sample = desktopMemorySample();
    return desktopPixelBudget(owner, percent, sample.total, sample.available, resident);
}

// 只在桌面任务线程启用；CLI 和 Web UI 保持原有内存采样策略。
class DesktopOutputScope
{
public:
    DesktopOutputScope();
    ~DesktopOutputScope();
    DesktopOutputScope(const DesktopOutputScope &) = delete;
    DesktopOutputScope &operator=(const DesktopOutputScope &) = delete;
};

class DesktopOutputReservation
{
public:
    DesktopOutputReservation(HostMemorySample sample, uint64_t bytes);
    ~DesktopOutputReservation();
    DesktopOutputReservation(const DesktopOutputReservation &) = delete;
    DesktopOutputReservation &operator=(const DesktopOutputReservation &) = delete;

private:
    uint64_t m_bytes = 0;
};

HostMemorySample outputHostMemory();
} // namespace mosaicraft
