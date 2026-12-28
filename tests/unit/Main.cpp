#include "core/FeatureIndex.h"
#include "compute/cuda/CudaBackend.h"
#include "compute/cuda/features/CompatibleFeatures.h"
#include "compute/cuda/TemplateFeatureSizes.h"
#include "core/FeatureExtractor.h"
// ============================================================
// Mosaicraft 核心单元测试 (doctest)
// 跨平台：Windows / Linux / macOS
// 构建与运行步骤见 README 的安装与构建章节。
// ============================================================

#define DOCTEST_CONFIG_IMPLEMENT
#include "doctest.h"
#include "tests/support/TestMemory.h"

#include "core/ApiHandlers.h"
#include "core/ApiJson.h"
#include "core/ApiMetadata.h"
#include "core/ApiRequestParser.h"
#include "core/ColorOrder.h"
#include "core/ExecutablePath.h"
#include "core/FeatureUtils.h"
#include "core/TileFeatures.h"
#include "core/JobManager.h"
#include "core/LibraryPaths.h"
#include "core/NeighborhoodState.h"
#include "core/MosaicSelection.h"
#include "core/MosaicCudaTarget.h"
#include "cmake/ports/opencv5/cutlass_crop_precision.hpp"
#include "core/OutputPlan.h"
#include "core/ProcessResources.h"
#include "core/RequestValidation.h"
#include "core/SelectionPolicy.h"
#include "core/Version.h"
#include "third_party/miniz/miniz.h"
#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <opencv2/imgproc.hpp>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

int main(int argc, char** argv)
{
    const char* required = std::getenv("MOSAICRAFT_REQUIRE_CUDA");
    const bool probe = argc == 2 && std::string(argv[1]) == "--require-cuda";
    if (probe || (required != nullptr && std::string(required) == "1"))
    {
        const auto status = mosaicraft::cuda::queryCudaAvailability();
        if (!status.available)
        {
            std::cerr << "GPU validation requires an available CUDA device: " << status.reason << std::endl;
            return 1;
        }
        if (probe)
        {
            std::cout << "GPU validation passed\nGpuValidationDevice: " << status.deviceName
                      << "\nGpuValidationComputeCapability: sm_" << status.major << status.minor
                      << "\nGpuValidationDriver: " << status.driverVersion
                      << "\nGpuValidationRuntime: " << status.runtimeVersion << std::endl;
            return 0;
        }
    }
    mosaicraft::test::useNormalMemory();
    return doctest::Context(argc, argv).run();
}

using namespace mosaicraft;

// ============================================================
// labDistance
// ============================================================

// ============================================================
// gridDistance (generic)
// ============================================================

// ============================================================
// gridDistance8x8
// ============================================================

// ============================================================
// upsampleGrid4x4to8x8
// ============================================================

// ============================================================
// tinyMSE
// ============================================================

// ============================================================
// lbpDistance
// ============================================================

// ============================================================
// gridDistance8x8 — spatial weight correctness
// ============================================================

// ============================================================
// API support classes
// ============================================================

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

TEST_CASE("API request parser builds mosaic requests")
{
    MosaicRequest request;
    std::string error;

    CHECK(parseMosaicRequestJson(
        R"({"inputPath":"in.jpg","dbPath":"db.sqlite","outputPath":"out.png","quality":95,"writeMode":"stream","deepZoom":true,"useGpu":false,"nativeTileW":90,"nativeTileH":160})",
        request,
        error));

    CHECK(request.inputPath == "in.jpg");
    CHECK(request.dbPath == "db.sqlite");
    CHECK(request.outputPath == "out.png");
    CHECK(request.config.jpegQuality == 95);
    CHECK(request.config.pngCompressionLevel == 6);
    CHECK(request.config.writeMode == "stream");
    CHECK(request.config.outputMode == OutputMode::DeepZoom);
    CHECK(request.config.outputMode != OutputMode::Image);
    CHECK_FALSE(request.config.useGpu);
    CHECK(request.config.nativeTileW == 90);
    CHECK(request.config.nativeTileH == 160);
}

TEST_CASE("API request parser rejects aliases unknown fields duplicates and incorrect types")
{
    for (const auto &body : {
        R"({"input":"x"})", R"({"inputPath":"x","db":"old.db"})",
        R"({"inputPath":"x","cpu":true})", R"({"inputPath":"x","topNrandom":3})",
        R"({"inputPath":"x","colorAdjust":false})", R"({"inputPath":"x","colorStrength":0})",
        R"({"inputPath":"x","brightnessJitter":0})",
        R"({"inputPath":"x","tileW":9.0})", R"({"inputPath":"x","useGpu":1})",
        R"({"inputPath":null})", R"({"inputPath":"x","inputPath":"y"})"})
    {
        MosaicRequest request;
        RequestError error;
        CHECK_FALSE(parseMosaicRequestJson(body, request, error));
        CHECK_FALSE(error.empty());
    }
}

TEST_CASE("library benchmark request requires append mode")
{
    std::string error;
    BuildRequest request;
    CHECK_FALSE(parseBuildRequestJson(R"({"inputDir":"photos","benchmark":true})", request, error));
    CHECK(error == "library benchmark is only available in append mode");
    error.clear();
    REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos","appendMode":true,"benchmark":true})", request, error));
    CHECK(request.benchmark);
    CHECK_FALSE(request.resourceMonitor);
}

