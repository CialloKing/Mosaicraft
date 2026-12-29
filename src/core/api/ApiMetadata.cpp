#include "ApiMetadata.h"
#include "core/normalize/crop/SmartCrop.h"
#include "core/runtime/Version.h"

#include <algorithm>
#include <set>
#include <utility>

namespace mosaicraft
{
const char* apiOperationName(ApiOperation operation)
{
    switch (operation)
    {
    case ApiOperation::Endpoints: return "endpoints";
    case ApiOperation::Info: return "info";
    case ApiOperation::Ping: return "ping";
    case ApiOperation::BrowseLocalPaths: return "browseLocalPaths";
    case ApiOperation::Mosaic: return "mosaic";
    case ApiOperation::PlanMosaic: return "planMosaic";
    case ApiOperation::MosaicCoverage: return "mosaicCoverage";
    case ApiOperation::PreviewQuality: return "previewQuality";
    case ApiOperation::PinComparison: return "pinComparison";
    case ApiOperation::SubmitComparison: return "submitComparison";
    case ApiOperation::ListHistory: return "listHistory";
    case ApiOperation::ClearHistory: return "clearHistory";
    case ApiOperation::OpenCatalog: return "openCatalog";
    case ApiOperation::GetCatalog: return "getCatalog";
    case ApiOperation::GetCatalogImage: return "getCatalogImage";
    case ApiOperation::SubmitMosaicSample: return "submitMosaicSample";
    case ApiOperation::SubmitPreview: return "submitPreview";
    case ApiOperation::GetPreview: return "getPreview";
    case ApiOperation::ClosePreview: return "closePreview";
    case ApiOperation::GetPreviewImage: return "getPreviewImage";
    case ApiOperation::GetPreviewRecommendations: return "getPreviewRecommendations";
    case ApiOperation::BrowsePreviewLibrary: return "browsePreviewLibrary";
    case ApiOperation::SubmitMosaicJob: return "submitMosaicJob";
    case ApiOperation::SubmitBuildJob: return "submitBuildJob";
    case ApiOperation::SubmitDatabaseJob: return "submitDatabaseJob";
    case ApiOperation::SubmitMosaicCoverage: return "submitMosaicCoverage";
    case ApiOperation::ProjectInfo:
        return "projectInfo";
    case ApiOperation::SubmitRenderJob:
        return "submitRenderJob";
    case ApiOperation::SubmitProjectCheckJob:
        return "submitProjectCheckJob";
    case ApiOperation::SubmitProjectPackJob:
        return "submitProjectPackJob";
    case ApiOperation::ListJobs: return "listJobs";
    case ApiOperation::ClearFinishedJobs: return "clearFinishedJobs";
    case ApiOperation::GetJobEvents:
        return "getJobEvents";
    case ApiOperation::GetJobArtifact:
        return "getJobArtifact";
    case ApiOperation::GetJob: return "getJob";
    case ApiOperation::CancelJob: return "cancelJob";
    case ApiOperation::DatabaseStats: return "databaseStats";
    case ApiOperation::DatabaseHealth: return "databaseHealth";
    case ApiOperation::DatabaseUsage: return "databaseUsage";
    case ApiOperation::DatabaseUsageExport: return "databaseUsageExport";
    case ApiOperation::DatabasePurge: return "databasePurge";
    case ApiOperation::Inspect: return "inspect";
    }
    return "unknown";
}

const char* apiRequestShapeName(ApiRequestShape shape)
{
    switch (shape)
    {
    case ApiRequestShape::None: return "none";
    case ApiRequestShape::Body: return "body";
    case ApiRequestShape::Query: return "query";
    case ApiRequestShape::JobId: return "jobId";
    case ApiRequestShape::JobQuery:
        return "jobQuery";
    case ApiRequestShape::JobArtifact:
        return "jobArtifact";
    }
    return "unknown";
}

const char* apiContractVersion()
{
    return kApiVersion;
}

int apiContractMajorVersion()
{
    return kApiMajorVersion;
}

const char* apiCompatibilityLevel()
{
    return "stable";
}

bool apiContractStable()
{
    return true;
}

std::vector<std::string> validateApiEndpointMetadata(const std::vector<ApiEndpointMetadata>& endpoints)
{
    std::vector<std::string> errors;
    std::set<std::string> routes;
    std::set<std::string> operations;

    for (const auto& endpoint : endpoints) {
        const std::string operationName = apiOperationName(endpoint.operation);
        const std::string shapeName = apiRequestShapeName(endpoint.requestShape);

        if (operationName == "unknown") {
            errors.push_back("endpoint has unknown operation");
        } else if (!operations.insert(operationName).second) {
            errors.push_back("duplicate API operation: " + operationName);
        }

        if (shapeName == "unknown") {
            errors.push_back("endpoint has unknown request shape: " + operationName);
        }
        if (endpoint.method.empty()) {
            errors.push_back("endpoint has empty method: " + operationName);
        }
        if (endpoint.methods.empty()) {
            errors.push_back("endpoint has no methods: " + operationName);
        }
        if (endpoint.path.empty()) {
            errors.push_back("endpoint has empty path: " + operationName);
        }
        if (endpoint.httpPattern.empty()) {
            errors.push_back("endpoint has empty httpPattern: " + operationName);
        }
        if (endpoint.description.empty()) {
            errors.push_back("endpoint has empty description: " + operationName);
        }
        if (endpoint.category.empty()) {
            errors.push_back("endpoint has empty category: " + operationName);
        }
        if (endpoint.successStatus < 200 || endpoint.successStatus > 299) {
            errors.push_back("endpoint has non-success successStatus: " + operationName);
        }
        for (int status : endpoint.errorStatuses) {
            if (status < 400 || status > 599) {
                errors.push_back("endpoint has non-error errorStatus: " + operationName);
            }
        }
        for (const auto& response : endpoint.errorResponses) {
            if (response.status < 400 || response.status > 599) {
                errors.push_back("endpoint has non-error errorResponse status: " + operationName);
            }
            if (std::find(endpoint.errorStatuses.begin(), endpoint.errorStatuses.end(), response.status) ==
                endpoint.errorStatuses.end()) {
                errors.push_back("endpoint errorResponses status missing from errorStatuses: " + operationName);
            }
            if (std::find(endpoint.errorShapes.begin(), endpoint.errorShapes.end(), response.shape) ==
                endpoint.errorShapes.end()) {
                errors.push_back("endpoint errorResponses shape missing from errorShapes: " + operationName);
            }
            if (!response.responseKey.empty() &&
                std::find(endpoint.errorResponseKeys.begin(), endpoint.errorResponseKeys.end(), response.responseKey) ==
                endpoint.errorResponseKeys.end()) {
                errors.push_back("endpoint errorResponses key missing from errorResponseKeys: " + operationName);
            }
        }
        for (const auto& shape : endpoint.errorShapes) {
            if (shape != "serviceResult" && shape != "serviceResult" &&
                shape != "serviceResult" && shape != "serviceResult") {
                errors.push_back("endpoint has unsupported errorShape: " + operationName + " " + shape);
            }
        }
        if ((endpoint.requestShape == ApiRequestShape::Query || endpoint.requestShape == ApiRequestShape::JobQuery) &&
            endpoint.queryKeys.empty())
        {
            errors.push_back("query endpoint has no queryKeys: " + operationName);
        }
        if ((endpoint.requestShape == ApiRequestShape::Query || endpoint.requestShape == ApiRequestShape::JobQuery) &&
            endpoint.acceptedQueryKeys.empty())
        {
            errors.push_back("query endpoint has no acceptedQueryKeys: " + operationName);
        }
        if ((endpoint.requestShape != ApiRequestShape::Query && endpoint.requestShape != ApiRequestShape::JobQuery) &&
            !endpoint.queryKeys.empty())
        {
            errors.push_back("non-query endpoint has queryKeys: " + operationName);
        }
        if ((endpoint.requestShape != ApiRequestShape::Query && endpoint.requestShape != ApiRequestShape::JobQuery) &&
            !endpoint.acceptedQueryKeys.empty())
        {
            errors.push_back("non-query endpoint has acceptedQueryKeys: " + operationName);
        }
        for (const auto& key : endpoint.queryKeys) {
            if (std::find(endpoint.acceptedQueryKeys.begin(), endpoint.acceptedQueryKeys.end(), key) ==
                endpoint.acceptedQueryKeys.end()) {
                errors.push_back("acceptedQueryKeys missing query key: " + operationName + " " + key);
            }
        }
        for (const auto& field : endpoint.requiredFields) {
            if (std::find(endpoint.requestFields.begin(), endpoint.requestFields.end(), field) ==
                endpoint.requestFields.end()) {
                errors.push_back("required field is not listed in requestFields: " + operationName + " " + field);
            }
        }

        for (const auto& method : endpoint.methods) {
            if (method != "GET" && method != "POST" && method != "DELETE") {
                errors.push_back("endpoint has unsupported method: " + operationName + " " + method);
                continue;
            }
            const std::string routeKey = method + " " + endpoint.httpPattern;
            if (!routes.insert(routeKey).second) {
                errors.push_back("duplicate API route: " + routeKey);
            }
        }
    }

    return errors;
}

std::vector<std::string> apiFeatureList()
{
    std::vector<std::string> features{"preview-comparison",   "task-history",     "task-resources",
            "preview-quality",      "library-visuals",  "mosaic-plan",
            "mosaic-size-sample",   "mosaic-jobs",      "build-jobs",
            "job-management",       "job-diagnostics",  "job-progress",
            "job-artifacts",        "result-preview",   "interactive-preview",
            "preview-editing",      "inspect",          "database-stats",
            "database-health",      "database-usage",   "database-maintenance",
            "output-format-policy", "jxl-avif-output", "portable-project", "project-render",
            "project-check",        "project-pack",     "local-path-browser"};
    if (smartCropModelsInstalled())
    {
        features.push_back("smart-crop");
        features.push_back("smart-crop-build");
        features.push_back("smart-crop-device-auto");
        if (smartCropCudaAvailable())
        {
            features.push_back("smart-crop-cuda");
        }
        if (smartCropCudaSessionsAvailable())
        {
            features.push_back("smart-crop-cuda-sessions");
        }
#if MOSAICRAFT_SMART_CROP_VULKAN
        features.push_back("smart-crop-vulkan");
        if (smartCropCudaAvailable())
        {
            features.push_back("smart-crop-cuda-vulkan");
        }
#endif
    }
    return features;
}

std::vector<ApiEntryPointMetadata> apiEntryPointMetadata()
{
    return {
        {"cli", "mosaicraft.exe", "command line entry"},
        {"webui", "MosaicraftWebUI.exe", "local Web UI and structured HTTP API entry"}
    };
}
} // namespace mosaicraft
