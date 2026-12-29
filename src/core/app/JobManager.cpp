#include "JobManager.h"
#include "core/api/ApiJson.h"
#include "HistoryStore.h"
#include "core/runtime/platform/ConsoleGuard.h"

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>
#include <utility>

namespace mosaicraft
{
const char* jobStateName(JobState state)
{
    switch (state)
    {
    case JobState::Queued: return "queued";
    case JobState::Running: return "running";
    case JobState::Succeeded: return "succeeded";
    case JobState::Failed: return "failed";
    case JobState::Canceled: return "canceled";
    }
    return "unknown";
}

JobManager::~JobManager()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopping = true;
        if (m_runningPreview)
        {
            m_runningPreview->canceled = true;
        }
    }
    m_cv.notify_all();
    if (m_worker.joinable())
    {
        m_worker.join();
    }
}

JobManager::JobManager(bool autoStartWorker, bool persistentHistory)
{
    std::random_device random;
    std::ostringstream session;
    session << std::hex;
    for (int i = 0; i < 4; ++i)
    {
        session << std::setw(8) << std::setfill('0') << random();
    }
    m_sessionId = session.str();
    if (persistentHistory)
    {
        m_history = std::make_unique<HistoryStore>();
    }
    if (autoStartWorker)
    {
        m_worker = std::thread([this]() { workerLoop(); });
    }
}

bool JobManager::getJob(const std::string &id, JobSnapshot &out) const
{
    std::shared_ptr<RuntimeContext> runtime;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_jobs.find(id);
        if (found == m_jobs.end())
        {
            return false;
        }
        out = found->second->snapshot;
        runtime = found->second->runtime;
    }
    out.result.runtime = runtime->snapshot();
    return true;
}

bool JobManager::getEvents(const std::string &id, uint64_t after, size_t limit, EventPage &out) const
{
    std::shared_ptr<RuntimeContext> runtime;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_jobs.find(id);
        if (found == m_jobs.end())
        {
            return false;
        }
        runtime = found->second->runtime;
    }
    out = runtime->events(after, limit);
    return true;
}

bool JobManager::waitJob(const std::string& id, JobSnapshot& out)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    m_cv.wait(lock, [this, &id]() {
        auto it = m_jobs.find(id);
        if (it == m_jobs.end()) return true;
        JobState state = it->second->snapshot.state;
        return state == JobState::Succeeded || state == JobState::Failed || state == JobState::Canceled;
    });

    auto it = m_jobs.find(id);
    if (it == m_jobs.end()) return false;
    out = it->second->snapshot;
    return true;
}

std::vector<JobSnapshot> JobManager::listJobs() const
{
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &entry : m_jobs)
        {
            ids.push_back(entry.first);
        }
    }
    std::vector<JobSnapshot> jobs;
    for (const auto &id : ids)
    {
        JobSnapshot snapshot;
        if (getJob(id, snapshot))
        {
            snapshot.requestJson.clear();
            jobs.push_back(std::move(snapshot));
        }
    }
    std::sort(jobs.begin(), jobs.end(),
              [](const auto &left, const auto &right)
              {
                  return left.createdAt != right.createdAt ? left.createdAt > right.createdAt : left.id > right.id;
              });
    return jobs;
}

void JobManager::trimFinishedJobs()
{
    // 调用方持有任务锁；只移除内存记录，不访问或删除产物。
    std::vector<std::shared_ptr<JobRecord>> finished;
    for (const auto &entry : m_jobs)
    {
        const auto state = entry.second->snapshot.state;
        if (state != JobState::Queued && state != JobState::Running)
        {
            finished.push_back(entry.second);
        }
    }
    std::sort(finished.begin(), finished.end(),
              [](const auto &left, const auto &right)
              {
                  return left->snapshot.finishedAt > right->snapshot.finishedAt;
              });
    for (size_t i = 50; i < finished.size(); ++i)
    {
        m_jobs.erase(finished[i]->snapshot.id);
    }
}

bool JobManager::cancelJob(const std::string &id, JobSnapshot &out)
{
    {
        std::lock_guard lock(m_mutex);
        const auto it = m_jobs.find(id);
        if (it == m_jobs.end())
        {
            return false;
        }
        auto &record = *it->second;
        if (record.snapshot.state == JobState::Running)
        {
            out = record.snapshot;
            // 只取消正在写出分块 AVIF 的任务。发布阶段由事务接管。
            out.result.runtime = record.runtime->snapshot();
            const auto &progress = out.result.runtime.progress;
            if (progress.stage == "encoding_output" && std::any_of(progress.activities.begin(),
                progress.activities.end(), [](const auto &item) { return item.id == "avif_tiles"; }))
            {
                record.canceled = true;
                return true;
            }
            return false;
        }
    }
    return cancelQueuedJob(id, out);
}