TEST_CASE("library encoding request keeps defaults and explicit zero compression")
{
    BuildRequest defaults;
    std::string error;
    REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos"})", defaults, error));
    CHECK(defaults.encoding.jpgQuality == 100);
    CHECK_FALSE(defaults.encoding.webpQuality.has_value());
    CHECK(defaults.encoding.pngLevel == 9);
    CHECK_FALSE(buildRequestToJson(defaults).contains("webpQuality"));

    BuildRequest explicitOptions;
    REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos","appendMode":true,"jpgQuality":1,"webpQuality":100,"pngLevel":0})",
                                  explicitOptions, error));
    const auto saved = buildRequestToJson(explicitOptions);
    CHECK(saved.at("jpgQuality") == 1);
    CHECK(saved.at("webpQuality") == 100);
    CHECK(saved.at("pngLevel") == 0);
    BuildRequest restored;
    REQUIRE(parseBuildRequestJson(saved.dump(), restored, error));
    CHECK(restored.encoding.pngLevel == 0);
    CHECK(restored.encoding.webpQuality == 100);

    for (const auto& body : {R"({"inputDir":"photos","jpgQuality":101})",
                              R"({"inputDir":"photos","webpQuality":0})",
                              R"({"inputDir":"photos","pngLevel":10})",
                              R"({"inputDir":"photos","normalizeOnly":true,"pngLevel":0})"})
    {
        RequestError invalid;
        BuildRequest request;
        CHECK_FALSE(parseBuildRequestJson(body, request, invalid));
        CHECK_FALSE(invalid.field.empty());
    }
}

TEST_CASE("AVIF options follow the resolved image format for create and render")
{
    for (const auto *body : {R"({"inputPath":"in.png","outputPath":"out.png","avifSpeed":6})",
                             R"({"inputPath":"in.avif","format":"png","avifSpeed":6})"})
    {
        MosaicRequest request;
        RequestError error;
        CHECK_FALSE(parseMosaicRequestJson(body, request, error));
        CHECK(error.field == "avifSpeed");
    }
    ProjectRequest project;
    RequestError error;
    CHECK_FALSE(parseProjectRequestJson(R"({"projectPath":"p","outputPath":"out.jpg","avifDedup":"on"})",
                                        ApiOperation::SubmitRenderJob, project, error));
    CHECK(error.field == "avifDedup");
    MosaicRequest request;
    RequestError valid;
    REQUIRE(parseMosaicRequestJson(R"({"inputPath":"in.png","outputPath":"out.AVIF","avifSpeed":7})", request, valid));
    CHECK_FALSE(request.config.formatExplicit);
    CHECK(request.config.avif.speed == 7);
}

TEST_CASE("API request parser reports invalid fields")
{
    MosaicRequest request;
    std::string error;

    CHECK_FALSE(parseMosaicRequestJson(R"({"writeMode":"invalid","inputPath":"target.png"})", request, error));
    CHECK(error == "writeMode must be auto, stream, or batch");

    error.clear();
    BuildRequest build;
    CHECK_FALSE(parseBuildRequestJson(R"({"threads":"many","inputDir":"photos"})", build, error));
    CHECK(error == "threads must be a number");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"nativeTileW":"90x160bad","inputPath":"target.png"})", request, error));
    CHECK(error == "nativeTileW must be a number");

    error.clear();
    CHECK_FALSE(parseBuildRequestJson(R"({"normalizeWidth":"180xbad","inputDir":"photos"})", build, error));
    CHECK(error == "normalizeWidth must be a number");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"tileW":9.5,"inputPath":"target.png"})", request, error));
    CHECK(error == "tileW must be a number");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"tileW":3,"inputPath":"target.png"})", request, error));
    CHECK(error == "tileW must be at least 4");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"quality":120,"inputPath":"target.png"})", request, error));
    CHECK(error == "quality must be between 1 and 100");

    error.clear();
    CHECK_FALSE(parseMosaicRequestJson(R"({"pngLevel":0,"inputPath":"target.png"})", request, error));
    CHECK(error == "pngLevel must be between 1 and 9");

    error.clear();
    CHECK_FALSE(parseBuildRequestJson(R"({"threads":-1,"inputDir":"photos"})", build, error));
    CHECK(error == "threads must be at least 0");
}

TEST_CASE("API request parser applies database and inspect requests")
{
    std::string error;

    DatabaseUsageRequest usage;
    CHECK(applyDatabaseUsageRequestJson(
        R"({"dbPath":"library.db","limit":5,"showUnused":true})",
        usage,
        error));
    CHECK(usage.dbPath == "library.db");
    CHECK(usage.limit == 5);
    CHECK(usage.showUnused);

    error.clear();
    CHECK_FALSE(applyDatabaseUsageRequestJson(R"({"limit":-1})", usage, error));
    CHECK(error == "limit must be at least 0");

    error.clear();
    InspectRequest inspect;
    CHECK(applyInspectRequestJson(
        R"({"imagePath":"target.jpg","dbPath":"library.db"})",
        inspect,
        error));
    CHECK(inspect.imagePath == "target.jpg");
    CHECK(inspect.dbPath == "library.db");
}

TEST_CASE("API request parser accepts disjoint query fields and rejects duplicate sources")
{
    std::string error;
    DatabaseUsageRequest usage;
    REQUIRE(parseDatabaseUsageRequestApi({{"dbPath", "query.db"}}, R"({"limit":12,"showUnused":false})", usage, error));
    CHECK(usage.dbPath == "query.db");
    CHECK(usage.limit == 12);
    CHECK_FALSE(usage.showUnused);
    error.clear();
    CHECK_FALSE(parseDatabaseUsageRequestApi({{"dbPath", "query.db"}}, R"({"dbPath":"body.db"})", usage, error));
}

