#include "DesktopTasks.h"
#include "core/OutputPublication.h"
#include "core/ProjectService.h"

#include <QDir>
#include <QTemporaryDir>

#include <QObject>

using namespace mosaicraft;

DesktopTasks::DesktopTasks(QObject &receiver) : m_receiver(receiver), m_worker(&DesktopTasks::run, this)
{
}

DesktopTasks::~DesktopTasks()
{
    shutdown();
}

quint64 DesktopTasks::submit(Work work, Completion done, Progress progress, Diagnostic diagnostic, bool background)
{
    auto task = std::make_shared<Task>();
    task->work = std::move(work);
    task->done = std::move(done);
    task->progress = std::move(progress);
    task->diagnostic = std::move(diagnostic);
    {
        std::lock_guard lock(m_mutex);
        task->id = ++m_nextId;
        (background ? m_background : m_foreground).push_back(task);
    }
    m_ready.notify_one();
    return task->id;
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
            m_ready.wait(lock, [&] { return m_stopping || !m_foreground.empty() || !m_background.empty(); });
            if (m_stopping)
            {
                return;
            }
            auto &queue = m_foreground.empty() ? m_background : m_foreground;
            task = m_active = std::move(queue.front());
            queue.pop_front();
        }

        // The window owns delivery. Queued callbacks are discarded when their receiver is destroyed.
        RuntimeContext runtime(false, {}, [&](const ProgressSnapshot &progress)
        {
            if (task->progress)
            {
                QMetaObject::invokeMethod(&m_receiver, [task, progress] { task->progress(task->id, progress); },
                                          Qt::QueuedConnection);
            }
        }, &task->canceled, [&](const mosaicraft::Diagnostic &event)
        {
            if (task->diagnostic && event.code != "stage_started")
            {
                QMetaObject::invokeMethod(&m_receiver, [task, event] { task->diagnostic(task->id, event); },
                                          Qt::QueuedConnection);
            }
        });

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

mosaicraft::ServiceResult runDesktopHtmlArchive(const std::string &destination, bool overwrite,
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
    // 素材使用记录随最终 ZIP 提交，压缩失败或取消时不计为导出成功。
    return ProjectService().pack(pack, runtime, [&] { runtime.commitUsage(); });
}
