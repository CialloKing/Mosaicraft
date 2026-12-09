#pragma once

#include "core/EditorSession.h"
#include "core/LibraryMaintenance.h"
#include "compute/ComputeBackend.h"

#include <condition_variable>
#include <deque>
#include <thread>
#include <variant>

#include <QJsonObject>
#include <QtGlobal>

class QObject;

struct DesktopCapabilities
{
    std::vector<mosaicraft::compute::Device> devices;
    bool smartCropBuild = false;
    bool smartCropCuda = false;
    bool smartCropVulkan = false;
    bool smartCropCudaVulkan = false;
};

struct DesktopToolResult
{
    mosaicraft::ServiceResult status;
    QJsonObject data;
};

using DesktopTaskResult = std::variant<mosaicraft::ServiceResult, mosaicraft::EditorPreviewResult,
    mosaicraft::EditorCandidatesResult, mosaicraft::EditorReplaceResult, mosaicraft::DesktopLibraryResult,
    DesktopCapabilities, DesktopToolResult, mosaicraft::EditorHeatmapResult>;

class DesktopTasks
{
public:
    using Work = std::function<DesktopTaskResult(mosaicraft::EditorSession &, mosaicraft::RuntimeContext &)>;
    using Progress = std::function<void(quint64, const mosaicraft::ProgressSnapshot &)>;
    using Diagnostic = std::function<void(quint64, const mosaicraft::Diagnostic &)>;
    using Completion = std::function<void(quint64, DesktopTaskResult)>;

    explicit DesktopTasks(QObject &receiver);
    ~DesktopTasks();
    quint64 submit(Work work, Completion done, Progress progress = {}, Diagnostic diagnostic = {}, bool background = false);
    void cancel(quint64 id);
    void cancelAll();
    void shutdown();
    void resetEditor();

private:
    struct Task
    {
        quint64 id = 0;
        std::atomic_bool canceled{false};
        Work work;
        Progress progress;
        Diagnostic diagnostic;
        Completion done;
    };

    void run();

    QObject &m_receiver;
    std::mutex m_mutex;
    std::condition_variable m_ready;
    std::deque<std::shared_ptr<Task>> m_foreground, m_background;
    std::shared_ptr<Task> m_active;
    quint64 m_nextId = 0;
    bool m_stopping = false;
    std::thread m_worker;
};

mosaicraft::ServiceResult runDesktopHtmlArchive(const std::string &destination, bool overwrite,
    const std::vector<std::string> &inputs, mosaicraft::RuntimeContext &runtime,
    const std::function<mosaicraft::ServiceResult(const std::string &)> &render);
