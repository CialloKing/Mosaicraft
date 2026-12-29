#include "doctest.h"
#include "core/api/ApiHandlers.h"
#include "core/api/ApiMetadata.h"
#include "core/app/JobManager.h"
#include "json.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

using namespace mosaicraft;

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
