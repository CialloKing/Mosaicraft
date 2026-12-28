#include "core/ApiJson.h"
#include "compute/ComputeBackend.h"
#include "core/CliOptions.h"
#include "core/Version.h"

#include <algorithm>
#include <utility>

namespace mosaicraft
{
nlohmann::json apiEndpointToJson(const ApiEndpointMetadata& endpoint)
{
    nlohmann::json fields = nlohmann::json::array();
    for (const auto& field : endpoint.requestFields) fields.push_back(field);
    nlohmann::json requiredFields = nlohmann::json::array();
    for (const auto& field : endpoint.requiredFields) requiredFields.push_back(field);
    nlohmann::json errorResponses = nlohmann::json::array();
    for (const auto& item : endpoint.errorResponses) {
        errorResponses.push_back({
            {"status", item.status},
            {"shape", item.shape},
            {"responseKey", item.responseKey}
        });
    }
    return {{"operation", apiOperationName(endpoint.operation)},
            {"requestShape", apiRequestShapeName(endpoint.requestShape)},
            {"method", endpoint.method},
            {"methods", endpoint.methods},
            {"path", endpoint.path},
            {"httpPattern", endpoint.httpPattern},
            {"description", endpoint.description},
            {"category", endpoint.category},
            {"requestFields", fields},
            {"requiredFields", requiredFields},
            {"queryKeys", endpoint.queryKeys},
            {"acceptedQueryKeys", endpoint.acceptedQueryKeys},
            {"successStatus", endpoint.successStatus},
            {"responseKey", endpoint.responseKey},
            {"errorStatuses", endpoint.errorStatuses},
            {"errorShapes", endpoint.errorShapes},
            {"errorResponseKeys", endpoint.errorResponseKeys},
            {"responseFormat", endpoint.operation == ApiOperation::GetJobArtifact ? "file" : "json"},
            {"errorResponses", errorResponses},
            {"sideEffects", endpoint.sideEffects},
            {"longRunning", endpoint.longRunning},
            {"enabled", endpoint.enabled}};
}

nlohmann::json apiEndpointsToJson()
{
    nlohmann::json endpoints = nlohmann::json::array();
    for (const auto& endpoint : apiEndpointMetadata()) {
        endpoints.push_back(apiEndpointToJson(endpoint));
    }
    return endpoints;
}

nlohmann::json computeDevicesToJson()
{
    auto result = nlohmann::json::array();
    for (const auto &device : compute::devices())
    {
        result.push_back({{"id", device.id}, {"name", device.name}, {"backend", backendName(device.backend)},
            {"available", device.available}, {"integrated", device.integrated}, {"validated", device.validated},
            {"reason", device.reason}, {"maxBufferBytes", device.maxBufferBytes}});
    }
    return result;
}

nlohmann::json apiInfoToJson(const char* entryName)
{
    const auto endpoints = apiEndpointMetadata();
    const auto metadataErrors = validateApiEndpointMetadata(endpoints);
    int enabledCount = 0;
    for (const auto& endpoint : endpoints) {
        if (endpoint.enabled) ++enabledCount;
    }
    nlohmann::json entryPoints = nlohmann::json::array();
    for (const auto& entryPoint : apiEntryPointMetadata()) {
        entryPoints.push_back({
            {"name", entryPoint.name},
            {"executable", entryPoint.executable},
            {"role", entryPoint.role}
        });
    }

    return {{"name", "Mosaicraft"},
            {"version", kVersion},
            {"entry", entryName},
            {"entryPoints", entryPoints},
            {"versions",
             {{"library", kLibraryVersion},
              {"feature", kFeatureVersion},
              {"ann", kAnnVersion},
              {"colorOrder", kColorOrderVersion},
              {"journal", kJournalVersion},
              {"studySchema", kStudySchemaVersion},
              {"checkpointPaths", kCheckpointPathsVersion}}},
            {"api",
             {{"structured", true},
              {"contractVersion", apiContractVersion()},
              {"contractMajorVersion", apiContractMajorVersion()},
              {"compatibility", apiCompatibilityLevel()},
              {"stable", apiContractStable()},
              {"endpointCount", static_cast<int>(endpoints.size())},
              {"enabledEndpointCount", enabledCount},
              {"metadataValid", metadataErrors.empty()},
              {"metadataErrors", metadataErrors}}},
            {"devices", computeDevicesToJson()},
            {"cliOptions", cliOptionsToJson()},
            {"features", apiFeatureList()}};
}

nlohmann::json apiOkJson()
{
    return {{"ok", true}};
}

nlohmann::json apiOkJson(const std::string& key, nlohmann::json value)
{
    nlohmann::json body = apiOkJson();
    body[key] = std::move(value);
    return body;
}

nlohmann::json apiErrorJson(const std::string& message)
{
    return serviceResultToJson(ServiceResult::failure(1, message, "request_failed"));
}

nlohmann::json apiPayloadJson(const ServiceResult& status, const std::string& key, nlohmann::json value)
{
    nlohmann::json body = serviceResultToJson(status);
    body[key] = std::move(value);
    if (status.ok)
    {
        body.erase("exitCode");
    }
    return body;
}

nlohmann::json apiJobJson(const JobSnapshot& job)
{
    return apiOkJson("job", jobSnapshotToJson(job));
}

nlohmann::json apiJobErrorJson(const std::string& message, const JobSnapshot& job)
{
    nlohmann::json body = apiErrorJson(message);
    body["job"] = jobSnapshotToJson(job);
    return body;
}

nlohmann::json apiJobsJson(const std::vector<JobSnapshot>& jobs)
{
    nlohmann::json items = nlohmann::json::array();
    for (const auto& job : jobs) {
        items.push_back(jobSnapshotToJson(job, false));
    }
    return apiOkJson("jobs", items);
}

nlohmann::json apiRemovedJobsJson(int removed)
{
    return apiOkJson("removed", removed);
}

nlohmann::json apiEndpointsResponseJson()
{
    return apiOkJson("endpoints", apiEndpointsToJson());
}

nlohmann::json apiInfoResponseJson(const char* entryName)
{
    return apiOkJson("info", apiInfoToJson(entryName));
}
} // namespace mosaicraft
