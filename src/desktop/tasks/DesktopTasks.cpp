#include "DesktopTasks.h"
#include "core/api/ApiJson.h"
#include "core/output/OutputPublication.h"
#include "core/project/ProjectService.h"
#include "core/runtime/platform/UnicodeIO.h"

#include <QDir>
#include <QTemporaryDir>
#include <QUuid>

#include <QObject>

using namespace mosaicraft;

DesktopTasks::DesktopTasks(QObject &receiver, const QString &historyPath)
    : m_receiver(receiver), m_history(std::filesystem::path(historyPath.toStdWString())),
      m_sessionId(QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString()), m_worker(&DesktopTasks::run, this)
{
    m_progressTimer.setTimerType(Qt::PreciseTimer);
    QObject::connect(&m_progressTimer, &QTimer::timeout, &m_receiver, [this]()
    {
        std::shared_ptr<Task> task;
        {
            std::lock_guard lock(m_mutex);
            if (!m_active || !m_active->progress)
            {
                return;
            }
            task = m_active;
        }
        // 编码器长时间不发进度时，界面仍从任务启动时间更新计时。
        publishProgress(*task);
    });
    m_progressTimer.start(100);
}

DesktopTasks::~DesktopTasks()
{
    shutdown();
}

void DesktopTasks::publishProgress(Task &task)
{
    task.latestProgress.elapsedSeconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - task.started).count();
    task.progress(task.id, task.latestProgress);
}

quint64 DesktopTasks::submit(Work work, Completion done, Progress progress, Diagnostic diagnostic, bool background,
                             std::optional<DesktopTaskRecord> record)
{
    auto task = std::make_shared<Task>();
    task->work = std::move(work);
    task->done = std::move(done);
    task->progress = std::move(progress);
    task->diagnostic = std::move(diagnostic);
    task->record = std::move(record);
    if (task->record)
    {
        task->record->job.createdAt = std::chrono::system_clock::now();
    }
    {
        std::lock_guard lock(m_mutex);
        task->id = ++m_nextId;
        (background ? m_background : m_foreground).push_back(task);
    }
    m_ready.notify_one();
    return task->id;
}

bool DesktopTasks::history(nlohmann::json &records) const
{
    return m_history.list(records);
}

void DesktopTasks::cancel(quint64 id)
{
    std::lock_guard lock(m_mutex);
    if (m_active && m_active->id == id)
    {
        m_active->canceled = true;
    }
    for (const auto *queue : {&m_foreground, &m_background})
    {
        for (const auto &task : *queue)
        {
            if (task->id == id)
            {
                task->canceled = true;
            }
        }
    }
}

void DesktopTasks::cancelAll()
{
    std::lock_guard lock(m_mutex);
    if (m_active)
    {
        m_active->canceled = true;
    }
    for (const auto *queue : {&m_foreground, &m_background})
    {
        for (const auto &task : *queue)
        {
            task->canceled = true;
        }
    }
}

void DesktopTasks::shutdown()
{
    {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
        if (m_active)
        {
            m_active->canceled = true;
        }
        m_foreground.clear();
        m_background.clear();
    }
    m_ready.notify_one();
    if (m_worker.joinable())
    {
        m_worker.join();
    }
}

void DesktopTasks::resetEditor()
{
    submit([](EditorSession &session, RuntimeContext &)
    {
        session.reset();
        return ServiceResult::success();
    }, {});
}

