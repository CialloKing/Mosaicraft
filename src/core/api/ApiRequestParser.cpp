#include "ApiRequestParser.h"
#include "ApiRequestFields.h"
#include "core/runtime/NumericParsing.h"
#include "core/app/RequestValidation.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace mosaicraft
{
using namespace api_fields;

bool parseProjectRequestJson(const std::string &body, ApiOperation operation, ProjectRequest &request,
                             RequestError &error)
{
    json fields;
    if (!parseJsonObject(body, fields, error) || !validateFields(fields, operation, error))
    {
        return false;
    }
    try
    {
        if (!fields.contains("projectPath") || !fields["projectPath"].is_string() ||
            fields["projectPath"].get<std::string>().empty())
        {
            throw std::invalid_argument("projectPath is required");
        }
        request.projectPath = fields["projectPath"];
        for (const auto &flag : {"deep", "overwrite", "resourceMonitor"})
        {
            if (fields.contains(flag) && !fields[flag].is_boolean())
            {
                throw std::invalid_argument(std::string(flag) + " must be a boolean");
            }
        }
        request.deep = fields.value("deep", false);
        request.overwrite = fields.value("overwrite", false);
        request.resourceMonitor = fields.value("resourceMonitor", false);
        if (fields.contains("outputPath"))
        {
            request.outputPath = fields["outputPath"].get<std::string>();
        }
        if ((operation == ApiOperation::SubmitRenderJob || operation == ApiOperation::SubmitProjectPackJob) &&
            request.outputPath.empty())
        {
            throw std::invalid_argument("outputPath is required");
        }
        if (operation != ApiOperation::SubmitRenderJob)
        {
            return true;
        }
        json config = fields;
        config.erase("projectPath");
        config.erase("deep");
        config["inputPath"] = "target.png";
        if (!config.contains("outputMode"))
        {
            const auto suffix = std::filesystem::u8path(request.outputPath).extension().u8string();
            const auto extension = detail::normalizeOutputFormat(suffix.empty() ? "" : suffix.substr(1));
            if (!detail::isSingleImageFormat(extension))
            {
                throw std::invalid_argument("outputMode is required without a recognized image suffix");
            }
            config["outputMode"] = "image";
        }
        MosaicRequest parsed;
        if (!parseMosaicRequestJson(config.dump(), parsed, error))
        {
            return false;
        }
        request.config = parsed.config;
        request.outputTileExplicit = fields.contains("nativeTileW") || fields.contains("nativeTileH");
        if (request.outputTileExplicit && (!fields.contains("nativeTileW") || !fields.contains("nativeTileH")))
        {
            throw std::invalid_argument("nativeTileW and nativeTileH must be provided together");
        }
        request.blendExplicit = fields.contains("overlayStrength");
        return true;
    }
    catch (const std::exception &exception)
    {
        error = exception.what();
        return false;
    }
}

bool parseMosaicRequestJson(const std::string &body, MosaicRequest &request, std::string &error)
{
    RequestError detail;
    const bool ok = parseMosaicRequestJson(body, request, detail);
    error = detail.message;
    return ok;
}

bool parseBuildRequestJson(const std::string &body, BuildRequest &request, std::string &error)
{
    RequestError detail;
    const bool ok = parseBuildRequestJson(body, request, detail);
    error = detail.message;
    return ok;
}

bool applyDatabaseRequestJson(const std::string &body, DatabaseRequest &request, std::string &error)
{
    RequestError detail;
    const bool ok = applyDatabaseRequestJson(body, request, detail);
    error = detail.message;
    return ok;
}

bool applyDatabaseUsageRequestJson(const std::string &body, DatabaseUsageRequest &request, std::string &error)
{
    RequestError detail;
    const bool ok = applyDatabaseUsageRequestJson(body, request, detail);
    error = detail.message;
    return ok;
}

bool applyDatabaseUsageExportRequestJson(const std::string &body, DatabaseUsageExportRequest &request,
                                         std::string &error)
{
    RequestError detail;
    const bool ok = applyDatabaseUsageExportRequestJson(body, request, detail);
    error = detail.message;
    return ok;
}

bool applyDatabasePurgeRequestJson(const std::string &body, DatabasePurgeRequest &request, std::string &error)
{
    RequestError detail;
    const bool ok = applyDatabasePurgeRequestJson(body, request, detail);
    error = detail.message;
    return ok;
}

bool applyInspectRequestJson(const std::string &body, InspectRequest &request, std::string &error)
{
    RequestError detail;
    const bool ok = applyInspectRequestJson(body, request, detail);
    error = detail.message;
    return ok;
}

bool parseDatabaseRequestApi(const ApiQueryParams &query, const std::string &body, DatabaseRequest &request,
                             std::string &error)
{
    RequestError detail;
    const bool ok = parseDatabaseRequestApi(query, body, request, detail);
    error = detail.message;
    return ok;
}

bool parseDatabaseUsageRequestApi(const ApiQueryParams &query, const std::string &body, DatabaseUsageRequest &request,
                                  std::string &error)
{
    RequestError detail;
    const bool ok = parseDatabaseUsageRequestApi(query, body, request, detail);
    error = detail.message;
    return ok;
}

bool parseDatabaseUsageExportRequestApi(const ApiQueryParams &query, const std::string &body,
                                        DatabaseUsageExportRequest &request, std::string &error)
{
    RequestError detail;
    const bool ok = parseDatabaseUsageExportRequestApi(query, body, request, detail);
    error = detail.message;
    return ok;
}

bool parseDatabasePurgeRequestApi(const ApiQueryParams &query, const std::string &body, DatabasePurgeRequest &request,
                                  std::string &error)
{
    RequestError detail;
    const bool ok = parseDatabasePurgeRequestApi(query, body, request, detail);
    error = detail.message;
    return ok;
}

bool parseInspectRequestApi(const ApiQueryParams &query, const std::string &body, InspectRequest &request,
                            std::string &error)
{
    RequestError detail;
    const bool ok = parseInspectRequestApi(query, body, request, detail);
    error = detail.message;
    return ok;
}
} // namespace mosaicraft
