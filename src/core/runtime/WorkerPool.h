#pragma once

#include "core/ProcessResources.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

namespace mosaicraft
{

// 一个任务内复用工作线程；run 返回前所有任务和异常均已收束。
class WorkerPool
{
  public:
    enum class Work
    {
        Tasks,
        PipelineRoles
    };

    explicit WorkerPool(unsigned requested = 0, Work work = Work::Tasks) : m_work(work)
    {
        // 相互等待的阶段必须各自启动，只在处理一个工作单元时获取 CPU 配额。
        const auto count = work == Work::Tasks ? cpuLimit(static_cast<int>(requested)) : requested;
        try
        {
            for (unsigned i = 0; i < count; ++i)
            {
                m_threads.emplace_back(
                    [this]()
                    {
                        worker();
                    });
            }
        }
        catch (...)
        {
            stop();
            throw;
        }
    }

    ~WorkerPool()
    {
        stop();
    }
    WorkerPool(const WorkerPool &) = delete;
    WorkerPool &operator=(const WorkerPool &) = delete;

    void run(std::size_t count, std::function<void(std::size_t)> job)
    {
        if (m_work == Work::Tasks && CpuActivity::onWorker())
        {
            // 嵌套工作由现有调用者完成，避免等待已经占满的 CPU 配额。
            for (size_t index = 0; index < count; ++index)
            {
                job(index);
            }
            return;
        }
        start(count, std::move(job));
        wait();
    }

    size_t size() const
    {
        return m_threads.size();
    }

    template<class Job>
    void runChunks(size_t count, size_t grain, Job job)
    {
        if (grain <= 1)
        {
            run(count, std::move(job));
            return;
        }
        // 只按块调度独立行；每一行的候选与最终选图顺序保持不变。
        run(count / grain + (count % grain != 0), [&](size_t block)
        {
            const size_t first = block * grain;
            for (size_t i = first; i < first + std::min(grain, count - first); ++i)
            {
                job(i);
            }
        });
    }

    // start/wait 允许任务内预取下一批；同一个池同时只能持有一个批次。
    void start(std::size_t count, std::function<void(std::size_t)> job)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_running)
        {
            throw std::logic_error("worker batch already running");
        }
        m_job = std::move(job);
        m_count = count;
        m_next = 0;
        m_error = nullptr;
        m_remaining = m_threads.size();
        m_running = true;
        ++m_generation;
        m_ready.notify_all();
    }

    void wait()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (!m_running)
        {
            return;
        }
        m_done.wait(lock,
                    [this]()
                    {
                        return m_remaining == 0;
                    });
        m_job = {};
        m_running = false;
        if (m_error)
        {
            std::rethrow_exception(m_error);
        }
    }

  private:
    void stop()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_ready.notify_all();
        for (auto &thread : m_threads)
        {
            thread.join();
        }
    }

    void worker()
    {
        std::size_t generation = 0;
        for (;;)
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_ready.wait(lock,
                         [&]()
                         {
                             return m_stop || m_generation != generation;
                         });
            if (m_stop)
            {
                return;
            }
            generation = m_generation;
            lock.unlock();
            try
            {
                for (std::size_t i = m_next.fetch_add(1); i < m_count; i = m_next.fetch_add(1))
                {
                    std::optional<CpuActivity> activity;
                    if (m_work == Work::Tasks)
                    {
                        activity.emplace();
                    }
                    m_job(i);
                }
            }
            catch (...)
            {
                std::lock_guard<std::mutex> errorLock(m_mutex);
                if (!m_error)
                {
                    m_error = std::current_exception();
                }
                m_next = m_count;
            }
            lock.lock();
            if (--m_remaining == 0)
            {
                m_done.notify_one();
            }
        }
    }

    std::vector<std::thread> m_threads;
    Work m_work;
    std::mutex m_mutex;
    std::condition_variable m_ready, m_done;
    std::function<void(std::size_t)> m_job;
    std::exception_ptr m_error;
    std::atomic<std::size_t> m_next{0};
    std::size_t m_count = 0, m_remaining = 0, m_generation = 0;
    bool m_stop = false;
    bool m_running = false;
};

} // namespace mosaicraft
