#include "doctest.h"
#include "core/api/ApiJson.h"
#include "core/api/ApiMetadata.h"
#include "core/app/JobManager.h"
#include "core/runtime/Version.h"
#include "json.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

using namespace mosaicraft;

TEST_CASE("Version is shared by CLI and API")
{
    CHECK(std::string(kVersion) == kVersion);
}

TEST_CASE("API endpoint metadata is shared and self-describing")
{
    auto endpoints = apiEndpointMetadata();

    CHECK(endpoints.size() >= 16);

    auto findEndpoint = [&](const std::string& path) {
        return std::find_if(endpoints.begin(), endpoints.end(),
            [&](const ApiEndpointMetadata& endpoint) { return endpoint.path == path; });
    };

    auto endpointDiscovery = findEndpoint("/api/endpoints");
    REQUIRE(endpointDiscovery != endpoints.end());
    CHECK(endpointDiscovery->operation == ApiOperation::Endpoints);
    CHECK(endpointDiscovery->requestShape == ApiRequestShape::None);
    CHECK(endpointDiscovery->httpPattern == "/api/endpoints");

    auto mosaicJob = findEndpoint("/api/jobs/mosaic");
    REQUIRE(mosaicJob != endpoints.end());
    CHECK(mosaicJob->operation == ApiOperation::SubmitMosaicJob);
    CHECK(mosaicJob->requestShape == ApiRequestShape::Body);
    CHECK(mosaicJob->methods == std::vector<std::string>{"POST"});
    CHECK(mosaicJob->category == "jobs");
    CHECK(std::find(mosaicJob->requestFields.begin(), mosaicJob->requestFields.end(),
        "inputPath") != mosaicJob->requestFields.end());
    CHECK(mosaicJob->requiredFields == std::vector<std::string>{"inputPath"});
    CHECK(mosaicJob->successStatus == 202);
    CHECK(mosaicJob->responseKey == "job");
    CHECK(mosaicJob->errorStatuses == std::vector<int>{400, 409, 500});
    CHECK(std::find(mosaicJob->errorShapes.begin(), mosaicJob->errorShapes.end(),
        "serviceResult") != mosaicJob->errorShapes.end());
    REQUIRE(mosaicJob->errorResponses.size() == 3);
    CHECK(mosaicJob->errorResponses[0].status == 400);
    CHECK(mosaicJob->errorResponses[0].shape == "serviceResult");
    CHECK(mosaicJob->sideEffects);
    CHECK(mosaicJob->longRunning);

    auto dbStats = findEndpoint("/api/db/stats");
    REQUIRE(dbStats != endpoints.end());
    CHECK(dbStats->method == "GET|POST");
    CHECK(dbStats->methods == std::vector<std::string>{"GET", "POST"});
    CHECK(dbStats->httpPattern == "/api/db/stats");
    CHECK(dbStats->queryKeys == std::vector<std::string>{"dbPath", "deep", "dimensionsOnly", "neutralChroma"});
    CHECK(std::find(dbStats->acceptedQueryKeys.begin(), dbStats->acceptedQueryKeys.end(),
        "dbPath") != dbStats->acceptedQueryKeys.end());
    CHECK(dbStats->successStatus == 200);
    CHECK(dbStats->responseKey == "stats");
    CHECK(dbStats->errorStatuses == std::vector<int>{400, 500});

    auto jobStatus = findEndpoint("/api/jobs/{id}");
    REQUIRE(jobStatus != endpoints.end());
    CHECK(jobStatus->httpPattern == R"(/api/jobs/([A-Za-z0-9_-]+))");
    CHECK(jobStatus->queryKeys.empty());
    CHECK(jobStatus->requiredFields == std::vector<std::string>{"id"});
    CHECK(jobStatus->errorStatuses == std::vector<int>{404});
    CHECK(jobStatus->errorShapes == std::vector<std::string>{"serviceResult"});
    CHECK_FALSE(jobStatus->sideEffects);

    auto cancelJob = std::find_if(endpoints.begin(), endpoints.end(),
        [](const ApiEndpointMetadata& endpoint) {
            return endpoint.path == "/api/jobs/{id}" && endpoint.method == "DELETE";
        });
    REQUIRE(cancelJob != endpoints.end());
    CHECK(cancelJob->errorStatuses == std::vector<int>{404, 409});
    CHECK(std::find(cancelJob->errorShapes.begin(), cancelJob->errorShapes.end(),
        "serviceResult") != cancelJob->errorShapes.end());
    CHECK(cancelJob->errorResponseKeys == std::vector<std::string>{"job"});
    REQUIRE(cancelJob->errorResponses.size() == 2);
    CHECK(cancelJob->errorResponses[1].status == 409);
    CHECK(cancelJob->errorResponses[1].responseKey == "job");

    CHECK(findEndpoint("/api/run") == endpoints.end());
    CHECK(std::string(apiOperationName(ApiOperation::DatabaseUsageExport)) == "databaseUsageExport");
    CHECK(std::string(apiRequestShapeName(ApiRequestShape::JobId)) == "jobId");
}

