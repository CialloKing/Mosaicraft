#include "ApiHandlers.h"
#include "ApiJson.h"
#include "ApiOperations.h"
#include "ApiResponses.h"
#include "core/normalize/BatchProcessor.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/library/LibraryVisuals.h"
#include "core/image/ImageFile.h"
#include "core/runtime/platform/UnicodeIO.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <climits>
#include <filesystem>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace mosaicraft
{
namespace api_detail
{
ApiResponse mosaicPlanResponse(const std::string &body)
{
    MosaicRequest request;
    RequestError error;
    if (!parseMosaicRequestJson(body, request, error))
    {
        return resultResponse(400, ServiceResult::failure(1, error.message, "invalid_argument", error.field));
    }
    MosaicPlan plan;
    const auto result = planMosaic(std::move(request), plan);
    if (!result.ok)
    {
        return resultResponse(400, result);
    }
    const auto &output = plan.output;
    const auto avif = plan.avif ? avifPlanToJson(*plan.avif) : nlohmann::json(nullptr);
    return {200, apiOkJson("plan",
        {{"sourceWidth", plan.sourceWidth}, {"sourceHeight", plan.sourceHeight}, {"sourceFormat", plan.sourceFormat},
         {"workingWidth", plan.target.width}, {"workingHeight", plan.target.height},
         {"columns", output.tilesX}, {"rows", output.tilesY}, {"tileCount", uint64_t(output.tilesX) * output.tilesY},
         {"tileWidth", output.tileWidth}, {"tileHeight", output.tileHeight}, {"width", output.width}, {"height", output.height},
         {"format", output.format}, {"requestedFormat", output.requestedFormat}, {"path", output.path},
         {"mode", plan.mode}, {"writeMode", plan.writeMode}, {"files", plan.files}, {"rawBytes", plan.rawBytes},
         {"matchingRam", byteRangeJson(plan.matchingRam)}, {"writingRam", byteRangeJson(plan.writingRam)},
         {"matchingVram", plan.matchingVram ? byteRangeJson(*plan.matchingVram) : nlohmann::json(nullptr)},
         {"fileBytes", plan.fileBytes.high ? byteRangeJson(plan.fileBytes) : nlohmann::json(nullptr)},
         {"avif", avif}, {"warnings", plan.warnings}})};
}

ServiceResult mosaicCoverageResult(const MosaicRequest &request, nlohmann::json &data, RuntimeContext *runtime)
{
    // 同一服务只计算一张覆盖图，快速切换表单不会重复占用工作图内存。
    static std::mutex mutex;
    const std::unique_lock<std::mutex> lock(mutex, std::try_to_lock);
    if (!lock.owns_lock())
    {
        return ServiceResult::failure(1, "another coverage check is running", "library_busy");
    }
    MosaicCoverage coverage;
    auto result = measureMosaicCoverage(request, coverage, runtime);
    if (!result.ok)
    {
        return result;
    }
    data =
        {{"target", colorDistributionToJson(coverage.target)}, {"library", colorDistributionToJson(coverage.library)},
         {"columns", coverage.columns}, {"rows", coverage.rows}, {"mapColumns", coverage.mapColumns},
         {"mapRows", coverage.mapRows}, {"minimumCandidates", coverage.minimumCandidates},
         {"noCandidates", coverage.noCandidates}, {"fewCandidates", coverage.fewCandidates},
         {"threshold", coverage.threshold}, {"lRange", request.config.lRange}};
    return result;
}

ApiResponse mosaicCoverageResponse(const std::string &body, JobManager *jobs)
{
    MosaicRequest request;
    RequestError error;
    if (!parseMosaicRequestJson(body, request, error))
    {
        return resultResponse(400, ServiceResult::failure(1, error.message, "invalid_argument", error.field));
    }
    if (jobs)
    {
        const auto path = request.inputPath;
        const auto id = jobs->submitResultJob("mosaic-coverage", path,
            [request = std::move(request)](RuntimeContext &runtime, nlohmann::json &data)
            {
                return mosaicCoverageResult(request, data["coverage"], &runtime);
            });
        JobSnapshot snapshot;
        jobs->getJob(id, snapshot);
        return {202, apiJobJson(snapshot)};
    }
    nlohmann::json data;
    const auto result = mosaicCoverageResult(request, data, nullptr);
    return result.ok ? ApiResponse{200, apiOkJson("coverage", std::move(data))} : resultResponse(400, result);
}

ApiResponse browseLocalPaths(const std::string &body)
{
    const auto payload = nlohmann::json::parse(body, nullptr, false);
    if (!payload.is_object() || !payload.contains("kind") || !payload["kind"].is_string() ||
        (payload["kind"] != "image" && payload["kind"] != "directory") ||
        (payload.contains("path") && !payload["path"].is_string()) ||
        (payload.contains("offset") && !payload["offset"].is_number_unsigned()))
    {
        return badRequest("Expected a path, an image or directory kind, and an optional nonnegative offset.");
    }
    const auto path = payload.value("path", std::string());
    if (path.find('\0') != std::string::npos)
    {
        return badRequest("Invalid directory path.");
    }
    const bool images = payload["kind"] == "image";
    std::error_code error;
    auto directory = path.empty() ? std::filesystem::current_path(error)
                                  : std::filesystem::weakly_canonical(u8path(path), error);
    if (error)
    {
        return badRequest("Cannot resolve the directory.");
    }
    if (images && std::filesystem::is_regular_file(directory, error))
    {
        directory = directory.parent_path();
    }
    // Keep the full directory ordering stable between pages and only serialize the requested page.
    struct Entry
    {
        std::filesystem::path path;
        bool directory;
    };
    std::vector<Entry> entries;
    std::filesystem::directory_iterator it(directory, error), end;
    for (; !error && it != end; it.increment(error))
    {
        std::error_code statusError;
        const auto status = it->status(statusError);
        const bool folder = std::filesystem::is_directory(status);
        if (!folder)
        {
            if (!images || !std::filesystem::is_regular_file(status))
            {
                continue;
            }
            auto extension = pathToUtf8(it->path().extension());
            std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c)
            {
                return static_cast<char>(std::tolower(c));
            });
            const auto &supported = BatchProcessor::supportedExtensions();
            if (std::find(supported.begin(), supported.end(), extension) == supported.end())
            {
                continue;
            }
        }
        entries.push_back(
        {it->path().filename(), folder});
    }
    if (error)
    {
        return badRequest("Cannot read the directory.");
    }
    std::sort(entries.begin(), entries.end(), [](const Entry &left, const Entry &right)
    {
        if (left.directory != right.directory)
        {
            return left.directory;
        }
        return left.path < right.path;
    });
    const auto offset = static_cast<std::size_t>(std::min<uint64_t>(entries.size(), payload.value("offset", uint64_t(0))));
    const auto last = offset + std::min<std::size_t>(100, entries.size() - offset);
    auto page = nlohmann::json::array();
    for (auto index = offset; index < last; ++index)
    {
        const auto &entry = entries[index];
        page.push_back(
        {{"name", pathToUtf8(entry.path)}, {"path", pathToUtf8(directory / entry.path)}, {"directory", entry.directory}});
    }
    auto roots = nlohmann::json::array();
#ifdef _WIN32
    const auto drives = GetLogicalDrives();
    for (unsigned index = 0; index < 26; ++index)
    {
        if (drives & (1UL << index))
        {
            roots.push_back(std::string(1, static_cast<char>('A' + index)) + ":\\");
        }
    }
#endif
    const auto parent = directory.parent_path();
    return
    {200, apiOkJson("paths",
        {{"directory", pathToUtf8(directory)}, {"parent", parent == directory ? "" : pathToUtf8(parent)},
         {"roots", roots}, {"entries", page}, {"offset", offset}, {"more", last < entries.size()}})};
}
} // namespace api_detail

