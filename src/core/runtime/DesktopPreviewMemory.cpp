#include "DesktopPreviewMemory.h"
#include "TaskResources.h"

#include <atomic>
#include <chrono>
#include <mutex>

namespace mosaicraft
{
namespace
{
using Clock = std::chrono::steady_clock;
std::mutex memoryMutex;
// 只有 Qt 客户端会注册策略。独立 CLI 和 Web UI 继续使用原有系统预留。
std::atomic<int> desktopPercent{-1};
HostMemorySample latest;
HostMemorySample testSample;
Clock::time_point nextSample = Clock::time_point::min();
uint64_t outputBase = 0;
uint64_t outputReserved = 0;
uint64_t pending = 0;

HostMemorySample programMemory(HostMemorySample sample)
{
    const int percent = desktopPercent.load(std::memory_order_relaxed);
    return percent > 0 ? limitDesktopMemory(sample, percent, processResidentBytes()) : sample;
}

// Both cached budgets and direct measurements (including JXL sizing) use the test sample.
HostMemorySample sampleHostMemoryLocked()
{
    return programMemory(testSample.total ? testSample : systemMemorySample());
}

HostMemorySample readMemoryLocked(bool phaseChanged)
{
    const auto now = Clock::now();
    if (phaseChanged || now >= nextSample)
    {
        latest = sampleHostMemoryLocked();
        nextSample = now + std::chrono::seconds(1);
    }
    auto sample = latest;
    if (sample.total && outputReserved)
    {
        // 实时余量已扣除落地的分配。与启动时的预约上限取小值，避免再次扣除驻留字节。
        sample.available = std::min(sample.available, outputBase - std::min(outputBase, outputReserved));
    }
    return sample;
}

HostMemorySample readDesktopMemory(bool phaseChanged)
{
    const std::lock_guard lock(memoryMutex);
    auto sample = readMemoryLocked(phaseChanged);
    sample.available -= std::min(sample.available, pending);
    return sample;
}
}

bool setDesktopMemoryPercent(int percent)
{
    const std::lock_guard lock(memoryMutex);
    percent = std::clamp(percent, -1, 100);
    desktopPercent.store(percent, std::memory_order_relaxed);
    nextSample = Clock::time_point::min();
#ifdef _WIN32
    // 工作集覆盖 Qt 和第三方库。切回自动时恢复启动前的上限及其启用状态。
    static SIZE_T minimum = 0, maximum = 0;
    static DWORD flags = 0;
    static bool applied = false;
    const auto process = GetCurrentProcess();
    if (percent <= 0 && !applied)
    {
        return true;
    }
    if (!applied && !GetProcessWorkingSetSizeEx(process, &minimum, &maximum, &flags))
    {
        return false;
    }
    const auto limit = percent > 0 ? desktopMemoryLimit(systemMemorySample().total, percent) : maximum;
    const auto policy = percent > 0 || (flags & QUOTA_LIMITS_HARDWS_MAX_ENABLE)
        ? QUOTA_LIMITS_HARDWS_MAX_ENABLE : QUOTA_LIMITS_HARDWS_MAX_DISABLE;
    if (limit <= minimum || limit > SIZE_MAX ||
        !SetProcessWorkingSetSizeEx(process, minimum, static_cast<SIZE_T>(limit), policy))
    {
        return false;
    }
    applied = percent > 0;
#endif
    return true;
}

uint64_t hostMemoryReserve(uint64_t total)
{
    return desktopPercent.load(std::memory_order_relaxed) < 0 ? total / 5 : 0;
}

HostMemorySample sampleHostMemory()
{
    const std::lock_guard lock(memoryMutex);
    return sampleHostMemoryLocked();
}

HostMemorySample desktopMemorySample()
{
    return readDesktopMemory(false);
}

void setDesktopMemoryTestSample(HostMemorySample sample)
{
    const std::lock_guard lock(memoryMutex);
    testSample = sample;
    nextSample = Clock::time_point::min();
}

DesktopOutputScope::DesktopOutputScope() = default;

DesktopOutputScope::~DesktopOutputScope() = default;

size_t hostBufferBudget(unsigned share)
{
    const auto sample = desktopMemorySample();
    return static_cast<size_t>(std::min<uint64_t>(SIZE_MAX,
        hostMemoryHeadroom(sample.total, sample.available) / share));
}

HostAllocation::~HostAllocation()
{
    release();
}

bool HostAllocation::grow(uint64_t bytes)
{
    const std::lock_guard lock(memoryMutex);
    const auto sample = readMemoryLocked(false);
    const auto limit = hostMemoryHeadroom(sample.total, sample.available);
    if (bytes > limit - std::min(limit, pending))
    {
        return false;
    }
    pending += bytes;
    m_pending += bytes;
    return true;
}

void HostAllocation::release()
{
    if (m_pending)
    {
        const std::lock_guard lock(memoryMutex);
        pending -= m_pending;
        m_pending = 0;
        if (latest.programLimit)
        {
            // 预约已转成实际分配，下一次申请不能再使用分配前的进程余量。
            nextSample = Clock::time_point::min();
        }
    }
}

HostMemorySample outputHostMemory()
{
    // 阶段交接要重新读取余量，校验期间已经驻留的贴图由写出预算单独计入。
    return readDesktopMemory(true);
}

DesktopOutputReservation::DesktopOutputReservation(HostMemorySample sample, uint64_t bytes)
{
    if (!sample.total || !bytes)
    {
        return;
    }
    const std::lock_guard lock(memoryMutex);
    if (!outputReserved)
    {
        outputBase = sample.available;
    }
    m_bytes = std::min(bytes, outputBase - outputReserved);
    outputReserved += m_bytes;
}

DesktopOutputReservation::~DesktopOutputReservation()
{
    if (m_bytes)
    {
        const std::lock_guard lock(memoryMutex);
        outputReserved -= m_bytes;
        nextSample = Clock::time_point::min();
    }
}
} // namespace mosaicraft
