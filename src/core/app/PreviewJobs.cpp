#include "JobManager.h"
#include "core/runtime/platform/ConsoleGuard.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <iostream>
#include <sstream>
#include <utility>

namespace mosaicraft
{
std::string JobManager::submitPreview(MosaicRequest request, uint32_t seed,
                                      std::shared_ptr<const MosaicSelection> source,
                                      std::shared_ptr<const MosaicSelection> compareRight)
{
    auto job = std::make_shared<PreviewJob>();
    job->snapshot.request = std::move(request);
    job->snapshot.seed = seed;
    job->source = std::move(source);
    job->compareRight = std::move(compareRight);
    job->runtime->stage("queued");
    job->queuedAt = job->accessed = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        trimPreviews();
        job->snapshot.id = m_sessionId + "-" + std::to_string(m_nextPreviewId++);
        if (m_pendingPreview)
        {
            m_previews.erase(m_pendingPreview->snapshot.id);
        }
        if (m_runningPreview)
        {
            m_runningPreview->interrupted = false;
            m_runningPreview->canceled = true;
        }
        m_previews.emplace(job->snapshot.id, job);
        m_pendingPreview = job;
    }
    m_cv.notify_one();
    return job->snapshot.id;
}

bool JobManager::getPreview(const std::string &id, PreviewSnapshot &out)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    trimPreviews();
    const auto it = m_previews.find(id);
    if (it == m_previews.end())
    {
        return false;
    }
    it->second->accessed = std::chrono::steady_clock::now();
    out = it->second->snapshot;
    // 仅在交给请求的快照上保活取消标志，任务自身不持有指向自己的共享引用。
    out.canceled = std::shared_ptr<const std::atomic_bool>(it->second, &it->second->canceled);
    const auto runtime = it->second->runtime->snapshot();
    out.progress = runtime.progress;
    // Completed operations retain their diagnostics, including sampling and comparison failures.
    if (out.state == JobState::Queued || out.state == JobState::Running || out.state == JobState::Canceled)
    {
        out.result.runtime = runtime;
    }
    return true;
}

bool JobManager::closePreview(const std::string &id)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_previews.find(id);
        if (it == m_previews.end())
        {
            return false;
        }
        if (std::find(m_pinnedPreviews.begin(), m_pinnedPreviews.end(), id) != m_pinnedPreviews.end())
        {
            return true;
        }
        it->second->canceled = true;
        if (m_pendingPreview == it->second)
        {
            m_pendingPreview.reset();
        }
        m_previews.erase(it);
        m_releasePreviewWorkspace = m_previews.empty();
    }
    m_cv.notify_one();
    return true;
}

bool JobManager::pinPreview(int slot, const std::string &id)
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    if (slot < 0 || slot >= static_cast<int>(m_pinnedPreviews.size()))
    {
        return false;
    }
    if (!id.empty())
    {
        const auto found = m_previews.find(id);
        if (found == m_previews.end() || !found->second->snapshot.selection)
        {
            return false;
        }
    }
    m_pinnedPreviews[slot] = id;
    trimPreviews();
    return true;
}

void JobManager::trimPreviews()
{
    const auto cutoff = std::chrono::steady_clock::now() - std::chrono::minutes(10);
    std::vector<std::shared_ptr<PreviewJob>> finished;
    size_t pinned = 0;
    for (auto it = m_previews.begin(); it != m_previews.end();)
    {
        const auto &job = it->second;
        if (job == m_pendingPreview || job == m_runningPreview)
        {
            ++it;
        }
        else if (std::find(m_pinnedPreviews.begin(), m_pinnedPreviews.end(), it->first) != m_pinnedPreviews.end())
        {
            ++pinned;
            ++it;
        }
        else if (job->accessed < cutoff)
        {
            job->canceled = true;
            it = m_previews.erase(it);
        }
        else
        {
            finished.push_back(job);
            ++it;
        }
    }
    std::sort(finished.begin(), finished.end(), [](const auto &left, const auto &right)
    {
        return left->accessed > right->accessed;
    });
    for (size_t i = 4 - pinned; i < finished.size(); ++i)
    {
        finished[i]->canceled = true;
        m_previews.erase(finished[i]->snapshot.id);
    }
}