using namespace api_detail;

ApiResponse apiMosaic(const std::string& body, JobManager& jobs)
{
    MosaicRequest request;
    RequestError error;
    if (!parseMosaicRequestJson(body, request, error))
    {
        return badRequest(error);
    }

    try
    {
        const auto result = MosaicService().run(request);
        return resultResponse(result.ok ? 200 : (result.exitCode == 3 ? 500 : 400), result);
    }
    catch (const std::exception& e)
    {
        return internalError(e.what());
    }
    catch (...)
    {
        return internalError("internal error");
    }
}

ApiResponse apiSubmitMosaicJob(const std::string& body, JobManager& jobs, bool sampleSize)
{
    MosaicRequest request;
    RequestError error;
    auto payload = nlohmann::json::parse(body, nullptr, false);
    std::string previewId;
    nlohmann::json edits;
    const bool hasEdits = payload.is_object() && payload.contains("previewEdits");
    if (hasEdits)
    {
        edits = std::move(payload["previewEdits"]);
        payload.erase("previewEdits");
    }
    if (payload.is_object() && payload.contains("previewId"))
    {
        if (!payload["previewId"].is_string() || payload["previewId"].get_ref<const std::string &>().empty())
        {
            return badRequest("previewId must be a non-empty string");
        }
        previewId = payload["previewId"].get<std::string>();
        payload.erase("previewId");
    }
    if ((hasEdits || sampleSize) && previewId.empty())
    {
        return badRequest(sampleSize ? "size sampling requires previewId" : "previewEdits requires previewId");
    }
    if (!parseMosaicRequestJson(previewId.empty() ? body : payload.dump(), request, error))
    {
        return badRequest(error);
    }

    try
    {
        PreviewSnapshot preview;
        if (!previewId.empty() &&
            (!jobs.getPreview(previewId, preview) || !preview.selection ||
             !MosaicEngine::selectionCurrent(request.inputPath, resolveDbPathForService(request.dbPath),
                                             request.config, *preview.selection)))
        {
            return previewConflict("preview expired or target, library, or matching parameters changed");
        }
        if (hasEdits)
        {
            if (auto error = applyPreviewEdits(edits, preview.selection))
            {
                return std::move(*error);
            }
        }
        if (sampleSize)
        {
            const auto id = jobs.submitPreview(std::move(request), 0, std::move(preview.selection));
            return {202, apiOkJson("preview", {{"id", id}, {"state", "queued"}})};
        }
        const std::string jobId = jobs.submitMosaic(std::move(request), std::move(preview.selection));
        JobSnapshot snapshot;
        jobs.getJob(jobId, snapshot);
        return {202, apiJobJson(snapshot)};
    } catch (const std::exception& e) {
        return internalError(e.what());
    } catch (...) {
        return internalError("internal error");
    }
}