TEST_CASE("API request parser accepts canonical query keys from metadata")
{
    std::string error;

    DatabaseUsageRequest usage;
    CHECK(parseDatabaseUsageRequestApi(
        {{"dbPath", "canonical.db"}, {"limit", "2"}, {"showUnused", "true"}},
        "",
        usage,
        error));
    CHECK(usage.dbPath == "canonical.db");
    CHECK(usage.limit == 2);
    CHECK(usage.showUnused);

    DatabaseUsageExportRequest exportRequest;
    CHECK(parseDatabaseUsageExportRequestApi(
        {{"dbPath", "export.db"}, {"outputDir", "used"}, {"confirm", "true"}},
        "",
        exportRequest,
        error));
    CHECK(exportRequest.dbPath == "export.db");
    CHECK(exportRequest.outputDir == "used");
    CHECK(exportRequest.confirm);

    InspectRequest inspect;
    CHECK(parseInspectRequestApi(
        {{"imagePath", "target.jpg"}, {"dbPath", "library.db"}},
        "",
        inspect,
        error));
    CHECK(inspect.imagePath == "target.jpg");
    CHECK(inspect.dbPath == "library.db");
}

TEST_CASE("API request parser rejects invalid query values")
{
    std::string error;

    DatabaseUsageRequest usage;
    CHECK_FALSE(parseDatabaseUsageRequestApi(
        {{"dbPath", "usage.db"}, {"limit", "bad"}},
        "",
        usage,
        error));
    CHECK(error == "limit must be a number");

    error.clear();
    CHECK_FALSE(parseDatabaseUsageRequestApi({{"dbPath", "usage.db"}, {"limit", "-1"}}, "", usage, error));
    CHECK(error == "limit must be at least 0");

    error.clear();
    CHECK_FALSE(parseDatabaseUsageRequestApi(
        {{"dbPath", "usage.db"}, {"showUnused", "maybe"}},
        "",
        usage,
        error));
    CHECK(error == "showUnused must be a boolean");

    DatabaseUsageExportRequest exportRequest;
    error.clear();
    CHECK_FALSE(parseDatabaseUsageExportRequestApi(
        {{"dbPath", "usage.db"}, {"outputDir", "used"}, {"confirm", "maybe"}},
        "",
        exportRequest,
        error));
    CHECK(error == "confirm must be a boolean");

    DatabasePurgeRequest purge;
    error.clear();
    CHECK_FALSE(parseDatabasePurgeRequestApi(
        {{"dbPath", "purge.db"}, {"dryRun", "sometimes"}},
        "",
        purge,
        error));
    CHECK(error == "dryRun must be a boolean");
}

TEST_CASE("API handlers expose discovery and health without HTTP")
{
    auto info = apiInfo("MosaicraftWebUI");
    CHECK(info.status == 200);
    CHECK(info.body["ok"].get<bool>());
    CHECK(info.body["info"]["entry"].get<std::string>() == "MosaicraftWebUI");

    auto endpoints = apiEndpoints();
    CHECK(endpoints.status == 200);
    CHECK(endpoints.body["ok"].get<bool>());
    auto legacy = std::find_if(endpoints.body["endpoints"].begin(), endpoints.body["endpoints"].end(),
        [](const nlohmann::json& endpoint) { return endpoint["path"] == "/api/run"; });
    CHECK(legacy == endpoints.body["endpoints"].end());

    auto ping = apiPing();
    CHECK(ping.status == 200);
    CHECK(ping.body["ok"].get<bool>());
    CHECK(ping.body["message"].get<std::string>() == "pong");

}

TEST_CASE("API request dispatcher routes operations without HTTP")
{
    JobManager manager(false);

    auto ping = handleApiRequest(apiRequest(ApiOperation::Ping), manager);
    CHECK(ping.status == 200);
    CHECK(ping.body["message"].get<std::string>() == "pong");

    auto info = handleApiRequest(apiInfoRequest("MosaicraftWebUI"), manager);
    CHECK(info.status == 200);
    CHECK(info.body["info"]["entry"].get<std::string>() == "MosaicraftWebUI");

    auto submitted = handleApiRequest(
        apiBodyRequest(ApiOperation::SubmitBuildJob,
            R"({"inputDir":"__unused_dispatch_input__","outputDir":"__unused_dispatch_output__"})"),
        manager);
    CHECK(submitted.status == 202);
    std::string jobId = submitted.body["job"]["id"].get<std::string>();

    auto fetched = handleApiRequest(apiJobRequest(ApiOperation::GetJob, jobId), manager);
    CHECK(fetched.status == 200);
    CHECK(fetched.body["job"]["type"].get<std::string>() == "build");

    auto badUsage = handleApiRequest(
        apiQueryRequest(ApiOperation::DatabaseUsage,
            {{"dbPath", "__dispatch_status_test__.db"}},
            R"({"limit":"bad"})"),
        manager);
    CHECK(badUsage.status == 400);
    CHECK(badUsage.body["message"].get<std::string>() == "limit must be a number");
}

