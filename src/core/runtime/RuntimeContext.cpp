#include "RuntimeContext.h"
#include "core/output/avif/AvifWriter.h"
#include "core/library/storage/Database.h"
#include "core/runtime/platform/UnicodeIO.h"
#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <opencv2/core/mat.hpp>

namespace mosaicraft
{
void RuntimeContext::outputPreview(cv::Mat pixels)
{
    std::lock_guard lock(m_mutex);
    m_snapshot.outputPreview = std::make_shared<cv::Mat>(std::move(pixels));
}

namespace
{
int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}
size_t eventBytes(const Diagnostic &event)
{
    return event.code.size() + event.severity.size() + event.stage.size() + event.message.size() + event.field.size() +
           event.path.size() + sizeof(Diagnostic);
}
} // namespace

std::optional<double> ProgressActivity::percent() const
{
    if (total <= 0)
    {
        return {};
    }
    return 100.0 * std::min(completed, static_cast<uint64_t>(total)) / total;
}

std::optional<double> ProgressActivity::remainingSeconds() const
{
    if (total <= 0 || completed >= static_cast<uint64_t>(total) || ratePerSecond.value_or(0) <= 0)
    {
        return {};
    }
    return (static_cast<uint64_t>(total) - completed) / *ratePerSecond;
}

std::optional<double> ProgressSnapshot::stagePercent() const
{
    if (activities.empty())
    {
        return {};
    }
    if (stage == "preparing_target")
    {
        // 解码、指纹和缩放按顺序执行，像素数与行数不能相加。
        return activities.back().percent();
    }
    if (stage == "normalizing")
    {
        // 整批以已处理的文件数为准，单张的解码与缩放进度仅作明细。
        for (const auto &item : activities)
        {
            if (item.id == "images")
            {
                return item.percent();
            }
        }
        return activities.back().percent();
    }
    if (activities.front().id == "avif_tiles")
    {
        // 编码任务数与逻辑块数有关，按逻辑块进度计算总百分比。
        return activities.front().percent();
    }
    double completed = 0, total = 0;
    for (const auto &item : activities)
    {
        // 并行步骤只有在总量已知且单位相同时才能合计。
        if (item.total <= 0 || item.unit != activities.front().unit)
        {
            return {};
        }
        completed += std::min(item.completed, static_cast<uint64_t>(item.total));
        total += item.total;
    }
    return 100.0 * completed / total;
}

bool ProgressSnapshot::canCancelAvif() const
{
    return stage == "optimizing_avif_grid" || (stage == "encoding_output" &&
        std::any_of(activities.begin(), activities.end(), [](const auto &item)
        {
            return item.id == "avif_tiles";
        }));
}

bool RuntimeContext::cancellationRequested() const noexcept
{
    return m_cancel && m_cancel->load(std::memory_order_relaxed);
}

void RuntimeContext::checkCanceled()
{
    if (cancellationRequested())
    {
        fail("task_canceled", "task canceled");
        throw std::runtime_error("task canceled");
    }
}

std::string truncateUtf8(const std::string &text, size_t bytes)
{
    if (text.size() <= bytes)
    {
        return text;
    }
    size_t end = bytes > 3 ? bytes - 3 : 0;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80)
    {
        --end;
    }
    return text.substr(0, end) + "...";
}

void RuntimeContext::stage(const std::string &name) noexcept
{
    try
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_snapshot.progress.stage == name)
            {
                return;
            }
            auto &progress = m_snapshot.progress;
            const auto timestamp = nowMs();
            const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_started).count();
            progress = {name, {}, timestamp, timestamp, progress.stageIndex + 1, elapsed};
            m_lastProgress.clear();
            if (m_progressHandler)
            {
                m_progressHandler(m_snapshot.progress);
            }
        }
        emit("info", "stage_started", name);
        if (m_stageHandler)
        {
            m_stageHandler(name);
        }
    }
    catch (...)
    {
    }
}