bool JobManager::cancelQueuedJob(const std::string& id, JobSnapshot& out)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    auto it = m_jobs.find(id);
    if (it == m_jobs.end()) return false;

    auto& record = it->second;
    if (record->snapshot.state != JobState::Queued)
    {
        out = record->snapshot;
        return false;
    }

    for (auto q = m_queue.begin(); q != m_queue.end(); ++q)
    {
        if (*q == id)
        {
            m_queue.erase(q);
            break;
        }
    }

    record->snapshot.state = JobState::Canceled;
    record->selection.reset();
    record->snapshot.result = ServiceResult::failure(1, "job canceled");
    record->snapshot.finishedAt = std::chrono::system_clock::now();
    record->runtime->stage("canceled");
    record->snapshot.result.runtime = record->runtime->snapshot();
    out = record->snapshot;
    trimFinishedJobs();
    if (m_history && m_history->available() && !m_history->record(m_sessionId, out))
    {
        std::cerr << "WARNING: cannot save job history for " << id << '\n';
    }
    lock.unlock();
    m_cv.notify_all();
    return true;
}

int JobManager::clearFinishedJobs()
{
    int removed = 0;
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto it = m_jobs.begin(); it != m_jobs.end(); )
    {
        JobState state = it->second->snapshot.state;
        if (state == JobState::Succeeded || state == JobState::Failed || state == JobState::Canceled)
        {
            it = m_jobs.erase(it);
            removed++;
        }
        else
        {
            ++it;
        }
    }
    return removed;
}

std::string JobManager::nextId()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::ostringstream oss;
    oss << "job-" << std::setw(6) << std::setfill('0') << m_nextId++;
    return oss.str();
}

void JobManager::workerLoop()
{
    while (true)
    {
        std::string id;
        std::shared_ptr<PreviewJob> preview;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            const bool work = m_cv.wait_for(lock, std::chrono::minutes(1), [this]() {
                return m_stopping || !m_queue.empty() || m_pendingPreview || m_releasePreviewWorkspace;
            });
            if (!work)
            {
                trimPreviews();
                m_libraryIndex = {}; // 空闲队列不长期占用图库资源。
                m_releasePreviewWorkspace = m_previews.empty();
            }
            if (m_stopping && m_queue.empty()) return;
            if (m_releasePreviewWorkspace)
            {
                m_previewWorkspace = {};
                m_releasePreviewWorkspace = false;
            }
            if (!m_queue.empty())
            {
                id = m_queue.front();
                m_queue.pop_front();
                auto record = m_jobs.find(id);
                if (record == m_jobs.end() || record->second->snapshot.state != JobState::Queued)
                {
                    continue;
                }
                // 取出队列与置 Running 必须在同一把锁里，取消不能在两者之间成功。
                record->second->snapshot.state = JobState::Running;
                record->second->snapshot.startedAt = std::chrono::system_clock::now();
            }
            else if (m_pendingPreview)
            {
                preview = std::move(m_pendingPreview);
                m_runningPreview = preview;
                preview->snapshot.state = JobState::Running;
            }
        }
        if (preview)
        {
            runPreview(preview);
            continue;
        }
        if (id.empty())
        {
            continue;
        }

        std::shared_ptr<JobRecord> record;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto it = m_jobs.find(id);
            if (it == m_jobs.end())
            {
                continue;
            }
            record = it->second;
        }

        const auto &type = record->snapshot.type;
        if (record->resultTask)
        {
            runResultJob(record);
        }
        else if (type == "render" || type == "project-check" || type == "project-pack")
        {
            runProjectJob(id);
        }
        else if (type == "build")
        {
            ConsoleQuickEditGuard guard;
            m_libraryIndex = {};
            runBuildJob(id);
        }
        else {
            ConsoleQuickEditGuard guard;
            runMosaicJob(id);
        }
    }
}

void JobManager::finishJob(const std::string& id, const ServiceResult& result,
                           std::shared_ptr<const nlohmann::json> payload)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_jobs.find(id);
        if (it == m_jobs.end()) return;
        auto& record = it->second;
        record->snapshot.result = result;
        record->snapshot.payload = std::move(payload);
        record->snapshot.state = result.ok ? JobState::Succeeded :
            record->canceled ? JobState::Canceled : JobState::Failed;
        record->snapshot.finishedAt = std::chrono::system_clock::now();
        // 在发布结束状态前落盘，任务结束后重启也能读取同一条摘要。
        if (m_history && m_history->available() && !m_history->record(m_sessionId, record->snapshot))
        {
            std::cerr << "WARNING: cannot save job history for " << id << '\n';
        }
        trimFinishedJobs();
    }
    m_cv.notify_all();
}
} // namespace mosaicraft
