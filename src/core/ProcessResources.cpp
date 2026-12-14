#include "ProcessResources.h"

#include "HostMemory.h"
#include "WorkerPool.h"

#include <opencv2/core/parallel/parallel_backend.hpp>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <vector>
#ifdef __linux__
#include <filesystem>
#include <fstream>
#include <sched.h>
#include <string_view>
#endif

namespace mosaicraft
{
namespace
{
std::mutex cpuMutex;
std::condition_variable cpuReleased;
unsigned active = 0;
thread_local unsigned depth = 0;
thread_local int cvWorker = 0;

#ifdef __linux__
const std::vector<std::filesystem::path> &controlGroups()
{
    static const auto paths = []
    {
        constexpr std::string_view unifiedPrefix = "0::/";
        const std::filesystem::path mount("/sys/fs/cgroup");
        std::vector<std::filesystem::path> result{mount};
        std::ifstream membership("/proc/self/cgroup");
        std::string line;
        while (std::getline(membership, line))
        {
            if (line.compare(0, unifiedPrefix.size(), unifiedPrefix) != 0)
            {
                continue;
            }
            auto parent = mount;
            for (const auto &part : std::filesystem::path(line.substr(unifiedPrefix.size())))
            {
                if (part == ".." || part.is_absolute())
                {
                    break;
                }
                parent /= part;
                result.push_back(parent);
            }
            break;
        }
        return result;
    }();
    return paths;
}
#endif

unsigned detectCpuLimit()
{
    unsigned count = std::max(1u, std::thread::hardware_concurrency());
#ifdef _WIN32
    const auto process = GetCurrentProcess();
    std::vector<USHORT> groups(GetActiveProcessorGroupCount());
    auto size = static_cast<USHORT>(groups.size());
    if (size > 1 && GetProcessGroupAffinity(process, &size, groups.data()) && size > 1)
    {
        count = 0;
        for (size_t i = 0; i < size; ++i)
        {
            count += GetActiveProcessorCount(groups[i]);
        }
    }
    else
    {
        DWORD_PTR mask = 0, system = 0;
        if (GetProcessAffinityMask(process, &mask, &system) && mask)
        {
            count = 0;
            for (; mask; mask &= mask - 1)
            {
                ++count;
            }
        }
    }
    JOBOBJECT_CPU_RATE_CONTROL_INFORMATION rate{};
    if (QueryInformationJobObject(nullptr, JobObjectCpuRateControlInformation, &rate, sizeof(rate), nullptr) &&
        (rate.ControlFlags & JOB_OBJECT_CPU_RATE_CONTROL_ENABLE) &&
        (rate.ControlFlags & JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP))
    {
        count = (count * rate.CpuRate + 9999) / 10000;
    }
#elif defined(__linux__)
    cpu_set_t cpus;
    if (sched_getaffinity(0, sizeof(cpus), &cpus) == 0)
    {
        count = CPU_COUNT(&cpus);
    }
    for (const auto &group : controlGroups())
    {
        uint64_t quota = 0, period = 0;
        std::ifstream rate(group / "cpu.max");
        if (rate >> quota >> period && period)
        {
            const auto threads = quota / period + (quota % period != 0);
            count = static_cast<unsigned>(std::min<uint64_t>(count, threads));
        }
    }
#endif
    return std::max(1u, count);
}

class OpenCvScheduler final : public cv::parallel::ParallelForAPI
{
public:
    void parallel_for(int tasks, FN_parallel_for_body_cb_t body, void *data) override
    {
        const auto count = std::min(tasks, getNumThreads());
        std::unique_lock lock(m_mutex, std::defer_lock);
        if (count <= 1 || CpuActivity::onWorker() || !lock.try_lock())
        {
            CpuActivity activity;
            body(0, tasks, data);
            return;
        }
        if (!m_pool)
        {
            m_pool.emplace(cpuLimit());
        }
        m_pool->run(static_cast<size_t>(count), [=](size_t index)
        {
            cvWorker = static_cast<int>(index);
            body(int(int64_t(tasks) * index / count), int(int64_t(tasks) * (index + 1) / count), data);
            cvWorker = 0;
        });
    }

    int getThreadNum() const override { return cvWorker; }
    int getNumThreads() const override { return static_cast<int>(cpuLimit(m_requested.load())); }
    int setNumThreads(int requested) override { return m_requested.exchange(requested); }
    const char *getName() const override { return "Mosaicraft"; }

private:
    std::atomic<int> m_requested{0};
    std::mutex m_mutex;
    std::optional<WorkerPool> m_pool;
};
}

HostMemorySample systemMemorySample()
{
    HostMemorySample sample;
    sample.available = availableMemory(&sample.total);
#ifdef _WIN32
    MEMORYSTATUSEX memory{sizeof(memory)};
    if (GlobalMemoryStatusEx(&memory))
    {
        sample.available = std::min(sample.available, memory.ullAvailPageFile);
    }
#elif defined(__linux__)
    for (const auto &group : controlGroups())
    {
        uint64_t limit = 0, usage = 0;
        std::ifstream maximum(group / "memory.max");
        std::ifstream current(group / "memory.current");
        if (maximum >> limit && current >> usage)
        {
            sample.total = std::min(sample.total, limit);
            sample.available = std::min(sample.available, limit - std::min(limit, usage));
        }
    }
#endif
    return sample;
}

unsigned cpuLimit(int requested)
{
    // 同一进程的工作池共用亲和性和系统配额的检测结果。
    static const unsigned capacity = detectCpuLimit();
    return requested > 0 ? std::min(capacity, static_cast<unsigned>(requested)) : capacity;
}

unsigned cpuWorkers(uint64_t jobs, int requested)
{
    // 工作池的 0 表示自动，而不是空池。空批次也不要意外启动整个池。
    return static_cast<unsigned>(std::clamp<uint64_t>(jobs, 1, cpuLimit(requested)));
}

CpuActivity::CpuActivity()
{
    if (depth++ == 0)
    {
        std::unique_lock lock(cpuMutex);
        cpuReleased.wait(lock, []()
        {
            return active < cpuLimit();
        });
        ++active;
    }
}

unsigned CpuActivity::expand(unsigned desired)
{
    if (depth > 1 || desired <= 1 + m_extra)
    {
        return 1 + m_extra;
    }
    // 已持有一个执行位，不能再等待其他任务归还配额，否则并发解码会互相等待。
    const std::lock_guard lock(cpuMutex);
    const auto extra = std::min(desired - 1 - m_extra, cpuLimit() - active);
    active += extra;
    m_extra += extra;
    return 1 + m_extra;
}

CpuActivity::~CpuActivity()
{
    if (--depth == 0)
    {
        {
            const std::lock_guard lock(cpuMutex);
            active -= 1 + m_extra;
        }
        if (m_extra)
        {
            cpuReleased.notify_all();
        }
        else
        {
            cpuReleased.notify_one();
        }
    }
}

bool CpuActivity::onWorker()
{
    return depth != 0;
}

void configureOpenCvScheduling()
{
    cv::parallel::setParallelForBackend(std::make_shared<OpenCvScheduler>(), false);
}
}