void RuntimeContext::advance(const std::string &id, uint64_t completed, int64_t total, const std::string &unit,
                             bool force) noexcept
{
    try
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto now = std::chrono::steady_clock::now();
        auto &last = m_lastProgress[id];
        if (!force && now - last < std::chrono::milliseconds(200))
        {
            return;
        }
        auto &items = m_snapshot.progress.activities;
        auto found = std::find_if(items.begin(), items.end(),
                                  [&](const auto &item)
                                  {
                                      return item.id == id;
                                  });
        if (found == items.end())
        {
            items.push_back({id, unit, completed, total, {}});
        }
        else if (completed >= found->completed)
        {
            if (completed > found->completed)
            {
                // 各活动独立计时，避免并行阶段的其他计数或系统时间调整影响速度。
                const auto seconds = std::chrono::duration<double>(now - last).count();
                if (seconds > 0)
                {
                    const auto rate = (completed - found->completed) / seconds;
                    found->ratePerSecond = found->ratePerSecond.value_or(rate) * 0.75 + rate * 0.25;
                }
                found->completed = completed;
            }
            found->total = total;
        }
        else
        {
            // 并行生产者可能先递交较新的累计值。
            return;
        }
        last = now;
        m_snapshot.progress.updatedAt = nowMs();
        m_snapshot.progress.elapsedSeconds = std::chrono::duration<double>(now - m_started).count();
        if (m_progressHandler)
        {
            m_progressHandler(m_snapshot.progress);
        }
    }
    catch (...)
    {
    }
}

void RuntimeContext::emit(const std::string &severity, const std::string &code, const std::string &message,
                          const std::string &field, const std::string &path, uint64_t count) noexcept
{
    try
    {
        Diagnostic event;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            event = {++m_sequence,
                     nowMs(),
                     truncateUtf8(code, 128),
                     severity,
                     m_snapshot.progress.stage,
                     truncateUtf8(message, 4096),
                     truncateUtf8(field, 128),
                     truncateUtf8(path, 4096)};
            if (severity == "error" && m_snapshot.diagnostic.code.empty())
            {
                m_snapshot.diagnostic = event;
            }
            if (severity == "warning")
            {
                if (code == "cuda_resource_fallback" || code == "cuda_unavailable")
                {
                    m_snapshot.fallbackReason = event.message;
                }
                m_snapshot.warningCount += count;
                // 原因码由生产端的有限集合提供；路径样例独立限量。
                auto &summary = m_snapshot.warnings[event.code];
                summary.count += count;
                summary.message = event.message;
                if (!event.path.empty() && summary.paths.size() < 3 &&
                    std::find(summary.paths.begin(), summary.paths.end(), event.path) == summary.paths.end())
                {
                    summary.paths.push_back(event.path);
                }
            }
            m_eventBytes += eventBytes(event);
            m_events.push_back(event);
            while (m_events.size() > 256 || m_eventBytes > 256 * 1024)
            {
                m_eventBytes -= eventBytes(m_events.front());
                m_events.pop_front();
                ++m_dropped;
            }
        }
        if (m_diagnosticHandler)
        {
            m_diagnosticHandler(event);
        }
        if (m_console && severity != "info")
        {
            std::cerr << (severity == "error" ? "ERROR: [" : "WARN: [") << event.code << "] " << event.message
                      << std::endl;
        }
    }
    catch (...)
    {
    }
}

bool RuntimeContext::fail(const std::string &code, const std::string &message, const std::string &field,
                          const std::string &path) noexcept
{
    emit("error", code, message, field, path);
    return false;
}

void RuntimeContext::backends(const std::string &features, const std::string &scoring,
                              const std::string &reason) noexcept
{
    try
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_snapshot.featureBackend = features;
        m_snapshot.scoreBackend = scoring;
        if (!reason.empty())
        {
            m_snapshot.fallbackReason = reason;
        }
    }
    catch (...)
    {
    }
}

void RuntimeContext::computeIdentity(const std::string &device, const std::string &mode, const std::string &kernel) noexcept
{
    try
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_snapshot.computeDevice = device;
        m_snapshot.scoreMode = mode;
        m_snapshot.kernelVersion = kernel;
    }
    catch (...)
    {
    }
}

void RuntimeContext::output(int64_t width, int64_t height, const std::string &format, int matched, int failed) noexcept
{
    try
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_snapshot.width = width;
        m_snapshot.height = height;
        m_snapshot.format = format;
        m_snapshot.matched = matched;
        m_snapshot.failed = failed;
    }
    catch (...)
    {
    }
}

void RuntimeContext::metric(const std::string &name, double value) noexcept
{
    try
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_snapshot.metrics[name] = value;
    }
    catch (...)
    {
    }
}

