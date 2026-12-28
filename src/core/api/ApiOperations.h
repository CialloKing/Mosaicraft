#pragma once

#include "core/ApiHandlers.h"

#include <memory>
#include <optional>

namespace mosaicraft::api_detail
{
ApiResponse mosaicPlanResponse(const std::string &body);
ApiResponse mosaicCoverageResponse(const std::string &body, JobManager *jobs = nullptr);
ApiResponse browseLocalPaths(const std::string &body);

ApiResponse previewQuality(const std::string &body, JobManager &jobs);
ApiResponse submitPreview(const std::string &body, JobManager &jobs);
ApiResponse getPreview(const std::string &id, JobManager &jobs);
ApiResponse previewRecommendations(const ApiRequest &request, JobManager &jobs);
ApiResponse browsePreviewLibrary(const ApiRequest &request, JobManager &jobs);
ApiResponse previewImage(const ApiRequest &request, JobManager &jobs);
std::optional<ApiResponse> applyPreviewEdits(const nlohmann::json &edits,
                                             std::shared_ptr<const MosaicSelection> &selection);
ApiResponse pinComparison(const std::string &body, JobManager &jobs);
ApiResponse submitComparison(const std::string &body, JobManager &jobs);

ApiResponse openCatalog(const std::string &body);
ApiResponse readCatalog(const ApiRequest &request);
ApiResponse submitDatabaseJob(const std::string &body, JobManager &jobs);
} // namespace mosaicraft::api_detail
