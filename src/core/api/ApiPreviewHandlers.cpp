#include "core/ApiHandlers.h"
#include "core/ApiJson.h"
#include "ApiOperations.h"
#include "ApiResponses.h"
#include "core/Base64.h"
#include "core/PreviewEvaluation.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#include <opencv2/imgproc.hpp>

namespace mosaicraft::api_detail
{
namespace
{
std::string pngDataUrl(const std::vector<unsigned char> &bytes)
{
    return encodeBase64(bytes, "data:image/png;base64,");
}
} // namespace

ApiResponse previewQuality(const std::string &body, JobManager &jobs)
{
    const auto input = nlohmann::json::parse(body, nullptr, false);
    if (!input.is_object() || !hasString(input, "previewId") || !input.contains("positions") ||
        !input["positions"].is_array() || (input.contains("explain") && !input["explain"].is_boolean()))
    {
        return badRequest("quality requires a preview ID and a positions array");
    }
    const bool explain = input.value("explain", false);
    const auto &positions = input["positions"];
    if (positions.empty() || positions.size() > (explain ? 1 : 512))
    {
        return badRequest("too many positions for one quality request");
    }
    PreviewSnapshot preview;
    if (!jobs.getPreview(input["previewId"].get<std::string>(), preview) || !preview.selection)
    {
        return previewConflict("preview expired");
    }
    const auto &selection = *preview.selection;
    std::vector<PreviewProbe> probes;
    probes.reserve(positions.size());
    for (const auto &position : positions)
    {
        if (!position.is_object() || !position.contains("position") || !position["position"].is_number_unsigned() ||
            position["position"] >= selection.imageIds.size())
        {
            return badRequest("invalid tile position");
        }
        PreviewProbe probe{position["position"].get<size_t>()};
        if (position.contains("imageId"))
        {
            if (!position["imageId"].is_number_unsigned() || position["imageId"] > INT_MAX || !hasString(position, "version"))
            {
                return badRequest("invalid tile replacement");
            }
            probe.replacement = position["imageId"].get<int>();
            const auto *entry = selection.catalog ? selection.catalog->find(probe.replacement) : nullptr;
            const auto asset = entry ? previewAsset(*entry) : PreviewAsset{};
            if (!asset.available || asset.version() != position["version"].get_ref<const std::string &>())
            {
                return previewConflict("replacement image changed");
            }
        }
        probes.push_back(probe);
    }
    std::vector<PreviewTileScore> scores;
    // 同步评分没有独立作业，关闭预览也应停止正在进行的取格和解码。
    RuntimeContext runtime(false, {}, {}, preview.canceled.get());
    try
    {
        const auto result = evaluatePreview(preview.request, selection, probes, explain, scores, &runtime);
        runtime.checkCanceled();
        if (!result.ok)
        {
            return resultResponse(result.runtime.diagnostic.code == "preview_stale" ? 409 : 400, result);
        }
    }
    catch (const std::runtime_error &)
    {
        if (runtime.cancellationRequested())
        {
            return previewConflict("preview expired");
        }
        throw;
    }
    auto rows = nlohmann::json::array();
    for (const auto &score : scores)
    {
        nlohmann::json row{{"position", score.position}, {"imageId", score.imageId},
                           {"score", score.score ? nlohmann::json(*score.score) : nlohmann::json(nullptr)}};
        if (explain)
        {
            row["target"] = pngDataUrl(score.targetPng);
            row["manual"] = probes.front().replacement != 0;
            auto &candidates = row["candidates"] = nlohmann::json::array();
            for (const auto &candidate : score.candidates)
            {
                candidates.push_back({{"imageId", candidate.imageId}, {"score", candidate.score},
                                      {"features", candidate.features}});
            }
            if (!probes.front().replacement && score.position < selection.decisions.size())
            {
                const auto &decision = selection.decisions[score.position];
                if (decision.rank && !score.candidates.empty())
                {
                    row["decision"] = {{"rank", decision.rank}, {"topN", decision.topN},
                                       {"neighborPenalty", decision.neighborPenalty},
                                       {"reusePenalty", score.candidates.front().useCount * preview.request.config.usePenalty}};
                }
            }
        }
        rows.push_back(std::move(row));
    }
    return {200, apiOkJson("quality", std::move(rows))};
}

ApiResponse submitPreview(const std::string &body, JobManager &jobs)
{
    const auto payload = nlohmann::json::parse(body, nullptr, false);
    if (!payload.is_object() || payload.size() != 2 || !payload.contains("request") ||
        !payload.contains("seed") || !payload["seed"].is_number_unsigned() ||
        payload["seed"].get<uint64_t>() > UINT32_MAX)
    {
        return badRequest("preview requires request and a uint32 seed");
    }
    MosaicRequest request;
    RequestError error;
    if (!parseMosaicRequestJson(payload["request"].dump(), request, error))
    {
        return badRequest(error);
    }
    try
    {
        const auto id = jobs.submitPreview(std::move(request), payload["seed"].get<uint32_t>());
        return {202, apiOkJson("preview", {{"id", id}, {"state", "queued"}})};
    }
    catch (const std::exception &exception)
    {
        return internalError(exception.what());
    }
}

ApiResponse getPreview(const std::string &id, JobManager &jobs)
{
    PreviewSnapshot snapshot;
    if (!jobs.getPreview(id, snapshot))
    {
        return previewNotFound();
    }
    nlohmann::json body{{"id", snapshot.id},
                        {"state", jobStateName(snapshot.state)},
                        {"seed", snapshot.seed},
                        {"effectiveSeed", snapshot.effectiveSeed()},
                        {"progress", progressToJson(snapshot.progress)}};
    body["runtime"] = runtimeSnapshotToJson(snapshot.result.runtime).at("runtime");
    if (snapshot.state == JobState::Failed)
    {
        body["result"] = serviceResultToJson(snapshot.result);
    }
    if (snapshot.fileSample)
    {
        const auto &sample = *snapshot.fileSample;
        body["fileSample"] = {{"bytes", byteRangeJson(sample.bytes)}, {"regions", sample.regions}, {"pixels", sample.pixels}};
    }
    if (snapshot.comparison)
    {
        const auto &value = *snapshot.comparison;
        const auto score = [&](double number) { return value.compared ? nlohmann::json(number) : nlohmann::json(nullptr); };
        body["comparison"] = {{"compared", value.compared}, {"changed", value.changed},
            {"a", {{"matched", value.matchedA}, {"unique", value.uniqueA}, {"mean", score(value.meanA)},
                    {"p90", score(value.p90A)}, {"image", pngDataUrl(value.imageA)}}},
            {"b", {{"matched", value.matchedB}, {"unique", value.uniqueB}, {"mean", score(value.meanB)},
                    {"p90", score(value.p90B)}, {"image", pngDataUrl(value.imageB)}}},
            {"mapColumns", value.mapColumns}, {"mapRows", value.mapRows}, {"changedMap", value.changedMap}};
    }
    if (snapshot.selection)
    {
        const auto &selection = *snapshot.selection;
        body["columns"] = selection.columns;
        body["rows"] = selection.rows;
        body["featureWidth"] = selection.featureWidth;
        body["featureHeight"] = selection.featureHeight;
        body["matchTile"] = {snapshot.request.config.tileW, snapshot.request.config.tileH};
        body["referenceSize"] = {selection.referenceSize.width, selection.referenceSize.height};
        if (selection.referencePixels)
        {
            body["referenceTileSize"] = 512;
        }
        body["featureBackend"] = selection.featureBackend;
        body["scoreBackend"] = selection.scoreBackend;
        body["fallbackReason"] = snapshot.result.runtime.fallbackReason;
        body["editKey"] = selection.editKey;
        body["imageIds"] = selection.imageIds;
        body["missing"] = snapshot.result.runtime.failed;
        body["metrics"] = snapshot.result.runtime.metrics;
        auto &versions = body["assetVersions"] = nlohmann::json::object();
        for (const auto &[imageId, asset] : selection.assets)
        {
            versions[std::to_string(imageId)] = asset.version();
        }
    }
    return {200, apiOkJson("preview", std::move(body))};
}

std::optional<ApiResponse> applyPreviewEdits(const nlohmann::json &edits,
                                             std::shared_ptr<const MosaicSelection> &selection)
{
    if (!edits.is_array() || !selection || !selection->catalog || edits.size() > selection->indices.size())
    {
        return badRequest("previewEdits requires a preview and an array of tile replacements");
    }
    if (edits.empty())
    {
        return {};
    }
    auto updated = std::make_shared<MosaicSelection>(*selection);
    std::unordered_set<size_t> seen;
    for (const auto &edit : edits)
    {
        if (!edit.is_object() || edit.size() != 3 || !edit.contains("position") || !edit.contains("imageId") ||
            !hasString(edit, "version") || !edit["position"].is_number_unsigned() ||
            !edit["imageId"].is_number_unsigned())
        {
            return badRequest("preview edit requires position, imageId and version");
        }
        const auto position = edit["position"].get<uint64_t>();
        const auto imageId = edit["imageId"].get<uint64_t>();
        if (position > SIZE_MAX || imageId > INT_MAX || !seen.insert(static_cast<size_t>(position)).second)
        {
            return badRequest("invalid or repeated preview edit");
        }
        switch (updated->replaceAsset(static_cast<size_t>(position), static_cast<int>(imageId),
                                      edit["version"].get_ref<const std::string &>()))
        {
        case PreviewEditResult::InvalidPosition:
        case PreviewEditResult::InvalidImageId:
            return badRequest("invalid or repeated preview edit");
        case PreviewEditResult::UnknownImage:
            return badRequest("replacement image is not in the preview library");
        case PreviewEditResult::StaleAsset:
            return previewConflict("replacement image changed; select it again after refreshing");
        case PreviewEditResult::Applied:
        case PreviewEditResult::Unchanged:
            break;
        }
    }
    selection = std::move(updated);
    return {};
}

ApiResponse pinComparison(const std::string &body, JobManager &jobs)
{
    const auto payload = nlohmann::json::parse(body, nullptr, false);
    if (!payload.is_object() || !hasString(payload, "slot") || !hasString(payload, "previewId") ||
        (payload["slot"] != "A" && payload["slot"] != "B"))
    {
        return badRequest("pin requires slot A or B and a previewId");
    }
    return jobs.pinPreview(payload["slot"] == "A" ? 0 : 1, payload["previewId"].get<std::string>())
        ? ApiResponse{200, apiOkJson()} : previewConflict("preview expired");
}

ApiResponse submitComparison(const std::string &body, JobManager &jobs)
{
    const auto payload = nlohmann::json::parse(body, nullptr, false);
    if (!payload.is_object() || !payload.contains("a") || !payload.contains("b") ||
        !payload["a"].is_object() || !payload["b"].is_object() ||
        !hasString(payload["a"], "previewId") || !hasString(payload["b"], "previewId"))
    {
        return badRequest("comparison requires two previews");
    }
    PreviewSnapshot a, b;
    if (!jobs.getPreview(payload["a"]["previewId"].get<std::string>(), a) || !a.selection ||
        !jobs.getPreview(payload["b"]["previewId"].get<std::string>(), b) || !b.selection)
    {
        return previewConflict("comparison preview expired");
    }
    if (a.selection->editKey != b.selection->editKey || a.selection->dbPath != b.selection->dbPath ||
        a.selection->targetVersion != b.selection->targetVersion || a.selection->libraryVersion != b.selection->libraryVersion ||
        a.selection->columns != b.selection->columns || a.selection->rows != b.selection->rows)
    {
        return previewConflict("comparison needs the same target, library and grid");
    }
    if (a.effectiveSeed() != b.effectiveSeed())
    {
        return previewConflict("comparison needs the same effective random seed");
    }
    if (payload["a"].contains("previewEdits"))
    {
        if (auto error = applyPreviewEdits(payload["a"]["previewEdits"], a.selection))
        {
            return std::move(*error);
        }
    }
    if (payload["b"].contains("previewEdits"))
    {
        if (auto error = applyPreviewEdits(payload["b"]["previewEdits"], b.selection))
        {
            return std::move(*error);
        }
    }
    const auto id = jobs.submitPreview(std::move(a.request), a.seed, std::move(a.selection), std::move(b.selection));
    return {202, apiOkJson("preview", {{"id", id}, {"state", "queued"}})};
}
} // namespace mosaicraft::api_detail