TEST_CASE("API feature metadata is shared")
{
    const auto entryPoints = apiEntryPointMetadata();
    CHECK(entryPoints.size() == 2);
    CHECK(entryPoints[0].name == "cli");
    CHECK(entryPoints[0].executable == "mosaicraft.exe");
    CHECK(entryPoints[1].name == "webui");
    CHECK(entryPoints[1].executable == "MosaicraftWebUI.exe");

    const auto features = apiFeatureList();
    CHECK(std::find(features.begin(), features.end(), "mosaic-jobs") != features.end());
    CHECK(std::find(features.begin(), features.end(), "database-maintenance") != features.end());
    CHECK(std::string(apiContractVersion()) == kApiVersion);
    CHECK(apiContractMajorVersion() == kApiMajorVersion);
    CHECK(std::string(apiCompatibilityLevel()) == "stable");
    CHECK(apiContractStable());
}

TEST_CASE("API JSON serialization is shared")
{
    ServiceResult result = ServiceResult::failure(7, "bad request");
    auto resultJson = serviceResultToJson(result);
    CHECK_FALSE(resultJson["ok"].get<bool>());
    CHECK(resultJson["exitCode"].get<int>() == 7);
    CHECK(resultJson["message"].get<std::string>() == "bad request");

    auto endpointsJson = apiEndpointsToJson();
    REQUIRE(endpointsJson.is_array());
    auto legacy = std::find_if(endpointsJson.begin(), endpointsJson.end(),
        [](const nlohmann::json& endpoint) { return endpoint["path"] == "/api/run"; });
    CHECK(legacy == endpointsJson.end());

    auto infoJson = apiInfoToJson("MosaicraftWebUI");
    CHECK(infoJson["version"].get<std::string>() == std::string(kVersion));
    CHECK(infoJson["entry"].get<std::string>() == "MosaicraftWebUI");
    REQUIRE(infoJson["entryPoints"].is_array());
    CHECK(infoJson["entryPoints"].size() == 2);
    CHECK(infoJson["entryPoints"][0]["executable"].get<std::string>() == "mosaicraft.exe");
    CHECK(infoJson["entryPoints"][1]["executable"].get<std::string>() == "MosaicraftWebUI.exe");
    CHECK(infoJson["api"]["contractVersion"].get<std::string>() == kApiVersion);
    CHECK(infoJson["api"]["contractMajorVersion"].get<int>() == kApiMajorVersion);
    CHECK(infoJson["api"]["compatibility"].get<std::string>() == "stable");
    CHECK(infoJson["api"]["stable"].get<bool>());
    CHECK(infoJson["api"]["endpointCount"].get<int>() == apiEndpointMetadata().size());
    CHECK(infoJson["api"]["enabledEndpointCount"].get<int>() == std::count_if(endpointsJson.begin(), endpointsJson.end(),
        [](const nlohmann::json &endpoint) { return endpoint["enabled"].get<bool>(); }));
    CHECK(infoJson["api"]["metadataValid"].get<bool>());
    CHECK(infoJson["api"]["metadataErrors"].empty());

}

