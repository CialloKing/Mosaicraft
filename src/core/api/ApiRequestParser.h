#pragma once

#include "ApiMetadata.h"
#include "core/library/BuildService.h"
#include "core/library/DatabaseService.h"
#include "core/library/InspectService.h"
#include "core/mosaic/MosaicService.h"
#include "core/project/ProjectService.h"
#include "json.hpp"

#include <string>
#include <unordered_map>

namespace mosaicraft
{

bool parseProjectRequestJson(const std::string &body, ApiOperation operation, ProjectRequest &request,
                             RequestError &error);

using ApiQueryParams = std::unordered_map<std::string, std::string>;

bool readAvifOptions(const nlohmann::json &values, AvifEncodingOptions &options, RequestError &error);

bool parseMosaicRequestJson(const std::string &body, MosaicRequest &request, std::string &error);

bool parseBuildRequestJson(const std::string &body, BuildRequest &request, std::string &error);

bool applyDatabaseRequestJson(const std::string &body, DatabaseRequest &request, std::string &error);

bool applyDatabaseUsageRequestJson(const std::string &body, DatabaseUsageRequest &request, std::string &error);

bool applyDatabaseUsageExportRequestJson(const std::string &body, DatabaseUsageExportRequest &request,
                                         std::string &error);

bool applyDatabasePurgeRequestJson(const std::string &body, DatabasePurgeRequest &request, std::string &error);

bool applyInspectRequestJson(const std::string &body, InspectRequest &request, std::string &error);

bool parseDatabaseRequestApi(const ApiQueryParams &query, const std::string &body, DatabaseRequest &request,
                             std::string &error);

bool parseDatabaseUsageRequestApi(const ApiQueryParams &query, const std::string &body, DatabaseUsageRequest &request,
                                  std::string &error);

bool parseDatabaseUsageExportRequestApi(const ApiQueryParams &query, const std::string &body,
                                        DatabaseUsageExportRequest &request, std::string &error);

bool parseDatabasePurgeRequestApi(const ApiQueryParams &query, const std::string &body, DatabasePurgeRequest &request,
                                  std::string &error);

bool parseInspectRequestApi(const ApiQueryParams &query, const std::string &body, InspectRequest &request,
                            std::string &error);

bool parseMosaicRequestJson(const std::string &body, MosaicRequest &request, RequestError &error);

bool parseBuildRequestJson(const std::string &body, BuildRequest &request, RequestError &error);

bool applyDatabaseRequestJson(const std::string &body, DatabaseRequest &request, RequestError &error,
                              ApiOperation operation = ApiOperation::DatabaseStats);

bool applyDatabaseUsageRequestJson(const std::string &body, DatabaseUsageRequest &request, RequestError &error);

bool applyDatabaseUsageExportRequestJson(const std::string &body, DatabaseUsageExportRequest &request,
                                         RequestError &error);

bool applyDatabasePurgeRequestJson(const std::string &body, DatabasePurgeRequest &request, RequestError &error);

bool applyInspectRequestJson(const std::string &body, InspectRequest &request, RequestError &error);

bool parseDatabaseRequestApi(const ApiQueryParams &query, const std::string &body, DatabaseRequest &request,
                             RequestError &error, ApiOperation operation = ApiOperation::DatabaseStats);

bool parseDatabaseUsageRequestApi(const ApiQueryParams &query, const std::string &body, DatabaseUsageRequest &request,
                                  RequestError &error);

bool parseDatabaseUsageExportRequestApi(const ApiQueryParams &query, const std::string &body,
                                        DatabaseUsageExportRequest &request, RequestError &error);

bool parseDatabasePurgeRequestApi(const ApiQueryParams &query, const std::string &body, DatabasePurgeRequest &request,
                                  RequestError &error);

bool parseInspectRequestApi(const ApiQueryParams &query, const std::string &body, InspectRequest &request,
                            RequestError &error);

} // namespace mosaicraft
