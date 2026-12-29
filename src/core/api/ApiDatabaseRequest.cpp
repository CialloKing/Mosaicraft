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

namespace
{
bool validateQuery(const ApiQueryParams &query, const std::string &body, ApiOperation operation, RequestError &error)
{
    json values;
    if (!parseJsonObject(body, values, error))
    {
        return false;
    }
    for (const auto &endpoint : apiEndpointMetadata())
    {
        if (endpoint.operation != operation)
        {
            continue;
        }
        for (const auto &item : query)
        {
            if (std::find(endpoint.acceptedQueryKeys.begin(), endpoint.acceptedQueryKeys.end(), item.first) == endpoint.acceptedQueryKeys.end() || values.contains(item.first))
            {
                error.field = item.first;
                error = "unknown or repeated parameter: " + item.first;
                return false;
            }
        }
        return true;
    }
    return false;
}

bool hasQuery(const ApiQueryParams &query, const std::string &key)
{
    return query.find(key) != query.end();
}

std::string getQuery(const ApiQueryParams &query, const std::string &key)
{
    auto it = query.find(key);
    return it == query.end() ? std::string() : it->second;
}

bool getQueryField(const ApiQueryParams &query, const std::string &field, std::string &out)
{
    for (const auto &key : keysFor(field))
    {
        if (hasQuery(query, key))
        {
            out = getQuery(query, key);
            return true;
        }
    }
    return false;
}

bool getQueryBool(const ApiQueryParams &query, const std::string &field,
                  bool defaultForPresence, bool &out, RequestError &error)
{
    std::string value;
    if (!getQueryField(query, field, value))
    {
        return false;
    }
    if (value == "true")
    {
        out = true;
        return true;
    }
    if (value == "false")
    {
        out = false;
        return true;
    }
    error.field = field;
    error = field + " must be a boolean";
    return false;
}

bool getQueryInt(const ApiQueryParams &query, const std::string &field, int &out,
                 RequestError &error)
{
    std::string value;
    if (!getQueryField(query, field, value))
    {
        return false;
    }
    if (!parseStrictInt(value, out))
    {
        error.field = field;
        error = field + " must be a number";
        return false;
    }
    return true;
}
} // namespace

bool applyDatabaseRequestJson(const std::string &body, DatabaseRequest &request, RequestError &error,
                              ApiOperation operation)
{
    json values;
    if (!parseJsonObject(body, values, error))
    {
        return false;
    }

    std::string text;
    if (!validateFields(values, operation, error))
    {
        return false;
    }
    if (getStringField(values, keysFor("dbPath"), text, error))
    {
        request.dbPath = text;
    }
    bool deep = false;
    if (getBoolField(values, {"deep"}, deep, error))
    {
        request.deep = deep;
    }
    getBoolField(values, {"dimensionsOnly"}, request.dimensionsOnly, error);
    getIntField(values, {"neutralChroma"}, request.neutralChroma, error);
    return error.empty() && requireIntBetween("neutralChroma", request.neutralChroma,
        ColorDistribution::minNeutralChroma, ColorDistribution::chromaLimits[0], error);
}

bool applyDatabaseUsageRequestJson(const std::string &body, DatabaseUsageRequest &request, RequestError &error)
{
    json values;
    if (!parseJsonObject(body, values, error))
    {
        return false;
    }

    std::string text;
    int intValue = 0;
    bool boolValue = false;
    if (!validateFields(values, ApiOperation::DatabaseUsage, error))
    {
        return false;
    }
    if (getStringField(values, keysFor("dbPath"), text, error))
    {
        request.dbPath = text;
    }
    if (getIntField(values, keysFor("limit"), intValue, error))
    {
        if (!requireIntAtLeast("limit", intValue, 0, error))
        {
            return false;
        }
        request.limit = intValue;
    }
    if (getBoolField(values, keysFor("showUnused"), boolValue, error))
    {
        request.showUnused = boolValue;
    }
    if (getStringField(values, {"sort"}, text, error))
    {
        if (text != "targets" && text != "tiles")
        {
            error = "sort must be targets or tiles";
            return false;
        }
        request.sortByTiles = text == "tiles";
    }
    return error.empty();
}

bool applyDatabaseUsageExportRequestJson(const std::string &body, DatabaseUsageExportRequest &request,
                                         RequestError &error)
{
    json values;
    if (!parseJsonObject(body, values, error))
    {
        return false;
    }

    std::string text;
    bool boolValue = false;
    if (!validateFields(values, ApiOperation::DatabaseUsageExport, error))
    {
        return false;
    }
    if (getStringField(values, keysFor("dbPath"), text, error))
    {
        request.dbPath = text;
    }
    if (getStringField(values, keysFor("outputDir"), text, error))
    {
        request.outputDir = text;
    }
    if (getBoolField(values, keysFor("confirm"), boolValue, error))
    {
        request.confirm = boolValue;
    }
    if (getStringField(values, {"selection"}, text, error))
    {
        if (text != "used" && text != "unused" && text != "all")
        {
            error = "selection must be used, unused or all";
            return false;
        }
        request.selection = text;
    }
    return error.empty();
}