ApiResponse apiSubmitBuildJob(const std::string& body, JobManager& jobs)
{
    BuildRequest request;
    RequestError error;
    if (!parseBuildRequestJson(body, request, error)) return badRequest(error);

    try {
        const std::string jobId = jobs.submitBuild(request);
        JobSnapshot snapshot;
        jobs.getJob(jobId, snapshot);
        return {202, apiJobJson(snapshot)};
    } catch (const std::exception& e) {
        return internalError(e.what());
    } catch (...) {
        return internalError("internal error");
    }
}

ApiResponse apiListJobs(const JobManager& jobs)
{
    auto body = apiJobsJson(jobs.listJobs());
    body["sessionId"] = jobs.sessionId();
    return {200, body};
}

ApiResponse apiClearFinishedJobs(JobManager& jobs)
{
    return {200, apiRemovedJobsJson(jobs.clearFinishedJobs())};
}

ApiResponse apiGetJob(const std::string& id, const JobManager& jobs)
{
    JobSnapshot snapshot;
    if (!jobs.getJob(id, snapshot)) {
        return {404, apiErrorJson("job not found")};
    }
    auto body = apiJobJson(snapshot);
    body["sessionId"] = jobs.sessionId();
    return {200, body};
}

ApiResponse apiGetJobEvents(const ApiRequest &request, const JobManager &jobs)
{
    uint64_t after = 0, limit = 100;
    for (auto item : {std::pair<const char *, uint64_t *>("after", &after), {"limit", &limit}})
    {
        const auto found = request.query.find(item.first);
        if (found == request.query.end())
        {
            continue;
        }
        const auto &text = found->second;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), *item.second);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
            (item.first == std::string("limit") && limit == 0))
        {
            RequestError error;
            error.field = item.first;
            error.message = error.field + " must be a valid nonnegative integer (limit >=1)";
            return badRequest(error);
        }
    }
    EventPage page;
    if (!jobs.getEvents(request.id, after, static_cast<size_t>(std::min<uint64_t>(limit, 100)), page))
    {
        return {404, apiErrorJson("job not found")};
    }
    auto body = eventPageToJson(page);
    body["sessionId"] = jobs.sessionId();
    return {200, body};
}

ApiResponse apiGetJobArtifact(const ApiRequest &request, const JobManager &jobs)
{
    JobSnapshot job;
    if (!jobs.getJob(request.id, job))
    {
        return {404, apiErrorJson("job not found")};
    }
    for (const auto &item : job.result.runtime.artifacts)
    {
        if (item.id != request.artifactId || item.directory)
        {
            continue;
        }
        if (item.kind == "project-entry" || item.kind == "project-manifest")
        {
            return {409,
                    apiErrorJson("pack the complete project before downloading; the HTML entry alone is incomplete")};
        }
        try
        {
            const auto path = std::filesystem::u8path(item.path);
            if (!std::filesystem::exists(path))
            {
                return {404, apiErrorJson("artifact no longer exists")};
            }
            if (std::filesystem::canonical(path).u8string() != item.path || !std::filesystem::is_regular_file(path) ||
                std::filesystem::file_size(path) != item.bytes ||
                std::filesystem::last_write_time(path) != item.modified)
            {
                auto response = apiErrorJson("artifact was changed after this job completed");
                response["diagnostic"] = {{"code", "artifact_changed"}, {"message", response["message"]}};
                return {409, response};
            }
            return {200, apiOkJson("artifact", artifactToJson(item)), item};
        }
        catch (const std::filesystem::filesystem_error &error)
        {
            return {500, apiErrorJson(error.what())};
        }
    }
    return {404, apiErrorJson("artifact is not registered or is a directory")};
}

ApiResponse apiCancelJob(const std::string& id, JobManager& jobs)
{
    JobSnapshot snapshot;
    if (jobs.cancelJob(id, snapshot)) {
        return {200, apiJobJson(snapshot)};
    }
    if (snapshot.id.empty()) {
        return {404, apiErrorJson("job not found")};
    }
    return {409, apiJobErrorJson("job cannot be canceled at its current stage", snapshot)};
}
} // namespace mosaicraft