TEST_CASE("API request factories set semantic fields")
{
    ApiRequestContext context;
    context.query = {{"dbPath", "library.db"}};
    context.body = "body";
    context.id = "job-1";
    context.entryName = "MosaicraftWebUI";

    auto operation = apiOperationRequest(ApiOperation::DatabaseUsage, std::move(context));
    CHECK(operation.operation == ApiOperation::DatabaseUsage);
    CHECK(operation.query.at("dbPath") == "library.db");
    CHECK(operation.body == "body");
    CHECK(operation.id == "job-1");
    CHECK(std::string(operation.entryName) == "MosaicraftWebUI");

    auto body = apiBodyRequest(ApiOperation::Mosaic, "body");
    CHECK(body.operation == ApiOperation::Mosaic);
    CHECK(body.body == "body");

    auto query = apiQueryRequest(ApiOperation::DatabaseUsage, {{"dbPath", "library.db"}}, "json");
    CHECK(query.operation == ApiOperation::DatabaseUsage);
    CHECK(query.query.at("dbPath") == "library.db");
    CHECK(query.body == "json");

    auto job = apiJobRequest(ApiOperation::CancelJob, "job-1");
    CHECK(job.operation == ApiOperation::CancelJob);
    CHECK(job.id == "job-1");

    auto info = apiInfoRequest("MosaicraftWebUI");
    CHECK(info.operation == ApiOperation::Info);
    CHECK(std::string(info.entryName) == "MosaicraftWebUI");
}

TEST_CASE("API endpoint request factory applies endpoint context")
{
    auto endpoints = apiEndpointMetadata();
    auto findEndpoint = [&](const std::string& path) {
        return std::find_if(endpoints.begin(), endpoints.end(),
            [&](const ApiEndpointMetadata& endpoint) { return endpoint.path == path; });
    };

    auto infoEndpoint = findEndpoint("/api/info");
    REQUIRE(infoEndpoint != endpoints.end());
    ApiRequestContext infoContext;
    infoContext.entryName = "CustomEntry";
    auto info = apiEndpointRequest(*infoEndpoint, std::move(infoContext));
    CHECK(info.operation == ApiOperation::Info);
    CHECK(std::string(info.entryName) == "CustomEntry");

    auto usageEndpoint = findEndpoint("/api/db/usage");
    REQUIRE(usageEndpoint != endpoints.end());
    ApiRequestContext usageContext;
    usageContext.query = {{"dbPath", "library.db"}};
    usageContext.body = R"({"limit":3,"inputPath":"target.png"})";
    auto usage = apiEndpointRequest(*usageEndpoint, std::move(usageContext));
    CHECK(usage.operation == ApiOperation::DatabaseUsage);
    CHECK(usage.query.at("dbPath") == "library.db");
    CHECK(usage.body == R"({"limit":3,"inputPath":"target.png"})");

    auto jobEndpoint = findEndpoint("/api/jobs/{id}");
    REQUIRE(jobEndpoint != endpoints.end());
    ApiRequestContext jobContext;
    jobContext.id = "job-7";
    auto job = apiEndpointRequest(*jobEndpoint, std::move(jobContext));
    CHECK(job.operation == ApiOperation::GetJob);
    CHECK(job.id == "job-7");
}

TEST_CASE("API operation query keys are centralized")
{
    auto usageKeyList = apiQueryKeyList(ApiOperation::DatabaseUsage);
    CHECK(usageKeyList == std::vector<std::string>{"dbPath", "limit", "showUnused", "sort"});

    auto usageKeys = apiQueryKeys(ApiOperation::DatabaseUsage);
    CHECK(std::find(usageKeys.begin(), usageKeys.end(), std::string("dbPath")) != usageKeys.end());
    CHECK(std::find(usageKeys.begin(), usageKeys.end(), std::string("limit")) != usageKeys.end());
    CHECK(std::find(usageKeys.begin(), usageKeys.end(), std::string("showUnused")) != usageKeys.end());

    auto exportKeys = apiQueryKeys(ApiOperation::DatabaseUsageExport);
    CHECK(std::find(exportKeys.begin(), exportKeys.end(), std::string("outputDir")) != exportKeys.end());
    CHECK(std::find(exportKeys.begin(), exportKeys.end(), std::string("confirm")) != exportKeys.end());

    auto inspectKeys = apiQueryKeys(ApiOperation::Inspect);
    CHECK(std::find(inspectKeys.begin(), inspectKeys.end(), std::string("imagePath")) != inspectKeys.end());
    CHECK(std::find(inspectKeys.begin(), inspectKeys.end(), std::string("dbPath")) != inspectKeys.end());

    CHECK(apiQueryKeys(ApiOperation::Ping).empty());
    CHECK(apiQueryKeyList(ApiOperation::Ping).empty());
    CHECK(apiQueryKeys(ApiOperation::SubmitBuildJob).empty());

    auto acceptedUsageKeys = apiAcceptedQueryKeyList(ApiOperation::DatabaseUsage);
    CHECK(std::find(acceptedUsageKeys.begin(), acceptedUsageKeys.end(), "dbPath") != acceptedUsageKeys.end());
    CHECK(std::find(acceptedUsageKeys.begin(), acceptedUsageKeys.end(), "dbPath") != acceptedUsageKeys.end());
    CHECK(std::find(acceptedUsageKeys.begin(), acceptedUsageKeys.end(), "showUnused") != acceptedUsageKeys.end());
    CHECK(std::find(acceptedUsageKeys.begin(), acceptedUsageKeys.end(), "showUnused") != acceptedUsageKeys.end());

    auto acceptedInspectKeys = apiAcceptedQueryKeyList(ApiOperation::Inspect);
    CHECK(std::find(acceptedInspectKeys.begin(), acceptedInspectKeys.end(), "imagePath") != acceptedInspectKeys.end());
    CHECK(std::find(acceptedInspectKeys.begin(), acceptedInspectKeys.end(), "imagePath") != acceptedInspectKeys.end());

    auto endpoints = apiEndpointMetadata();
    auto usageEndpoint = std::find_if(endpoints.begin(), endpoints.end(),
        [](const ApiEndpointMetadata& endpoint) { return endpoint.operation == ApiOperation::DatabaseUsage; });
    REQUIRE(usageEndpoint != endpoints.end());
    CHECK(usageEndpoint->acceptedQueryKeys == acceptedUsageKeys);
}

