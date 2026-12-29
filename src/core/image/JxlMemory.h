#pragma once
#include "core/runtime/ProcessResources.h"
#include <jxl/memory_manager.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstddef>
#include <new>

namespace mosaicraft
{
inline uint64_t jxlGroups(uint64_t width, uint64_t height)
{
    return ((width + 255) / 256) * ((height + 255) / 256);
}

inline unsigned jxlWorkers(uint64_t groups, uint64_t bytes, int requested)
{
    // 每个并行的 256×256 分组都要留出变换平面和整数工作区。
    constexpr auto scratch = 256 * 256 * (3 * sizeof(float) + 3 * sizeof(int32_t));
    return cpuWorkers(std::min<uint64_t>(groups, bytes / scratch), requested);
}

class JxlMemory
{
public:
    explicit JxlMemory(size_t limit) : m_limit(limit)
    {
    }

    JxlMemoryManager manager()
    {
        return {this, allocate, release};
    }

    size_t peak() const
    {
        return m_peak.load(std::memory_order_relaxed);
    }

    bool exhausted() const
    {
        return m_exhausted.load(std::memory_order_relaxed);
    }

private:
    struct alignas(std::max_align_t) Allocation
    {
        size_t size;
    };

    static void *allocate(void *opaque, size_t bytes) noexcept
    {
        auto &self = *static_cast<JxlMemory *>(opaque);
        auto used = self.m_used.load(std::memory_order_relaxed);
        for (;;)
        {
            if (self.m_limit - used < sizeof(Allocation) || bytes > self.m_limit - used - sizeof(Allocation))
            {
                self.m_exhausted.store(true, std::memory_order_relaxed);
                return nullptr;
            }
            if (self.m_used.compare_exchange_weak(used, used + bytes + sizeof(Allocation), std::memory_order_relaxed))
            {
                break;
            }
        }
        const auto allocated = used + bytes + sizeof(Allocation);
        auto peak = self.m_peak.load(std::memory_order_relaxed);
        while (peak < allocated && !self.m_peak.compare_exchange_weak(peak, allocated, std::memory_order_relaxed))
        {
        }
        auto *buffer = std::malloc(sizeof(Allocation) + bytes);
        if (!buffer)
        {
            self.m_used.fetch_sub(bytes + sizeof(Allocation), std::memory_order_relaxed);
            self.m_exhausted.store(true, std::memory_order_relaxed);
            return nullptr;
        }
        auto *allocation = new (buffer) Allocation{bytes};
        return allocation + 1;
    }

    static void release(void *opaque, void *buffer) noexcept
    {
        if (buffer)
        {
            auto &self = *static_cast<JxlMemory *>(opaque);
            auto *allocation = static_cast<Allocation *>(buffer) - 1;
            self.m_used.fetch_sub(allocation->size + sizeof(Allocation), std::memory_order_relaxed);
            std::free(allocation);
        }
    }

    size_t m_limit;
    std::atomic_size_t m_used{0}, m_peak{0};
    std::atomic_bool m_exhausted{false};
};

} // namespace mosaicraft
