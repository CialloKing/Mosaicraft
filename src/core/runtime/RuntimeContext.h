#pragma once
#include "core/output/avif/AvifGridPlanner.h"
#include "core/features/ColorDistribution.h"
#include "core/output/OutputPlan.h"
#include "TaskResources.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <utility>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace cv
{
class Mat;
}

namespace mosaicraft
{
struct AvifOutputStats;
struct Diagnostic
{
    uint64_t sequence = 0;
    int64_t timestamp = 0;
    std::string code, severity, stage, message, field, path;
};

struct ProgressActivity
{
    std::string id, unit;
    uint64_t completed = 0;
    int64_t total = -1;
    std::optional<double> ratePerSecond;

    std::optional<double> percent() const;
    std::optional<double> remainingSeconds() const;
};

struct ProgressSnapshot
{
    std::string stage;
    std::vector<ProgressActivity> activities;
    int64_t updatedAt = 0;
    int64_t startedAt = 0;
    uint32_t stageIndex = 0;
    double elapsedSeconds = 0;

    bool canCancelAvif() const;
    std::optional<double> stagePercent() const;
};

struct Artifact
{
    std::string id, kind, path, mime;
    uint64_t bytes = 0;
    std::filesystem::file_time_type modified{};
    bool directory = false;
};

struct WarningSummary
{
    uint64_t count = 0;
    std::string message;
    std::vector<std::string> paths;
};

struct QualitySummary
{
    uint64_t scored = 0;
    double mean = 0, median = 0, p90 = 0, p99 = 0;
};

struct RuntimeSnapshot
{
    ProgressSnapshot progress;
    Diagnostic diagnostic;
    uint64_t warningCount = 0;
    std::map<std::string, WarningSummary> warnings;
    std::string featureBackend, scoreBackend, fallbackReason, format;
    std::string computeDevice, scoreMode, kernelVersion;
    int64_t width = 0, height = 0;
    int matched = 0, failed = 0;
    std::map<std::string, double> metrics;
    std::vector<Artifact> artifacts;
    std::optional<detail::OutputPlan> outputPlan;
    std::optional<AvifGridPlan> avifPlan;
    std::shared_ptr<const BuildVisuals> buildVisuals;
    std::shared_ptr<const cv::Mat> outputPreview;
    std::deque<ResourceSample> resourceSamples;
    std::array<ResourceAggregate, resourceNames.size()> resources{};
    std::optional<QualitySummary> quality;
};

struct EventPage
{
    std::vector<Diagnostic> events;
    uint64_t firstSequence = 0, nextCursor = 0, dropped = 0;
    bool truncated = false;
};

// 一次执行独占上下文；线程只更新有界内存，HTTP 读取不进入业务管线。
class RuntimeContext
{
  public:
    using StageHandler = std::function<void(const std::string &)>;
    using ProgressHandler = std::function<void(const ProgressSnapshot &)>;
    using DiagnosticHandler = std::function<void(const Diagnostic &)>;

    explicit RuntimeContext(bool console = true, StageHandler stageHandler = {},
                            ProgressHandler progressHandler = {},
                            const std::atomic_bool *cancel = nullptr, DiagnosticHandler diagnosticHandler = {})
        : m_console(console), m_stageHandler(std::move(stageHandler)),
          m_progressHandler(std::move(progressHandler)), m_cancel(cancel),
          m_diagnosticHandler(std::move(diagnosticHandler))
    {
    }
    bool cancellationRequested() const noexcept;
    void checkCanceled();
    void stage(const std::string &name) noexcept;
    void advance(const std::string &id, uint64_t completed, int64_t total, const std::string &unit,
                 bool force = false) noexcept;
    void emit(const std::string &severity, const std::string &code, const std::string &message,
              const std::string &field = {}, const std::string &path = {}, uint64_t count = 1) noexcept;
    bool fail(const std::string &code, const std::string &message, const std::string &field = {},
              const std::string &path = {}) noexcept;
    void backends(const std::string &features, const std::string &scoring, const std::string &reason = {}) noexcept;
    void computeIdentity(const std::string &device, const std::string &mode, const std::string &kernel) noexcept;
    void output(int64_t width, int64_t height, const std::string &format, int matched, int failed) noexcept;
    void planOutput(const detail::OutputPlan &plan, const std::string &requestedPath) noexcept;
    void planAvifOutput(const AvifGridPlan &plan) noexcept;
    void avifMetrics(const AvifOutputStats &stats, uint64_t writtenBytes) noexcept;
    void metric(const std::string &name, double value) noexcept;
    void buildVisuals(BuildVisuals data) noexcept;
    void requestOutputPreview()
    {
        m_outputPreviewRequested = true;
    }
    bool outputPreviewRequested() const
    {
        return m_outputPreviewRequested;
    }
    void outputPreview(cv::Mat pixels);
    void resourceSample(const ResourceSample &sample) noexcept;
    void qualitySummary(const QualitySummary &summary) noexcept;
    void gpuDevice(const std::string &pciBus) noexcept;
    std::string gpuDevice() const;
    void artifact(const std::string &id, const std::string &kind, const std::string &path,
                  const std::string &mime = "application/octet-stream") noexcept;
    RuntimeSnapshot snapshot() const;
    void relocateArtifacts(const std::string &from, const std::string &to);
    void discardArtifacts();
    void queueUsage(const std::string &dbPath, std::unordered_map<int, int> usage, const std::string &hash,
                    const std::string &target);
    void commitUsage();
    EventPage events(uint64_t after, size_t limit = 100) const;

  private:
    bool m_console;
    bool m_outputPreviewRequested = false;
    const StageHandler m_stageHandler;
    // 观察者在进度锁内按顺序收到快照，不应再访问当前 RuntimeContext。
    const ProgressHandler m_progressHandler;
    const std::atomic_bool *const m_cancel;
    const DiagnosticHandler m_diagnosticHandler;
    std::string m_usageDb, m_usageHash, m_usageTarget;
    std::unordered_map<int, int> m_pendingUsage;
    mutable std::mutex m_mutex;
    RuntimeSnapshot m_snapshot;
    std::string m_gpuDevice;
    std::deque<Diagnostic> m_events;
    size_t m_eventBytes = 0;
    uint64_t m_sequence = 0, m_dropped = 0;
    const std::chrono::steady_clock::time_point m_started = std::chrono::steady_clock::now();
    std::map<std::string, std::chrono::steady_clock::time_point> m_lastProgress;
};

std::string truncateUtf8(const std::string &text, size_t bytes);

// 解析器在读取字段时记录字段名，避免从面向人的英文错误中反推字段。
struct RequestError
{
    std::string message, field;
    bool empty() const
    {
        return message.empty();
    }
    RequestError &operator=(const std::string &value)
    {
        message = value;
        return *this;
    }
    operator const std::string &() const
    {
        return message;
    }
};
} // namespace mosaicraft