TEST_CASE("API endpoint metadata carries dispatch operations")
{
    for (const auto& endpoint : apiEndpointMetadata()) {
        CHECK(std::string(apiOperationName(endpoint.operation)) != "unknown");
        CHECK(std::string(apiRequestShapeName(endpoint.requestShape)) != "unknown");
        CHECK_FALSE(endpoint.methods.empty());
        CHECK_FALSE(endpoint.httpPattern.empty());
        if (endpoint.requestShape == ApiRequestShape::Query || endpoint.requestShape == ApiRequestShape::JobQuery)
        {
            CHECK_FALSE(endpoint.queryKeys.empty());
        }
        else
        {
            CHECK(endpoint.queryKeys.empty());
        }
        auto keys = apiQueryKeys(endpoint.operation);
        if (endpoint.path == "/api/db/usage") {
            CHECK(endpoint.requestShape == ApiRequestShape::Query);
            CHECK(std::find(keys.begin(), keys.end(), std::string("limit")) != keys.end());
        }
        if (endpoint.path == "/api/inspect") {
            CHECK(endpoint.requestShape == ApiRequestShape::Query);
            CHECK(std::find(keys.begin(), keys.end(), std::string("imagePath")) != keys.end());
        }
        if (endpoint.path == "/api/jobs/{id}") {
            CHECK(endpoint.requestShape == ApiRequestShape::JobId);
        }
    }
}

TEST_CASE("API endpoint metadata validation catches contract errors")
{
    CHECK(validateApiEndpointMetadata(apiEndpointMetadata()).empty());
    CHECK(validateApiEndpointMetadata(apiEndpointMetadata()).empty());

    auto endpoints = apiEndpointMetadata();
    endpoints.push_back(endpoints.front());
    auto duplicateErrors = validateApiEndpointMetadata(endpoints);
    CHECK(std::find_if(duplicateErrors.begin(), duplicateErrors.end(),
        [](const std::string& error) {
            return error.find("duplicate API operation") != std::string::npos ||
                   error.find("duplicate API route") != std::string::npos;
        }) != duplicateErrors.end());

    ApiEndpointMetadata bad;
    bad.operation = ApiOperation::Ping;
    bad.requestShape = ApiRequestShape::None;
    bad.methods = {"PATCH"};
    bad.queryKeys = {"dbPath"};
    bad.acceptedQueryKeys = {"other"};
    bad.requiredFields = {"missing"};
    bad.successStatus = 500;
    bad.errorStatuses = {200};
    bad.errorShapes = {"unknown"};
    bad.errorResponses = {{200, "missing", "payload"}};
    auto badErrors = validateApiEndpointMetadata({bad});
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("unsupported method") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("empty path") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("non-query endpoint has queryKeys") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("non-success successStatus") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("non-error errorStatus") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("unsupported errorShape") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("non-error errorResponse status") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("errorResponses shape missing") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("errorResponses key missing") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("non-query endpoint has acceptedQueryKeys") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("acceptedQueryKeys missing query key") != std::string::npos; }) != badErrors.end());
    CHECK(std::find_if(badErrors.begin(), badErrors.end(),
        [](const std::string& error) { return error.find("required field is not listed") != std::string::npos; }) != badErrors.end());
}

