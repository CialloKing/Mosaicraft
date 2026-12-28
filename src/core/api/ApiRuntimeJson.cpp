#include "core/ApiJson.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <utility>

namespace mosaicraft
{
namespace
{

int64_t toUnixSeconds(const std::chrono::system_clock::time_point& time)
{
    if (time == std::chrono::system_clock::time_point{}) return 0;
    return std::chrono::duration_cast<std::chrono::seconds>(
        time.time_since_epoch()).count();
}

} // namespace

nlohmann::json diagnosticToJson(const Diagnostic &item)
{
    if (item.code.empty())
    {
        return nullptr;
    }
    return {
        {"sequence", item.sequence}, {"timestamp", item.timestamp}, {"code", item.code},   {"severity", item.severity},
        {"stage", item.stage},       {"message", item.message},     {"field", item.field}, {"path", item.path}};
}

nlohmann::json artifactToJson(const Artifact &item)
{
    return {{"id", item.id},     {"kind", item.kind},   {"path", item.path},
            {"mime", item.mime}, {"bytes", item.bytes}, {"directory", item.directory}};
}

nlohmann::json progressToJson(const ProgressSnapshot &value)
{
    auto activities = nlohmann::json::array();
    for (const auto &item : value.activities)
    {
        nlohmann::json activity{{"id", item.id},
                                {"completed", item.completed},
                                {"total", item.total < 0 ? nlohmann::json(nullptr) : nlohmann::json(item.total)},
                                {"unit", item.unit}};
        if (item.ratePerSecond)
        {
            activity["ratePerSecond"] = *item.ratePerSecond;
        }
        if (const auto percent = item.percent())
        {
            activity["percent"] = *percent;
        }
        if (const auto remaining = item.remainingSeconds())
        {
            activity["remainingSeconds"] = *remaining;
        }
        activities.push_back(std::move(activity));
    }
    nlohmann::json progress{{"stage", value.stage},
            {"startedAt", value.startedAt},
            {"updatedAt", value.updatedAt},
            {"stageIndex", value.stageIndex},
            {"elapsedSeconds", value.elapsedSeconds},
            {"activities", activities}};
    if (const auto percent = value.stagePercent())
    {
        progress["stagePercent"] = *percent;
    }
    return progress;
}

nlohmann::json avifPlanToJson(const AvifGridPlan &plan)
{
    return {{"grid", plan.grid}, {"columns", plan.columns}, {"rows", plan.rows},
            {"tileCount", plan.count()}, {"tileWidth", plan.tile.width}, {"tileHeight", plan.tile.height},
            {"chroma", plan.chroma}, {"workers", plan.workers}, {"threadsPerWorker", plan.threads},
            {"codecBytes", plan.bytes}, {"materialAligned", plan.materialAligned},
            {"singleMaterialGrid", plan.singleMaterialGrid}, {"materialReuseEnabled", plan.materialReuseEnabled},
            {"payloadDedupEnabled", plan.payloadDedupEnabled}, {"materialsPerBlockX", plan.materialsPerBlockX},
            {"materialsPerBlockY", plan.materialsPerBlockY}, {"avifGridPolicyUsed", plan.policyUsed},
            {"avifGridFallbackReason", plan.fallbackReason}};
}

nlohmann::json runtimeSnapshotToJson(const RuntimeSnapshot &value)
{
    auto warnings = nlohmann::json::array();
    for (const auto &entry : value.warnings)
    {
        warnings.push_back({{"code", entry.first},
                            {"count", entry.second.count},
                            {"message", entry.second.message},
                            {"paths", entry.second.paths}});
    }
    auto artifacts = nlohmann::json::array();
    for (const auto &item : value.artifacts)
    {
        artifacts.push_back(artifactToJson(item));
    }
    nlohmann::json result = {{"diagnostic", diagnosticToJson(value.diagnostic)},
            {"warningCount", value.warningCount},
            {"warnings", warnings},
            {"artifacts", artifacts},
            {"progress", progressToJson(value.progress)},
            {"runtime",
             {{"featureBackend", value.featureBackend},
              {"scoreBackend", value.scoreBackend},
              {"device", value.computeDevice},
              {"scoreMode", value.scoreMode},
              {"kernelVersion", value.kernelVersion},
              {"fallbackReason", value.fallbackReason},
              {"format", value.format},
              {"width", value.width},
              {"height", value.height},
              {"matched", value.matched},
              {"failed", value.failed},
               {"metrics", value.metrics}}}};
    if (value.avifPlan)
    {
        result["runtime"]["avif"] = avifPlanToJson(*value.avifPlan);
    }
    if (value.outputPlan)
    {
        const auto &plan = *value.outputPlan;
        result["runtime"]["outputPlan"] = {
            {"formatSource", plan.formatSource}, {"requestedFormat", plan.requestedFormat},
            {"originalWidth", plan.originalWidth}, {"originalHeight", plan.originalHeight},
            {"originalTileWidth", plan.originalTileWidth}, {"originalTileHeight", plan.originalTileHeight},
            {"format", plan.format}, {"path", plan.path}, {"width", plan.width}, {"height", plan.height},
            {"tileWidth", plan.tileWidth}, {"tileHeight", plan.tileHeight},
            {"scaled", plan.scaled}, {"formatChanged", plan.formatChanged}};
    }
    if (value.buildVisuals)
    {
        const auto &build = *value.buildVisuals;
        auto &report = result["runtime"]["build"];
        report = {{"scanned", build.scanned}, {"normalized", build.normalized},
                  {"duplicates", build.duplicates}, {"inserted", build.inserted}};
        if (build.hasColors)
        {
            report["before"] = colorDistributionToJson(build.before);
            report["after"] = colorDistributionToJson(build.after);
        }
    }
    if (!value.resourceSamples.empty())
    {
        auto samples = nlohmann::json::array();
        nlohmann::json summary = nlohmann::json::object();
        for (const auto &sample : value.resourceSamples)
        {
            nlohmann::json row{{"elapsedMs", sample.elapsedMs}};
            for (size_t i = 0; i < resourceNames.size(); ++i)
            {
                row[resourceNames[i]] = sample.values[i] >= 0 ? nlohmann::json(sample.values[i]) : nlohmann::json(nullptr);
            }
            samples.push_back(std::move(row));
        }
        for (size_t i = 0; i < resourceNames.size(); ++i)
        {
            const auto &stat = value.resources[i];
            if (stat.count)
            {
                summary[resourceNames[i]] = {{"peak", stat.peak}, {"mean", stat.sum / stat.count}};
            }
        }
        result["runtime"]["resources"] = {{"samples", std::move(samples)}, {"summary", std::move(summary)}};
    }
    if (value.quality)
    {
        const auto &quality = *value.quality;
        result["runtime"]["quality"] = {{"scored", quality.scored}, {"mean", quality.mean}, {"median", quality.median},
                                        {"p90", quality.p90}, {"p99", quality.p99}};
    }
    return result;
}

nlohmann::json eventPageToJson(const EventPage &page)
{
    auto items = nlohmann::json::array();
    for (const auto &item : page.events)
    {
        items.push_back(diagnosticToJson(item));
    }
    return {{"ok", true},
            {"events", items},
            {"firstSequence", page.firstSequence},
            {"nextCursor", page.nextCursor},
            {"dropped", page.dropped},
            {"truncated", page.truncated}};
}

nlohmann::json serviceResultToJson(const ServiceResult &result)
{
    auto body = runtimeSnapshotToJson(result.runtime);
    body["ok"] = result.ok;
    body["exitCode"] = result.exitCode;
    body["message"] = result.message;
    if (!result.ok && result.runtime.diagnostic.code.empty())
    {
        Diagnostic diagnostic;
        diagnostic.code = "operation_failed";
        diagnostic.severity = "error";
        diagnostic.message = result.message;
        body["diagnostic"] = diagnosticToJson(diagnostic);
    }
    return body;
}

nlohmann::json jobSnapshotToJson(const JobSnapshot &job, bool detail)
{
    auto body = serviceResultToJson(job.result);
    if (job.state != JobState::Failed)
    {
        // 排队、运行和取消不是业务失败；默认 ServiceResult 不能制造终止诊断。
        body["diagnostic"] = diagnosticToJson(job.result.runtime.diagnostic);
    }
    body.update({{"id", job.id},
                 {"type", job.type},
                 {"state", jobStateName(job.state)},
                 {"inputPath", job.inputPath},
                 {"outputPath", job.outputPath},
                 {"createdAt", toUnixSeconds(job.createdAt)},
                 {"startedAt", toUnixSeconds(job.startedAt)},
                 {"finishedAt", toUnixSeconds(job.finishedAt)},
                 {"canCancel", job.state == JobState::Queued || (job.state == JobState::Running &&
                     job.result.runtime.progress.stage == "encoding_output" &&
                     std::any_of(job.result.runtime.progress.activities.begin(), job.result.runtime.progress.activities.end(),
                         [](const auto &item) { return item.id == "avif_tiles"; }))}});
    if (job.state == JobState::Queued || job.state == JobState::Running)
    {
        const auto started = job.state == JobState::Running ? job.startedAt : job.createdAt;
        if (started != std::chrono::system_clock::time_point{})
        {
            const auto elapsed = std::chrono::duration<double>(std::chrono::system_clock::now() - started).count();
            body["jobElapsedSeconds"] = std::max(0.0, elapsed);
        }
    }
    if (detail && !job.requestJson.empty())
    {
        body["request"] = nlohmann::json::parse(job.requestJson);
    }
    if (detail && job.payload && !job.payload->is_null())
    {
        body.update(*job.payload);
    }
    if (!detail)
    {
        body.erase("runtime");
        body.erase("artifacts");
        body.erase("warnings");
    }
    return body;
}
} // namespace mosaicraft
