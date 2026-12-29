#include "doctest.h"
#include "core/api/ApiHandlers.h"
#include "core/api/ApiJson.h"
#include "core/api/ApiMetadata.h"
#include "core/app/JobManager.h"

#include <algorithm>
#include <string>

using namespace mosaicraft;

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