TEST_CASE("API JSON serialization covers jobs and database shapes")
{
    JobSnapshot job;
    job.id = "job-1";
    job.type = "mosaic";
    job.state = JobState::Succeeded;
    job.result = ServiceResult::success("done");
    job.inputPath = "in.jpg";
    job.outputPath = "out.jpg";
    job.createdAt = std::chrono::system_clock::time_point{} + std::chrono::seconds(10);
    job.startedAt = std::chrono::system_clock::time_point{} + std::chrono::seconds(12);
    job.finishedAt = std::chrono::system_clock::time_point{} + std::chrono::seconds(17);
    auto jobJson = jobSnapshotToJson(job);
    CHECK(jobJson["id"].get<std::string>() == "job-1");
    CHECK(jobJson["type"].get<std::string>() == "mosaic");
    CHECK(jobJson["state"].get<std::string>() == "succeeded");
    CHECK(jobJson["ok"].get<bool>());
    CHECK(jobJson["inputPath"].get<std::string>() == "in.jpg");
    CHECK(jobJson["outputPath"].get<std::string>() == "out.jpg");
    CHECK(jobJson["createdAt"].get<int64_t>() == 10);
    CHECK(jobJson["startedAt"].get<int64_t>() == 12);
    CHECK(jobJson["finishedAt"].get<int64_t>() == 17);

    DatabaseUsage usage;
    usage.empty = false;
    usage.total = 3;
    usage.unusedCount = 1;
    usage.top.push_back({2, 5, 80});
    usage.unusedPreview.push_back({3, "unused.jpg"});
    auto usageJson = databaseUsageToJson(usage);
    CHECK(usageJson["total"].get<int>() == 3);
    CHECK(usageJson["top"][0]["tiles"].get<int>() == 80);
    CHECK(usageJson["unusedPreview"][0]["filePath"].get<std::string>() == "unused.jpg");
}

TEST_CASE("API JSON response envelopes are shared")
{
    JobSnapshot job;
    job.id = "job-42";
    job.type = "build";
    job.state = JobState::Running;
    job.result = ServiceResult::success("running");

    auto jobEnvelope = apiJobJson(job);
    CHECK(jobEnvelope["ok"].get<bool>());
    CHECK(jobEnvelope["job"]["id"].get<std::string>() == "job-42");

    auto jobError = apiJobErrorJson("only queued jobs can be canceled", job);
    CHECK_FALSE(jobError["ok"].get<bool>());
    CHECK(jobError["message"].get<std::string>() == "only queued jobs can be canceled");
    CHECK(jobError["job"]["state"].get<std::string>() == "running");

    auto payloadOk = apiPayloadJson(ServiceResult::success("ok"), "usage", nlohmann::json{{"total", 3}});
    CHECK(payloadOk["ok"].get<bool>());
    CHECK(payloadOk["message"].get<std::string>() == "ok");
    CHECK(payloadOk["usage"]["total"].get<int>() == 3);
    CHECK_FALSE(payloadOk.contains("exitCode"));

    auto payloadError = apiPayloadJson(ServiceResult::failure(2, "missing"), "purge", nlohmann::json{{"failedCount", 1}});
    CHECK_FALSE(payloadError["ok"].get<bool>());
    CHECK(payloadError["exitCode"].get<int>() == 2);
    CHECK(payloadError["purge"]["failedCount"].get<int>() == 1);

    auto endpoints = apiEndpointsResponseJson();
    CHECK(endpoints["ok"].get<bool>());
    CHECK(endpoints["endpoints"].is_array());

    auto info = apiInfoResponseJson("MosaicraftWebUI");
    CHECK(info["ok"].get<bool>());
    CHECK(info["info"]["entry"].get<std::string>() == "MosaicraftWebUI");
}