TEST_CASE("API response contract validation matches handlers")
{
    auto endpoints = apiEndpointMetadata();
    auto findEndpoint = [&](ApiOperation operation) {
        return std::find_if(endpoints.begin(), endpoints.end(),
            [&](const ApiEndpointMetadata& endpoint) { return endpoint.operation == operation; });
    };

    JobManager manager(false);

    auto pingEndpoint = findEndpoint(ApiOperation::Ping);
    REQUIRE(pingEndpoint != endpoints.end());
    CHECK(validateApiResponseContract(*pingEndpoint, apiPing()).empty());

    auto mosaicEndpoint = findEndpoint(ApiOperation::SubmitMosaicJob);
    REQUIRE(mosaicEndpoint != endpoints.end());
    auto badMosaic = apiSubmitMosaicJob(R"({"writeMode":"invalid","inputPath":"target.png"})", manager);
    CHECK(badMosaic.status == 400);
    CHECK(validateApiResponseContract(*mosaicEndpoint, badMosaic).empty());
    auto syncEndpoint = findEndpoint(ApiOperation::Mosaic);
    REQUIRE(syncEndpoint != endpoints.end());
    auto sync = apiMosaic(R"({"inputPath":"__missing_target__.png"})", manager);
    CHECK(sync.status == 400);
    CHECK_FALSE(sync.body.contains("job"));
    CHECK(validateApiResponseContract(*syncEndpoint, sync).empty());

    auto buildEndpoint = findEndpoint(ApiOperation::SubmitBuildJob);
    REQUIRE(buildEndpoint != endpoints.end());
    auto build = apiSubmitBuildJob(
        R"({"inputDir":"__contract_input__","outputDir":"__contract_output__"})",
        manager);
    CHECK(build.status == 202);
    CHECK(validateApiResponseContract(*buildEndpoint, build).empty());
    std::string jobId = build.body["job"]["id"].get<std::string>();

    auto cancelEndpoint = findEndpoint(ApiOperation::CancelJob);
    REQUIRE(cancelEndpoint != endpoints.end());
    auto canceled = apiCancelJob(jobId, manager);
    CHECK(canceled.status == 200);
    CHECK(validateApiResponseContract(*cancelEndpoint, canceled).empty());
    auto cancelAgain = apiCancelJob(jobId, manager);
    CHECK(cancelAgain.status == 409);
    CHECK(validateApiResponseContract(*cancelEndpoint, cancelAgain).empty());

    auto getEndpoint = findEndpoint(ApiOperation::GetJob);
    REQUIRE(getEndpoint != endpoints.end());
    auto missing = apiGetJob("missing", manager);
    CHECK(missing.status == 404);
    CHECK(validateApiResponseContract(*getEndpoint, missing).empty());

    auto exportEndpoint = findEndpoint(ApiOperation::DatabaseUsageExport);
    REQUIRE(exportEndpoint != endpoints.end());
    auto missingExportConfirm = apiDatabaseUsageExport(
        {{"dbPath", "__contract_status_test__.db"}, {"output", "__contract_export__"}},
        "");
    CHECK(missingExportConfirm.status == 400);
    CHECK(validateApiResponseContract(*exportEndpoint, missingExportConfirm).empty());

    auto purgeEndpoint = findEndpoint(ApiOperation::DatabasePurge);
    REQUIRE(purgeEndpoint != endpoints.end());
    auto badPurge = apiDatabasePurge(
        {{"dbPath", "__contract_status_test__.db"}},
        R"({"dryRun":"no"})");
    CHECK(badPurge.status == 400);
    CHECK(validateApiResponseContract(*purgeEndpoint, badPurge).empty());

    ApiResponse undeclared{418, apiErrorJson("teapot")};
    auto undeclaredErrors = validateApiResponseContract(*pingEndpoint, undeclared);
    CHECK(std::find_if(undeclaredErrors.begin(), undeclaredErrors.end(),
        [](const std::string& error) {
            return error.find("not declared") != std::string::npos;
        }) != undeclaredErrors.end());

    ApiResponse missingPayload{409, {{"ok", false}}};
    auto shapeErrors = validateApiResponseContract(*cancelEndpoint, missingPayload);
    CHECK(std::find_if(shapeErrors.begin(), shapeErrors.end(),
        [](const std::string& error) {
            return error.find("shape does not match") != std::string::npos;
        }) != shapeErrors.end());
}

TEST_CASE("API handlers expose structured jobs without HTTP")
{
    JobManager manager(false);

    auto badMosaic = apiSubmitMosaicJob(R"({"writeMode":"invalid","inputPath":"target.png"})", manager);
    CHECK(badMosaic.status == 400);
    CHECK_FALSE(badMosaic.body["ok"].get<bool>());
    CHECK(badMosaic.body["message"].get<std::string>() == "writeMode must be auto, stream, or batch");

    auto submitted = apiSubmitBuildJob(
        R"({"inputDir":"__unused_input_for_api_handler_test__","outputDir":"__unused_output_for_api_handler_test__"})",
        manager);
    CHECK(submitted.status == 202);
    CHECK(submitted.body["ok"].get<bool>());
    std::string jobId = submitted.body["job"]["id"].get<std::string>();

    auto fetched = apiGetJob(jobId, manager);
    CHECK(fetched.status == 200);
    CHECK(fetched.body["job"]["type"].get<std::string>() == "build");

    auto listed = apiListJobs(manager);
    CHECK(listed.status == 200);
    CHECK(listed.body["jobs"].is_array());
    CHECK(listed.body["jobs"].size() == 1);

    auto canceled = apiCancelJob(jobId, manager);
    CHECK(canceled.status == 200);
    CHECK(canceled.body["job"]["state"].get<std::string>() == "canceled");

    auto missing = apiGetJob("missing", manager);
    CHECK(missing.status == 404);
    CHECK_FALSE(missing.body["ok"].get<bool>());

    auto cleared = apiClearFinishedJobs(manager);
    CHECK(cleared.status == 200);
    CHECK(cleared.body["removed"].get<int>() == 1);
}

