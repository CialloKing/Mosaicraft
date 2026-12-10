#include "DesktopPreviewMemory.h"

#include <chrono>
#include <mutex>

namespace mosaicraft
{
namespace
{
using Clock = std::chrono::steady_clock;
std::mutex memoryMutex;
HostMemorySample latest;
HostMemorySample testSample;
Clock::time_point nextSample = Clock::time_point::min();
uint64_t outputBase = 0;
uint64_t outputReserved = 0;
uint64_t pending = 0;

HostMemorySample readMemoryLocked(bool phaseChanged)
{
    const auto now = Clock::now();
    if (phaseChanged || now >= nextSample)
    {
        latest = testSample.total ? testSample : sampleHostMemory();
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
    }
}
} // namespace mosaicraft
