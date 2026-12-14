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

// 启动和保存设置时应用到整个桌面进程。0 表示按系统可用量自动调整。
bool setDesktopMemoryPercent(int percent);

inline uint64_t desktopMemoryLimit(uint64_t total, int percent)
{
    const auto ratio = static_cast<uint64_t>(percent > 0 ? std::min(percent, 100) : 100);
    return total / 100 * ratio + total % 100 * ratio / 100;
}

inline HostMemorySample limitDesktopMemory(HostMemorySample sample, int percent, uint64_t resident)
{
    if (percent > 0 && sample.total)
    {
        sample.programLimit = desktopMemoryLimit(sample.total, percent);
        const auto charged = std::min(sample.programLimit, resident);
        sample.available = std::min(sample.available, sample.programLimit - charged);
        sample.excess = resident - charged;
    }
    return sample;
}

// 在桌面预览的像素预算内优先保留已经驻留的像素。
inline size_t desktopPixelBudget(PreviewPixels owner, int percent, HostMemorySample sample, uint64_t resident)
{
    if (!sample.total)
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
    const auto configured = sample.programLimit ? sample.programLimit : desktopMemoryLimit(sample.total, percent);
    const uint64_t cap = share(std::min(configured, uint64_t(std::numeric_limits<size_t>::max())));
    const uint64_t reserve = hostMemoryReserve(sample.total) + sample.excess;
    resident = std::min(resident, cap);
    if (sample.available < reserve)
    {
        return static_cast<size_t>(resident - std::min(resident, reserve - sample.available));
    }
    // 系统余量已扣除了驻留像素，正常情况下只对新增长的空间分配份额。
    return static_cast<size_t>(resident + std::min(cap - resident, share(sample.available - reserve)));
}

HostMemorySample desktopMemorySample();

// 离屏回归用固定主机样本，避免其他进程的内存波动改变测试路径。
void setDesktopMemoryTestSample(HostMemorySample sample);

inline size_t desktopPixelBudget(PreviewPixels owner, int percent, uint64_t resident)
{
    return desktopPixelBudget(owner, percent, desktopMemorySample(), resident);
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