TEST_CASE("API handlers centralize database and inspect status mapping")
{
    auto badUsage = apiDatabaseUsage(
        {{"dbPath", "__api_handler_status_test__.db"}},
        R"({"limit":"bad"})");
    CHECK(badUsage.status == 400);
    CHECK_FALSE(badUsage.body["ok"].get<bool>());
    CHECK(badUsage.body["message"].get<std::string>() == "limit must be a number");

    auto badUsageQuery = apiDatabaseUsage(
        {{"dbPath", "__api_handler_status_test__.db"}, {"limit", "bad"}},
        "");
    CHECK(badUsageQuery.status == 400);
    CHECK_FALSE(badUsageQuery.body["ok"].get<bool>());
    CHECK(badUsageQuery.body["message"].get<std::string>() == "limit must be a number");

    auto missingExportConfirm = apiDatabaseUsageExport(
        {{"dbPath", "__api_handler_status_test__.db"}, {"outputDir", "__unused_export__"}},
        "");
    CHECK(missingExportConfirm.status == 400);
    CHECK_FALSE(missingExportConfirm.body["ok"].get<bool>());
    CHECK(missingExportConfirm.body["export"]["outputDir"].get<std::string>() == "__unused_export__");

    auto badPurge = apiDatabasePurge(
        {{"dbPath", "__api_handler_status_test__.db"}},
        R"({"dryRun":"no"})");
    CHECK(badPurge.status == 400);
    CHECK_FALSE(badPurge.body["ok"].get<bool>());
    CHECK(badPurge.body["message"].get<std::string>() == "dryRun must be a boolean");

    auto badPurgeQuery = apiDatabasePurge(
        {{"dbPath", "__api_handler_status_test__.db"}, {"dryRun", "maybe"}},
        "");
    CHECK(badPurgeQuery.status == 400);
    CHECK_FALSE(badPurgeQuery.body["ok"].get<bool>());
    CHECK(badPurgeQuery.body["message"].get<std::string>() == "dryRun must be a boolean");

    auto badInspect = apiInspect({}, R"({"imagePath":123})");
    CHECK(badInspect.status == 400);
    CHECK_FALSE(badInspect.body["ok"].get<bool>());
    CHECK(badInspect.body["message"].get<std::string>() == "imagePath must be a string");
}

TEST_CASE("portable render request preserves appearance overrides and rejects matching options")
{
    ProjectRequest request;
    RequestError error;
    REQUIRE(parseProjectRequestJson(R"({"projectPath":"artwork/index.html","outputPath":"result.PNG",
        "overlayStrength":0.2,"threads":1,"benchmark":true})",
                                    ApiOperation::SubmitRenderJob, request, error));
    CHECK(request.config.outputMode == OutputMode::Image);
    CHECK(request.blendExplicit);
    CHECK_FALSE(request.outputTileExplicit);
    request.config.seed = 42;
    const auto serialized = projectRequestToJson(request);
    CHECK(serialized.at("benchmark") == true);
    CHECK(serialized.at("overlayStrength") == 0.2);
    CHECK_FALSE(serialized.contains("seed"));
    RequestError seedError;
    CHECK_FALSE(parseProjectRequestJson(R"({"projectPath":"artwork","outputPath":"out.png","seed":0})",
                                        ApiOperation::SubmitRenderJob, request, seedError));
    CHECK(serialized.at("pngLevel") == 6);
    for (auto mode : {OutputMode::Image, OutputMode::Html, OutputMode::DeepZoom, OutputMode::Tiles})
    {
        ProjectRequest saved;
        saved.projectPath = "artwork";
        saved.outputPath = "result";
        saved.config.outputMode = mode;
        ProjectRequest restored;
        auto fields = projectRequestToJson(saved);
        fields.erase("deep");
        if (mode == OutputMode::Image)
        {
            fields["pngLevel"] = 1;
        }
        REQUIRE(parseProjectRequestJson(fields.dump(), ApiOperation::SubmitRenderJob, restored, error));
        CHECK(restored.config.pngCompressionLevel == (mode == OutputMode::Image ? 1 : 6));
    }
    for (const auto *body :
         {R"({"projectPath":"artwork","outputPath":"result.png","tileW":9})",
          R"({"projectPath":"artwork","outputPath":"result.png","backend":"cuda"})",
          R"({"projectPath":"artwork","outputPath":"result.png","nativeTileW":180})",
          R"({"projectPath":"artwork","outputPath":"folder"})",
          R"({"projectPath":"artwork","outputPath":"result.png","brightnessJitter":0})",
          R"({"projectPath":"artwork","outputPath":"folder","outputMode":"html","quality":90})"})
    {
        ProjectRequest invalid;
        CHECK_FALSE(parseProjectRequestJson(body, ApiOperation::SubmitRenderJob, invalid, error));
    }
}

