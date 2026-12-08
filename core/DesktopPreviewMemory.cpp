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
Clock::time_point nextSample = Clock::time_point::min();
uint64_t outputBase = 0;
uint64_t outputReserved = 0;
thread_local unsigned desktopOutputs = 0;

HostMemorySample readDesktopMemory(bool phaseChanged)
{
    const std::lock_guard lock(memoryMutex);
    const auto now = Clock::now();
    if (phaseChanged || now >= nextSample)
    {
        latest = sampleHostMemory();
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
}

HostMemorySample desktopMemorySample()
{
    return readDesktopMemory(false);
}

DesktopOutputScope::DesktopOutputScope()
{
    ++desktopOutputs;
}

DesktopOutputScope::~DesktopOutputScope()
{
    --desktopOutputs;
}

HostMemorySample outputHostMemory()
{
    // 阶段交接要重新读取余量，校验期间已经驻留的贴图由写出预算单独计入。
    return desktopOutputs ? readDesktopMemory(true) : sampleHostMemory();
}

DesktopOutputReservation::DesktopOutputReservation(HostMemorySample sample, uint64_t bytes)
{
    if (!desktopOutputs || !sample.total || !bytes)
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
