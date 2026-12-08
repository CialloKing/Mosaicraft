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
    const auto ratio = static_cast<uint64_t>(percent > 0 ? std::min(percent, 100) : 100);
    return total / 100 * ratio + total % 100 * ratio / 100;
}

// 在桌面预览的像素预算内优先保留已经驻留的像素。
inline size_t desktopPixelBudget(PreviewPixels owner, int percent, uint64_t total, uint64_t available, uint64_t resident)
{
    if (total == 0)
    {
        // 探测失败时只执行当前工作，避免在没有余量证据时增长缓存。
        return 0;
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
    const uint64_t reserve = hostMemoryReserve(total);
    resident = std::min(resident, cap);
    if (available < reserve)
    {
        return static_cast<size_t>(resident - std::min(resident, reserve - available));
    }
    // 系统余量已扣除了驻留像素，正常情况下只对新增长的空间分配份额。
    return static_cast<size_t>(resident + std::min(cap - resident, share(available - reserve)));
}

HostMemorySample desktopMemorySample();

// 离屏回归用固定主机样本，避免其他进程的内存波动改变测试路径。
void setDesktopMemoryTestSample(HostMemorySample sample);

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