void RuntimeContext::planAvifOutput(const AvifGridPlan &plan) noexcept
{
    try
    {
        std::lock_guard lock(m_mutex);
        if (plan.materialAligned)
        {
            auto &metrics = m_snapshot.metrics;
            metrics["avifGridOptimizationMs"] = plan.optimizationMs;
            metrics["avifGridSearchBytes"] = double(plan.searchBytes);
            metrics["avifGridCandidates"] = plan.candidates;
            metrics["avifGridPruned"] = plan.pruned;
            metrics["avifGridDominated"] = plan.dominated;
            metrics["avifGridExactSearch"] = plan.exactSearch;
            metrics["avifEquivalentMaterials"] = double(plan.equivalentMaterials);
            const auto area = uint64_t(plan.materialsPerBlockX) * plan.materialsPerBlockY;
            const auto slots = uint64_t(plan.size.width / (plan.tile.width / plan.materialsPerBlockX)) *
                (plan.size.height / (plan.tile.height / plan.materialsPerBlockY));
            metrics["avifPaddingMaterials"] = double(plan.count() * area - slots);
            if (plan.equivalentMaterials && slots)
            {
                metrics["avifAreaSavedRatio"] = 1.0 - double(plan.equivalentMaterials) / double(slots);
            }
        }
        m_snapshot.avifPlan = plan;
        m_snapshot.avifPlan->grouped.reset(); // 任务历史只保存统计，不延长编码映射的寿命。
    }
    catch (...)
    {
    }
}

void RuntimeContext::avifMetrics(const AvifOutputStats &stats, uint64_t writtenBytes) noexcept
{
    try
    {
        std::lock_guard lock(m_mutex);
        auto &metrics = m_snapshot.metrics;
        metrics["avifBytesWritten"] = double(writtenBytes);
        metrics["avifGridCells"] = stats.gridCells;
        metrics["avifUniqueEncodeTasks"] = stats.uniqueEncodeTasks;
        metrics["avifActualEncodes"] = stats.actualEncodes;
        metrics["avifMaterialReuseHits"] = stats.materialReuseHits;
        metrics["avifPayloadDedupHits"] = stats.payloadDedupHits;
        metrics["avifDedupSavedBytes"] = double(stats.dedupSavedBytes);
        metrics["avifMetadataBytes"] = double(stats.metadataBytes);
        metrics["avifEncodingMs"] = stats.encodingMs;
        metrics["avifMuxingMs"] = stats.muxingMs;
        metrics["avifDedupMs"] = stats.dedupMs;
    }
    catch (...)
    {
    }
}

void RuntimeContext::planOutput(const detail::OutputPlan &plan, const std::string &requestedPath) noexcept
{
    try
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_snapshot.outputPlan = plan;
        }
        const auto dimensions = std::to_string(plan.originalWidth) + "x" + std::to_string(plan.originalHeight) +
                                " -> " + std::to_string(plan.width) + "x" + std::to_string(plan.height);
        if (plan.formatChanged)
        {
            emit("warning", "output_format_changed",
                 "Inferred " + plan.requestedFormat + " exceeds its dimension limit; using PNG at full size: " +
                     dimensions, "format", plan.path);
        }
        if (plan.scaled)
        {
            emit("warning", "output_scaled",
                 "Explicit " + plan.format + " requires smaller output tiles: " + dimensions + "; tile " +
                     std::to_string(plan.originalTileWidth) + "x" + std::to_string(plan.originalTileHeight) + " -> " +
                     std::to_string(plan.tileWidth) + "x" + std::to_string(plan.tileHeight) +
                     ". Integer rounding can change aspect ratio; choose PNG/TIFF for full size.",
                 "format", plan.path);
        }
        auto info = [&](const std::string &code, const std::string &message, const std::string &field)
        {
            emit("info", code, message, field, plan.path);
            if (m_console)
            {
                std::cout << "INFO: [" << code << "] " << message << std::endl;
            }
        };
        if (plan.formatSource == "fallback")
        {
            info("output_format_defaulted", "Input suffix cannot select an output format; using PNG.", "inputPath");
        }
        if (plan.formatSource == "explicit" && plan.path != requestedPath)
        {
            info("output_extension_adjusted", "Output suffix follows explicit format: " + plan.path, "outputPath");
        }
    }
    catch (...)
    {
    }
}