bool applyDatabasePurgeRequestJson(const std::string &body, DatabasePurgeRequest &request, RequestError &error)
{
    json values;
    if (!parseJsonObject(body, values, error))
    {
        return false;
    }

    std::string text;
    bool boolValue = false;
    if (!validateFields(values, ApiOperation::DatabasePurge, error))
    {
        return false;
    }
    if (getStringField(values, keysFor("dbPath"), text, error))
    {
        request.dbPath = text;
    }
    if (getBoolField(values, keysFor("dryRun"), boolValue, error))
    {
        request.dryRun = boolValue;
    }
    if (getBoolField(values, keysFor("confirm"), boolValue, error))
    {
        request.confirm = boolValue;
    }
    return error.empty();
}

bool applyInspectRequestJson(const std::string &body, InspectRequest &request, RequestError &error)
{
    json values;
    if (!parseJsonObject(body, values, error))
    {
        return false;
    }

    std::string text;
    if (!validateFields(values, ApiOperation::Inspect, error))
    {
        return false;
    }
    if (getStringField(values, keysFor("imagePath"), text, error))
    {
        request.imagePath = text;
    }
    if (getStringField(values, keysFor("dbPath"), text, error))
    {
        request.dbPath = text;
    }
    return error.empty();
}

bool parseDatabaseRequestApi(const ApiQueryParams &query, const std::string &body, DatabaseRequest &request,
                             RequestError &error, ApiOperation operation)
{
    if (!validateQuery(query, body, operation, error))
    {
        return false;
    }
    std::string text;
    if (getQueryField(query, "dbPath", text))
    {
        request.dbPath = text;
    }
    bool deep = false;
    if (getQueryBool(query, "deep", false, deep, error))
    {
        request.deep = deep;
    }
    getQueryBool(query, "dimensionsOnly", false, request.dimensionsOnly, error);
    getQueryInt(query, "neutralChroma", request.neutralChroma, error);
    return applyDatabaseRequestJson(body, request, error, operation);
}

bool parseDatabaseUsageRequestApi(const ApiQueryParams &query, const std::string &body, DatabaseUsageRequest &request,
                                  RequestError &error)
{
    if (!validateQuery(query, body, ApiOperation::DatabaseUsage, error))
    {
        return false;
    }
    std::string text;
    int intValue = 0;
    bool boolValue = false;
    if (getQueryField(query, "dbPath", text))
    {
        request.dbPath = text;
    }
    if (getQueryInt(query, "limit", intValue, error))
    {
        if (!requireIntAtLeast("limit", intValue, 0, error))
        {
            return false;
        }
        request.limit = intValue;
    }
    if (!error.empty())
    {
        return false;
    }
    if (getQueryBool(query, "showUnused", false, boolValue, error))
    {
        request.showUnused = boolValue;
    }
    if (!error.empty())
    {
        return false;
    }
    if (getQueryField(query, "sort", text))
    {
        if (text != "targets" && text != "tiles")
        {
            error = "sort must be targets or tiles";
            return false;
        }
        request.sortByTiles = text == "tiles";
    }
    return applyDatabaseUsageRequestJson(body, request, error);
}

bool parseDatabaseUsageExportRequestApi(const ApiQueryParams &query, const std::string &body,
                                        DatabaseUsageExportRequest &request, RequestError &error)
{
    if (!validateQuery(query, body, ApiOperation::DatabaseUsageExport, error))
    {
        return false;
    }
    std::string text;
    bool boolValue = false;
    if (getQueryField(query, "dbPath", text))
    {
        request.dbPath = text;
    }
    if (getQueryField(query, "outputDir", text))
    {
        request.outputDir = text;
    }
    if (getQueryBool(query, "confirm", false, boolValue, error))
    {
        request.confirm = boolValue;
    }
    if (!error.empty())
    {
        return false;
    }
    if (getQueryField(query, "selection", text))
    {
        if (text != "used" && text != "unused" && text != "all")
        {
            error = "selection must be used, unused or all";
            return false;
        }
        request.selection = text;
    }
    return applyDatabaseUsageExportRequestJson(body, request, error);
}

bool parseDatabasePurgeRequestApi(const ApiQueryParams &query, const std::string &body, DatabasePurgeRequest &request,
                                  RequestError &error)
{
    if (!validateQuery(query, body, ApiOperation::DatabasePurge, error))
    {
        return false;
    }
    std::string text;
    bool boolValue = false;
    if (getQueryField(query, "dbPath", text))
    {
        request.dbPath = text;
    }
    if (getQueryBool(query, "dryRun", true, boolValue, error))
    {
        request.dryRun = boolValue;
    }
    if (!error.empty())
    {
        return false;
    }
    if (getQueryBool(query, "confirm", false, boolValue, error))
    {
        request.confirm = boolValue;
    }
    if (!error.empty())
    {
        return false;
    }
    return applyDatabasePurgeRequestJson(body, request, error);
}

bool parseInspectRequestApi(const ApiQueryParams &query, const std::string &body, InspectRequest &request,
                            RequestError &error)
{
    if (!validateQuery(query, body, ApiOperation::Inspect, error))
    {
        return false;
    }
    std::string text;
    if (getQueryField(query, "imagePath", text))
    {
        request.imagePath = text;
    }
    if (getQueryField(query, "dbPath", text))
    {
        request.dbPath = text;
    }
    return applyInspectRequestJson(body, request, error);
}
} // namespace mosaicraft
