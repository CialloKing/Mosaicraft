#include "core/ApiHandlers.h"
#include "core/ApiJson.h"
#include "ApiOperations.h"
#include "ApiResponses.h"
#include "core/HistoryStore.h"

#include <algorithm>
#include <filesystem>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <utility>

// Unicode I/O includes the Windows spooler macro after ApiMetadata.h.
#ifdef GetJob
#undef GetJob
#endif

namespace mosaicraft
{
using namespace api_detail;

namespace
{
bool hasBool(const nlohmann::json& body, const char* key)
{
    return body.contains(key) && body[key].is_boolean();
}

bool hasInteger(const nlohmann::json& body, const char* key)
{
    return body.contains(key) && body[key].is_number_integer();
}

bool matchesErrorShape(const nlohmann::json& body,
                       const std::string& shape,
                       const std::string& responseKey)
{
    if (!hasBool(body, "ok") || body["ok"].get<bool>()) return false;
    if (!hasString(body, "message")) return false;

    if (shape == "apiError") {
        return true;
    }
    if (shape == "serviceResult") {
        return hasInteger(body, "exitCode");
    }
    if (shape == "jobError") {
        return body.contains("job");
    }
    if (shape == "payloadResult") {
        return hasInteger(body, "exitCode") &&
               !responseKey.empty() &&
               body.contains(responseKey);
    }
    return false;
}

std::string statusText(int status)
{
    std::ostringstream oss;
    oss << status;
    return oss.str();
}
} // namespace

ApiRequest apiOperationRequest(ApiOperation operation, ApiRequestContext context)
{
    ApiRequest request;
    request.operation = operation;
    request.query = std::move(context.query);
    request.body = std::move(context.body);
    request.id = std::move(context.id);
    request.artifactId = std::move(context.artifactId);
    request.entryName = context.entryName;
    return request;
}

ApiRequest apiEndpointRequest(const ApiEndpointMetadata& endpoint, ApiRequestContext context)
{
    return apiOperationRequest(endpoint.operation, std::move(context));
}

ApiRequest apiRequest(ApiOperation operation)
{
    return apiOperationRequest(operation);
}

ApiRequest apiBodyRequest(ApiOperation operation, std::string body)
{
    ApiRequestContext context;
    context.body = std::move(body);
    return apiOperationRequest(operation, std::move(context));
}

ApiRequest apiQueryRequest(ApiOperation operation, ApiQueryParams query, std::string body)
{
    ApiRequestContext context;
    context.query = std::move(query);
    context.body = std::move(body);
    return apiOperationRequest(operation, std::move(context));
}

ApiRequest apiJobRequest(ApiOperation operation, std::string id)
{
    ApiRequestContext context;
    context.id = std::move(id);
    return apiOperationRequest(operation, std::move(context));
}

ApiRequest apiInfoRequest(const char* entryName)
{
    ApiRequestContext context;
    context.entryName = entryName;
    return apiOperationRequest(ApiOperation::Info, std::move(context));
}

std::vector<std::string> apiQueryKeyList(ApiOperation operation)
{
    static const auto endpoints = apiEndpointMetadata();
    for (const auto& endpoint : endpoints) {
        if (endpoint.operation == operation) {
            return endpoint.queryKeys;
        }
    }
    return {};
}

std::vector<const char*> apiQueryKeys(ApiOperation operation)
{
    static const auto endpoints = apiEndpointMetadata();
    std::vector<const char*> keys;
    for (const auto& endpoint : endpoints) {
        if (endpoint.operation != operation) continue;
        keys.reserve(endpoint.queryKeys.size());
        for (const auto& key : endpoint.queryKeys) keys.push_back(key.c_str());
        break;
    }
    return keys;
}

std::vector<std::string> apiAcceptedQueryKeyList(ApiOperation operation)
{
    static const auto endpoints = apiEndpointMetadata();
    for (const auto& endpoint : endpoints) {
        if (endpoint.operation == operation) return endpoint.acceptedQueryKeys;
    }
    return {};
}

ApiResponse handleApiRequest(const ApiRequest& request, JobManager& jobs)
{
    switch (request.operation)
    {
    case ApiOperation::Endpoints:
        return apiEndpoints();
    case ApiOperation::Info: {
        auto response = apiInfo(request.entryName);
        std::error_code error;
        const auto directory = std::filesystem::current_path(error);
        response.body["info"]["runtime"] = {{"sessionId", jobs.sessionId()},
                                            {"workingDirectory", error ? "" : directory.u8string()},
                                            {"finishedJobLimit", 50}};
        return response;
    }
    case ApiOperation::Ping:
        return apiPing();
    case ApiOperation::BrowseLocalPaths:
        return browseLocalPaths(request.body);
    case ApiOperation::Mosaic:
        return apiMosaic(request.body, jobs);
    case ApiOperation::PlanMosaic:
        return mosaicPlanResponse(request.body);
    case ApiOperation::MosaicCoverage:
        return mosaicCoverageResponse(request.body);
    case ApiOperation::SubmitMosaicCoverage:
        return mosaicCoverageResponse(request.body, &jobs);
    case ApiOperation::OpenCatalog:
        return openCatalog(request.body);
    case ApiOperation::GetCatalog:
    case ApiOperation::GetCatalogImage:
        return readCatalog(request);
    case ApiOperation::SubmitMosaicSample:
        return apiSubmitMosaicJob(request.body, jobs, true);
    case ApiOperation::SubmitPreview:
        return submitPreview(request.body, jobs);
    case ApiOperation::GetPreview:
        return getPreview(request.id, jobs);
    case ApiOperation::PreviewQuality:
        return previewQuality(request.body, jobs);
    case ApiOperation::PinComparison:
        return pinComparison(request.body, jobs);
    case ApiOperation::SubmitComparison:
        return submitComparison(request.body, jobs);
    case ApiOperation::ClosePreview:
        return jobs.closePreview(request.id) ? ApiResponse{200, apiOkJson()} : previewNotFound();
    case ApiOperation::GetPreviewImage:
        return previewImage(request, jobs);
    case ApiOperation::GetPreviewRecommendations:
        return previewRecommendations(request, jobs);
    case ApiOperation::BrowsePreviewLibrary:
        return browsePreviewLibrary(request, jobs);
    case ApiOperation::SubmitMosaicJob:
        return apiSubmitMosaicJob(request.body, jobs);
    case ApiOperation::ProjectInfo:
    case ApiOperation::SubmitRenderJob:
    case ApiOperation::SubmitProjectCheckJob:
    case ApiOperation::SubmitProjectPackJob:
    {
        ProjectRequest project;
        RequestError error;
        if (!parseProjectRequestJson(request.body, request.operation, project, error))
        {
            return badRequest(error);
        }
        try
        {
            if (request.operation == ApiOperation::ProjectInfo)
            {
                return {200, apiOkJson("project", ProjectService().info(project.projectPath))};
            }
            const auto type = request.operation == ApiOperation::SubmitRenderJob         ? "render"
                              : request.operation == ApiOperation::SubmitProjectCheckJob ? "project-check"
                                                                                         : "project-pack";
            const auto id = jobs.submitProject(type, std::move(project));
            JobSnapshot snapshot;
            jobs.getJob(id, snapshot);
            return {202, apiJobJson(snapshot)};
        }
        catch (const std::exception &exception)
        {
            return badRequest(exception.what());
        }
    }
    case ApiOperation::SubmitBuildJob:
        return apiSubmitBuildJob(request.body, jobs);
    case ApiOperation::ListJobs:
        return apiListJobs(jobs);
    case ApiOperation::ClearFinishedJobs:
        return apiClearFinishedJobs(jobs);
    case ApiOperation::ListHistory:
    {
        nlohmann::json records;
        if (!jobs.history() || !jobs.history()->list(records))
        {
            return internalError("local history is unavailable");
        }
        return {200, apiOkJson("history", std::move(records))};
    }
    case ApiOperation::ClearHistory:
    {
        int removed = 0;
        if (!jobs.history() || !jobs.history()->clear(removed))
        {
            return internalError("local history is unavailable");
        }
        return {200, apiOkJson("removed", removed)};
    }
    case ApiOperation::GetJobEvents:
        return apiGetJobEvents(request, jobs);
    case ApiOperation::GetJobArtifact:
        return apiGetJobArtifact(request, jobs);
    case ApiOperation::GetJob:
        return apiGetJob(request.id, jobs);
    case ApiOperation::CancelJob:
        return apiCancelJob(request.id, jobs);
    case ApiOperation::SubmitDatabaseJob:
        return submitDatabaseJob(request.body, jobs);
    case ApiOperation::DatabaseStats:
        return apiDatabaseStats(request.query, request.body);
    case ApiOperation::DatabaseHealth:
        return apiDatabaseHealth(request.query, request.body);
    case ApiOperation::DatabaseUsage:
        return apiDatabaseUsage(request.query, request.body);
    case ApiOperation::DatabaseUsageExport:
        return apiDatabaseUsageExport(request.query, request.body);
    case ApiOperation::DatabasePurge:
        return apiDatabasePurge(request.query, request.body);
    case ApiOperation::Inspect:
        return apiInspect(request.query, request.body);
    }
    return internalError("unknown API operation");
}

std::vector<std::string> validateApiResponseContract(const ApiEndpointMetadata& endpoint,
                                                      const ApiResponse& response)
{
    std::vector<std::string> errors;
    const std::string operationName = apiOperationName(endpoint.operation);

    if (!response.body.is_object()) {
        errors.push_back("API response body is not an object: " + operationName);
        return errors;
    }
    if (!hasBool(response.body, "ok")) {
        errors.push_back("API response body missing boolean ok: " + operationName);
        return errors;
    }

    const bool ok = response.body["ok"].get<bool>();
    if (response.status >= 200 && response.status <= 299) {
        if (response.status != endpoint.successStatus) {
            errors.push_back("API response success status does not match metadata: " +
                             operationName + " " + statusText(response.status));
        }
        if (!ok) {
            errors.push_back("API success response has ok=false: " + operationName);
        }
        if (!endpoint.responseKey.empty() && !response.body.contains(endpoint.responseKey)) {
            errors.push_back("API success response missing responseKey: " +
                             operationName + " " + endpoint.responseKey);
        }
        return errors;
    }

    if (response.status < 400 || response.status > 599) {
        errors.push_back("API response status is neither success nor error: " +
                         operationName + " " + statusText(response.status));
        return errors;
    }
    if (ok) {
        errors.push_back("API error response has ok=true: " + operationName);
    }

    bool statusDeclared = false;
    bool shapeMatched = false;
    for (const auto& item : endpoint.errorResponses) {
        if (item.status != response.status) continue;
        statusDeclared = true;
        if (matchesErrorShape(response.body, item.shape, item.responseKey)) {
            shapeMatched = true;
            break;
        }
    }
    if (!statusDeclared) {
        errors.push_back("API error status is not declared in metadata: " +
                         operationName + " " + statusText(response.status));
    } else if (!shapeMatched) {
        errors.push_back("API error response shape does not match metadata: " +
                         operationName + " " + statusText(response.status));
    }

    return errors;
}

ApiResponse apiEndpoints()
{
    return {200, apiEndpointsResponseJson()};
}

ApiResponse apiInfo(const char* entryName)
{
    return {200, apiInfoResponseJson(entryName)};
}

ApiResponse apiPing()
{
    return {200, apiOkJson("message", "pong")};
}
} // namespace mosaicraft