void RuntimeContext::resourceSample(const ResourceSample &sample) noexcept
{
    try
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_snapshot.resourceSamples.push_back(sample);
        if (m_snapshot.resourceSamples.size() > 600)
        {
            m_snapshot.resourceSamples.pop_front();
        }
        for (size_t i = 0; i < sample.values.size(); ++i)
        {
            const double value = sample.values[i];
            if (value >= 0)
            {
                auto &aggregate = m_snapshot.resources[i];
                aggregate.sum += value;
                aggregate.peak = std::max(aggregate.peak, value);
                ++aggregate.count;
            }
        }
    }
    catch (...)
    {
    }
}

void RuntimeContext::qualitySummary(const QualitySummary &summary) noexcept
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_snapshot.quality = summary;
}

void RuntimeContext::gpuDevice(const std::string &pciBus) noexcept
{
    try
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_gpuDevice = pciBus;
    }
    catch (...)
    {
    }
}

std::string RuntimeContext::gpuDevice() const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_snapshot.featureBackend.find("cuda") != std::string::npos ||
           m_snapshot.scoreBackend.find("cuda") != std::string::npos ? m_gpuDevice : std::string{};
}

void RuntimeContext::buildVisuals(BuildVisuals data) noexcept
{
    try
    {
        auto report = std::make_shared<const BuildVisuals>(std::move(data));
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_snapshot.buildVisuals = std::move(report);
    }
    catch (...)
    {
        // 展示数据失败不能改变已提交的图库结果。
    }
}

void RuntimeContext::artifact(const std::string &id, const std::string &kind, const std::string &path,
                              const std::string &mime) noexcept
{
    try
    {
        const auto canonical = std::filesystem::canonical(u8path(path));
        Artifact item{id, kind, pathToUtf8(canonical), mime};
        item.directory = std::filesystem::is_directory(canonical);
        if (!item.directory)
        {
            if (!std::filesystem::is_regular_file(canonical))
            {
                return;
            }
            item.bytes = std::filesystem::file_size(canonical);
            item.modified = std::filesystem::last_write_time(canonical);
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        auto &items = m_snapshot.artifacts;
        const auto found = std::find_if(items.begin(), items.end(),
                                        [&](const auto &old)
                                        {
                                            return old.id == id;
                                        });
        if (found == items.end())
        {
            items.push_back(std::move(item));
        }
        else
        {
            *found = std::move(item);
        }
    }
    catch (...)
    {
    }
}

RuntimeSnapshot RuntimeContext::snapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_snapshot;
}

EventPage RuntimeContext::events(uint64_t after, size_t limit) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    EventPage page;
    page.firstSequence = m_events.empty() ? m_sequence + 1 : m_events.front().sequence;
    page.dropped = m_dropped;
    page.truncated = after < page.firstSequence - 1;
    page.nextCursor = std::min(after, m_sequence);
    for (const auto &event : m_events)
    {
        if (event.sequence > after && page.events.size() < std::min<size_t>(100, limit))
        {
            page.events.push_back(event);
            page.nextCursor = event.sequence;
        }
    }
    return page;
}
void RuntimeContext::relocateArtifacts(const std::string &from, const std::string &to)
{
    const auto relocate = [&](const std::string &value)
    {
        const auto relative = u8path(value).lexically_relative(u8path(from));
        return !relative.empty() && *relative.begin() != ".." ? pathToUtf8(u8path(to) / relative) : value;
    };
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto &artifact : m_snapshot.artifacts)
    {
        artifact.path = relocate(artifact.path);
    }
    if (m_snapshot.outputPlan)
    {
        m_snapshot.outputPlan->path = relocate(m_snapshot.outputPlan->path);
    }
}

void RuntimeContext::discardArtifacts()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_snapshot.artifacts.clear();
    m_snapshot.outputPreview.reset();
}

void RuntimeContext::queueUsage(const std::string &path, std::unordered_map<int, int> usage, const std::string &hash,
                                const std::string &target)
{
    m_usageDb = path;
    m_usageHash = hash;
    m_usageTarget = target;
    m_pendingUsage = std::move(usage);
}

void RuntimeContext::commitUsage()
{
    if (m_pendingUsage.empty())
    {
        return;
    }
    Database database(m_usageDb, Database::OpenMode::Existing);
    if (!database.isOpen() || !database.recordRunUsage(m_pendingUsage, m_usageHash, m_usageTarget))
    {
        fail("usage_commit_failed", "cannot commit final library usage", "dbPath", m_usageDb);
        throw std::runtime_error("cannot commit final library usage");
    }
    m_pendingUsage.clear();
}

} // namespace mosaicraft
