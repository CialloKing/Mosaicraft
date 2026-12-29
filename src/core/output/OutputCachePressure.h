#pragma once

#include "core/runtime/HostMemory.h"
#include "core/image/ImageCache.h"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <string_view>

namespace mosaicraft
{
inline bool adaptiveOutputCache()
{
    const auto *policy = std::getenv("MOSAICRAFT_OUTPUT_CACHE");
    return !policy || std::string_view(policy) != "fixed";
}

inline size_t shrinkOutputCacheBudget(size_t limit, size_t resident, HostMemorySample sample)
{
    if (!sample.total)
    {
        return limit;
    }
    const auto reserve = hostMemoryReserve(sample.total) + sample.excess;
    resident = std::min(resident, limit);
    if (sample.available < reserve)
    {
        return resident - static_cast<size_t>(std::min<uint64_t>(resident, reserve - sample.available));
    }
    // 驻留贴图已从可用内存扣除。只允许在现有上限内保留剩余可用余量。
    return resident + static_cast<size_t>(std::min<uint64_t>(limit - resident, sample.available - reserve));
}

class OutputCachePressure
{
public:
    OutputCachePressure(ImageCache &cache, size_t limit, bool enabled)
        : m_cache(cache), m_limit(limit), m_next(enabled && limit ? 0 : stopped)
    {
    }

    void check()
    {
        auto next = m_next.load(std::memory_order_relaxed);
        if (next == stopped)
        {
            return;
        }
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        // 在途采样使用同一哨兵，避免其他工作线程重复查询或用较早的结果覆盖回收决定。
        if (now < next || !m_next.compare_exchange_strong(next, stopped, std::memory_order_acquire,
                                                           std::memory_order_relaxed))
        {
            return;
        }
        const auto sample = sampleHostMemory();
        const auto reduced = shrinkOutputCacheBudget(m_limit, m_cache.cachedBytes(), sample);
        if (reduced < m_limit)
        {
            m_cache.setBudget(reduced);
            m_limit = reduced;
        }
        m_next.store(reduced ? now + 1000 : stopped, std::memory_order_release);
    }

    size_t finalBudget() const
    {
        return m_limit;
    }

private:
    ImageCache &m_cache;
    static constexpr int64_t stopped = std::numeric_limits<int64_t>::max();
    size_t m_limit;
    std::atomic<int64_t> m_next;
};
} // namespace mosaicraft