void JobManager::runPreview(const std::shared_ptr<PreviewJob> &job)
{
    ConsoleQuickEditGuard guard;
    const auto started = std::chrono::steady_clock::now();
    const auto queuedMs = std::chrono::duration_cast<std::chrono::milliseconds>(started - job->queuedAt).count();
    std::cout << ("[Preview] started " + job->snapshot.id + " (queued for " + std::to_string(queuedMs) + " ms)\n")
              << std::flush;
    std::shared_ptr<MosaicSelection> selection;
    ServiceResult result;
    FileSizeSample fileSample;
    std::shared_ptr<PreviewComparison> comparison;
    try
    {
        if (job->compareRight)
        {
            comparison = std::make_shared<PreviewComparison>();
            result = comparePreview(job->snapshot.request, *job->source, *job->compareRight, job->canceled, *comparison, job->runtime.get());
        }
        else if (job->source)
        {
            result = sampleMosaicSize(job->snapshot.request, *job->source, fileSample, job->runtime.get());
        }
        else
        {
            selection = std::make_shared<MosaicSelection>();
            selection->useReferencePixels = true;
            MosaicService service(MOSAICRAFT_TRIAL_HOT_ANN ? &m_libraryIndex : nullptr);
            result = service.preview(job->snapshot.request, job->snapshot.effectiveSeed(), m_previewWorkspace, job->canceled,
                                     *selection, *job->runtime);
        }
    }
    catch (const std::exception &error)
    {
        result = ServiceResult::failure(1, error.what());
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (job->interrupted && !m_pendingPreview && !m_stopping &&
            m_previews.find(job->snapshot.id) != m_previews.end())
        {
            // 用户仍在等待这份预览，正式任务结束后继续处理。
            job->interrupted = false;
            job->canceled = false;
            // 被正式任务抢占时，旧的取消诊断不能污染恢复后的预览。
            job->resetRuntime();
            job->snapshot.state = JobState::Queued;
            job->runtime->stage("queued");
            job->queuedAt = std::chrono::steady_clock::now();
            m_pendingPreview = job;
        }
        else if (job->canceled)
        {
            job->snapshot.state = JobState::Canceled;
        }
        else
        {
            job->snapshot.state = result.ok ? JobState::Succeeded : JobState::Failed;
            if (result.ok)
            {
                job->snapshot.selection = std::move(selection);
                if (comparison)
                {
                    job->snapshot.comparison = std::move(comparison);
                }
                else if (job->source)
                {
                    job->snapshot.fileSample = fileSample;
                }
            }
            job->snapshot.result = std::move(result);
            job->source.reset();
            job->compareRight.reset();
        }
        job->accessed = std::chrono::steady_clock::now();
        m_runningPreview.reset();
        trimPreviews();
    }

    // 控制台可能被重定向，写日志不能阻塞 HTTP 读取任务状态。
    const auto &snapshot = job->snapshot;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    std::ostringstream summary;
    summary << "[Preview] " << jobStateName(snapshot.state) << ' ' << snapshot.id << " after " << elapsed << " ms";
    if (snapshot.fileSample)
    {
        summary << " (" << snapshot.fileSample->regions << " sampled regions)";
    }
    else if (snapshot.state == JobState::Succeeded)
    {
        summary << " (" << snapshot.result.runtime.matched << " matched, " << snapshot.result.runtime.failed
                << " without candidates)";
    }
    else if (snapshot.state == JobState::Failed)
    {
        if (!snapshot.result.runtime.diagnostic.code.empty())
        {
            summary << " [" << snapshot.result.runtime.diagnostic.code << ']';
        }
        summary << ": " << snapshot.result.message;
    }
    else if (snapshot.state == JobState::Queued)
    {
        summary << " (resumes after the foreground job)";
    }
    summary << '\n';
    std::cout << summary.str() << std::flush;
}

void JobManager::interruptPreview()
{
    if (m_runningPreview && !m_runningPreview->canceled)
    {
        m_runningPreview->interrupted = true;
        m_runningPreview->canceled = true;
    }
}
} // namespace mosaicraft