void DesktopTasks::run()
{
    EditorSession session;
    while (true)
    {
        std::shared_ptr<Task> task;
        {
            std::unique_lock lock(m_mutex);
            m_ready.wait(lock, [&]
            {
                return m_stopping || !m_foreground.empty() || !m_background.empty();
            });
            if (m_stopping)
            {
                return;
            }
            auto &queue = m_foreground.empty() ? m_background : m_foreground;
            task = m_active = std::move(queue.front());
            queue.pop_front();
            task->started = std::chrono::steady_clock::now();
        }

        auto *record = task->record ? &*task->record : nullptr;
        const auto started = task->started;
        if (record)
        {
            record->job.startedAt = std::chrono::system_clock::now();
        }
        std::vector<std::pair<std::string, double>> stages;
        uint32_t stageIndex = 0;
        // The window owns delivery. Queued callbacks are discarded when their receiver is destroyed.
        RuntimeContext runtime(false, {}, [&](const ProgressSnapshot &progress)
        {
            if (record && stageIndex != progress.stageIndex)
            {
                stageIndex = progress.stageIndex;
                stages.emplace_back(progress.stage, progress.elapsedSeconds);
            }
            if (task->progress)
            {
                // 短任务可能在计时器首次刷新前完成，进度仍需先于完成回调送达。
                QMetaObject::invokeMethod(&m_receiver, [task, progress]
                {
                    task->latestProgress = progress;
                    publishProgress(*task);
                }, Qt::QueuedConnection);
            }
        }, &task->canceled, [&](const mosaicraft::Diagnostic &event)
        {
            if (task->diagnostic && event.code != "stage_started")
            {
                QMetaObject::invokeMethod(&m_receiver, [task, event]
                {
                    task->diagnostic(task->id, event);
                },
                                          Qt::QueuedConnection);
            }
        });

        TaskResourceMonitor monitor(runtime, record && record->monitor);
        DesktopTaskResult result;
        try
        {
            runtime.checkCanceled();
            result = task->work(session, runtime);
        }
        catch (const std::bad_alloc &)
        {
            result = runtimeResult(runtimeFailure(runtime, 3, "not enough memory", "out_of_memory"), runtime);
        }
        catch (const std::exception &error)
        {
            result = runtimeResult(runtimeFailure(runtime, 1, error.what()), runtime);
        }
        const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        monitor.stop();
        if (record)
        {
            try
            {
                auto &job = record->job;
                job.id = std::to_string(task->id);
                job.finishedAt = std::chrono::system_clock::now();
                std::visit([&](auto &value)
                {
                    using T = std::decay_t<decltype(value)>;
                    if constexpr (std::is_same_v<T, ServiceResult>)
                    {
                        job.result = value;
                    }
                    else if constexpr (!std::is_same_v<T, DesktopCapabilities>)
                    {
                        job.result = value.status;
                    }
                    if constexpr (std::is_same_v<T, EditorPreviewResult>)
                    {
                        if (value.status.ok)
                        {
                            auto request = nlohmann::json::parse(job.requestJson);
                            request["seed"] = value.seed;
                            request["desktopOptions"]["seedEdit"] = std::to_string(value.seed);
                            job.requestJson = request.dump();
                        }
                    }
                }, result);
                // The last resource sample is published during stop(), after the service has returned.
                auto snapshot = runtime.snapshot();
                if (snapshot.diagnostic.code.empty())
                {
                    snapshot.diagnostic = job.result.runtime.diagnostic;
                }
                job.result.runtime = std::move(snapshot);
                job.state = job.result.ok ? JobState::Succeeded :
                    job.result.runtime.diagnostic.code == "task_canceled" ? JobState::Canceled : JobState::Failed;
                auto timings = nlohmann::json::array();
                for (size_t i = 0; i < stages.size(); ++i)
                {
                    const auto &[name, start] = stages[i];
                    const auto end = i + 1 < stages.size() ? stages[i + 1].second : elapsed;
                    timings.push_back({{"stage", name}, {"seconds", std::max(0.0, end - start)}});
                }
                job.payload = std::make_shared<nlohmann::json>(nlohmann::json{
                    {"elapsedSeconds", elapsed}, {"stages", std::move(timings)}, {"events", eventPageToJson(runtime.events(0, 200))}});
                if (!m_history.recordDetails(m_sessionId, job))
                {
                    runtime.emit("warning", "desktop_history_write_failed", "Could not save desktop task history");
                }
            }
            catch (const std::exception &error)
            {
                runtime.emit("warning", "desktop_history_write_failed", error.what());
            }
        }
        {
            std::lock_guard lock(m_mutex);
            m_active.reset();
        }
        if (task->done)
        {
            QMetaObject::invokeMethod(&m_receiver, [task, result = std::move(result)]() mutable
            {
                task->done(task->id, std::move(result));
            }, Qt::QueuedConnection);
        }
    }
}

mosaicraft::ServiceResult runDesktopHtmlArchive(const std::string &destination, bool overwrite, int compressionLevel,
    const std::vector<std::string> &inputs, mosaicraft::RuntimeContext &runtime,
    const std::function<mosaicraft::ServiceResult(const std::string &)> &render)
{
    using namespace mosaicraft;
    protectOutput(destination, inputs);
    QTemporaryDir staging;
    if (!staging.isValid())
    {
        return runtimeResult(runtimeFailure(runtime, 2, staging.errorString().toStdString(), "output_unavailable"), runtime);
    }
    // 保留临时 HTML 目录直到校验和 ZIP64 写入结束。
    const auto html = QDir(staging.path()).filePath("project").toStdString();
    auto status = render(html);
    runtime.discardArtifacts();
    if (!status.ok)
    {
        return runtimeResult(std::move(status), runtime);
    }
    ProjectRequest pack;
    pack.projectPath = html;
    pack.outputPath = destination;
    pack.overwrite = overwrite;
    pack.zipCompressionLevel = compressionLevel;
    // 素材使用记录随最终 ZIP 提交，压缩失败或取消时不计为导出成功。
    return ProjectService().pack(pack, runtime, [&]
    {
        runtime.commitUsage();
    });
}
