#pragma once

#include "core/ApiHandlers.h"
#include "core/ApiJson.h"
#include "core/MosaicPlanning.h"

namespace mosaicraft::api_detail
{
inline ApiResponse resultResponse(int status, const ServiceResult& result)
{
    return {status, serviceResultToJson(result)};
}

inline nlohmann::json byteRangeJson(const ByteRange &range)
{
    return {{"low", range.low}, {"high", range.high}};
}

inline ApiResponse badRequest(const std::string& error)
{
    return resultResponse(400, ServiceResult::failure(1, error));
}

inline ApiResponse badRequest(const RequestError &error)
{
    RuntimeContext runtime(false);
    return resultResponse(
        400, runtimeResult(runtimeFailure(runtime, 1, error.message, "invalid_argument", error.field), runtime));
}

inline ApiResponse internalError(const std::string& error)
{
    return resultResponse(500, ServiceResult::failure(1, error));
}

inline bool hasString(const nlohmann::json& body, const char* key)
{
    return body.contains(key) && body[key].is_string();
}

inline ApiResponse previewConflict(const std::string &message)
{
    return resultResponse(409, ServiceResult::failure(1, message, "preview_stale", "previewId"));
}

inline ApiResponse previewNotFound()
{
    return resultResponse(404, ServiceResult::failure(1, "preview is unavailable", "preview_unavailable"));
}

inline ApiResponse previewImageNotFound()
{
    return resultResponse(404, ServiceResult::failure(1, "preview image is unavailable", "preview_image_unavailable"));
}
} // namespace mosaicraft::api_detail