TEST_CASE("smart crop requests round-trip for build and normalize")
{
    using namespace mosaicraft;
    BuildRequest request;
    RequestError error;
    REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos","normalizeOnly":true})", request, error));
    CHECK(request.cropMode == CropMode::Center);
    for (const bool normalizeOnly : {false, true})
    {
        for (const auto *mode : {"smart-real", "smart-anime"})
        {
            for (const auto *device : {"auto", "cpu", "cuda", "vulkan", "cuda+vulkan"})
            {
                BuildRequest parsed;
                RequestError detail;
                const nlohmann::json body = {{"inputDir", "photos"}, {"normalizeOnly", normalizeOnly},
                                             {"cropMode", mode}, {"cropDevice", device}};
                REQUIRE(parseBuildRequestJson(body.dump(), parsed, detail));
                const auto saved = buildRequestToJson(parsed);
                CHECK(saved.at("cropMode") == mode);
                CHECK(saved.at("cropDevice") == device);
            }
        }
    }
    CHECK(buildRequestToJson(request).at("cropMode") == "center");
    {
        BuildRequest parsed;
        RequestError detail;
        REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos","cropMode":"center"})", parsed, detail));
        CHECK(parsed.cropMode == CropMode::Center);
        CHECK_FALSE(buildRequestToJson(parsed).contains("cropMode"));
    }
    {
        BuildRequest parsed;
        RequestError detail;
        CHECK_FALSE(parseBuildRequestJson(R"({"inputDir":"photos","cropMode":"auto"})", parsed, detail));
        CHECK(detail.field == "cropMode");
    }
    {
        BuildRequest parsed;
        RequestError detail;
        REQUIRE(parseBuildRequestJson(R"({"inputDir":"photos","appendMode":true,"cropMode":"smart-anime"})",
                                      parsed, detail));
        CHECK(parsed.cropMode == CropMode::SmartAnime);
        CHECK(buildRequestToJson(parsed).at("cropMode") == "smart-anime");
    }
    for (const auto *body : {R"({"inputDir":"photos","normalizeOnly":true,"cropDevice":"cpu"})",
                             R"({"inputDir":"photos","cropDevice":"cuda"})",
                             R"({"inputDir":"photos","cropDevice":"vulkan"})",
                             R"({"inputDir":"photos","cropDevice":"cuda+vulkan"})",
                             R"({"inputDir":"photos","normalizeOnly":true,"cropMode":"smart-real","cropDevice":"dual"})"})
    {
        BuildRequest parsed;
        RequestError detail;
        CHECK_FALSE(parseBuildRequestJson(body, parsed, detail));
        CHECK(detail.field == "cropDevice");
    }
    const auto features = apiFeatureList();
    const bool modelsInstalled = smartCropModelsInstalled();
    CHECK((std::find(features.begin(), features.end(), "smart-crop") != features.end()) == modelsInstalled);
    CHECK((std::find(features.begin(), features.end(), "smart-crop-build") != features.end()) == modelsInstalled);
    CHECK((std::find(features.begin(), features.end(), "smart-crop-device-auto") != features.end()) == modelsInstalled);
    CHECK((std::find(features.begin(), features.end(), "smart-crop-cuda") != features.end()) ==
          (modelsInstalled && smartCropCudaAvailable()));
    CHECK((std::find(features.begin(), features.end(), "smart-crop-cuda-sessions") != features.end()) ==
          (modelsInstalled && smartCropCudaSessionsAvailable()));
    constexpr bool vulkan = MOSAICRAFT_SMART_CROP_VULKAN;
    CHECK((std::find(features.begin(), features.end(), "smart-crop-vulkan") != features.end()) ==
          (modelsInstalled && vulkan));
    CHECK((std::find(features.begin(), features.end(), "smart-crop-cuda-vulkan") != features.end()) ==
          (modelsInstalled && vulkan && smartCropCudaAvailable()));
}

TEST_CASE("CUDA crop session options validate and round trip without changing old requests")
{
    using namespace mosaicraft;
    using nlohmann::json;
    const json base{{"inputDir", "photos"}, {"normalizeOnly", true}, {"cropMode", "smart-anime"}};
    BuildRequest old;
    RequestError error;
    REQUIRE(parseBuildRequestJson(base.dump(), old, error));
    CHECK_FALSE(buildRequestToJson(old).contains("cudaSessions"));
    for (const char *mode : {"smart-real", "smart-anime"})
    {
        for (bool normalizeOnly : {false, true})
        {
            for (const json &value : {json("auto"), json(1), json(8)})
            {
                BuildRequest parsed;
                RequestError detail;
                auto request = base;
                request["cropMode"] = mode;
                request["normalizeOnly"] = normalizeOnly;
                request["cudaSessions"] = value;
                if (value == "auto")
                {
                    request["cudaRetune"] = true;
                }
                CHECK(parseBuildRequestJson(request.dump(), parsed, detail) == smartCropCudaSessionsAvailable());
                if (smartCropCudaSessionsAvailable())
                {
                    const auto restored = buildRequestToJson(parsed);
                    CHECK(restored.at("cudaSessions") == value);
                    CHECK(restored.value("cudaRetune", false) == (value == "auto"));
                    BuildRequest replay;
                    REQUIRE(parseBuildRequestJson(restored.dump(), replay, detail));
                    CHECK(replay.cudaSessions == parsed.cudaSessions);
                    CHECK(replay.cropMode == parsed.cropMode);
                    CHECK(replay.normalizeOnly == normalizeOnly);
                }
            }
        }
    }
    for (const json &value : {json(0), json(-1), json(9), json("2"), json(2.5), json(true), json(nullptr)})
    {
        auto request = base;
        request["cudaSessions"] = value;
        BuildRequest parsed;
        RequestError detail;
        CHECK_FALSE(parseBuildRequestJson(request.dump(), parsed, detail));
        CHECK(detail.field == "cudaSessions");
    }
    auto request = base;
    request["cudaSessions"] = 2;
    request["cudaRetune"] = true;
    CHECK_FALSE(parseBuildRequestJson(request.dump(), old, error));
    CHECK(error.field == "cudaRetune");

    request = base;
    request["cropMode"] = "smart-real";
    request["cudaSessions"] = "auto";
    const auto checkInvalidSessions = [](const json &input)
    {
        BuildRequest parsed;
        RequestError detail;
        CHECK_FALSE(parseBuildRequestJson(input.dump(), parsed, detail));
        CHECK(detail.field == "cudaSessions");
    };
    for (const char *device : {"cpu", "vulkan", "cuda+vulkan"})
    {
        request["cropDevice"] = device;
        checkInvalidSessions(request);
    }
    request["cropDevice"] = "cuda";
    BuildRequest strict;
    RequestError strictError;
    CHECK(parseBuildRequestJson(request.dump(), strict, strictError) == smartCropCudaSessionsAvailable());
    request.erase("cropDevice");
    request["cropMode"] = "center";
    checkInvalidSessions(request);
}
