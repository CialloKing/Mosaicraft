#include "EditorSession.h"
#include "EditorFrame.h"
#include "core/library/storage/Database.h"
#include "core/image/ImageFile.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/library/storage/LibraryAccess.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/mosaic/MosaicSelection.h"
#include "PreviewCandidates.h"
#include "PreviewEvaluation.h"
#include "core/app/RequestValidation.h"
#include "core/output/TileCompositor.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"
#include "third_party/picosha2/picosha2.h"

#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <future>
#include <limits>
#include <mutex>
#include <random>
#include <stdexcept>
#include <utility>

namespace mosaicraft
{
using namespace editor_detail;

namespace
{
std::array<FileStamp, 3> inputStamps(const MosaicRequest &request, const MosaicSelection &selection)
{
    return {fileStamp(request.inputPath), fileStamp(selection.dbPath), fileStamp(selection.dbPath + "-wal")};
}

void requirePosition(size_t position, const MosaicSelection &selection)
{
    if (position >= selection.indices.size())
    {
        throw std::invalid_argument("invalid tile position");
    }
}

void replaceAsset(MosaicSelection &selection, const EditorEdit &edit)
{
    switch (selection.replaceAsset(edit.position, edit.imageId, edit.version))
    {
    case PreviewEditResult::Applied:
    case PreviewEditResult::Unchanged:
        return;
    case PreviewEditResult::InvalidPosition:
        throw std::invalid_argument("invalid tile position");
    case PreviewEditResult::InvalidImageId:
        throw std::invalid_argument("invalid replacement image ID");
    default:
        throw std::invalid_argument("replacement image changed or is unavailable");
    }
}
} // namespace

struct EditorSession::State
{
    MosaicRequest request;
    MosaicSelection selection;
    PreviewWorkspace workspace;
    std::array<FileStamp, 3> sources{};
    std::string layout;
    std::vector<EditorEdit> edits;
    // 记住被覆盖的自动选择，包括原先没有候选的格子。
    std::unordered_map<size_t, std::pair<int, int>> automatic;
    int document = -1;
    bool workspaceCurrent = false;
    EditorFrame frame;

    void publish(EditorPreviewResult &result, const MosaicSelection &selection, EditorFrame &frame,
                 const std::string &layout, uint32_t seed, RuntimeContext &runtime)
    {
        result.overview = std::make_shared<const cv::Mat>(frame.image);
        if (selection.referencePixels && !selection.referencePixels->resident().empty())
        {
            result.reference = std::make_shared<const cv::Mat>(selection.referencePixels->resident());
        }
        else
        {
            result.referenceSource = selection.referencePixels;
        }
        result.raster = frame.raster;
        result.detailTiles = std::move(frame.detailTiles);
        result.snapshot = frame.raster->file.parent_path();
        result.seed = seed;
        result.columns = selection.columns;
        result.rows = selection.rows;
        result.tileWidth = frame.tileSize.width;
        result.tileHeight = frame.tileSize.height;
        result.cells = frame.cells;
        result.imageIds = selection.imageIds;
        result.tiles = frame.tiles;
        result.layout = layout;
        result.status = runtimeResult(std::move(result.status), runtime);
    }

    void requirePreview() const
    {
        if (!frame.raster)
        {
            throw std::invalid_argument("generate a preview first");
        }
    }

    bool sourcesCurrent()
    {
        const auto current = inputStamps(request, selection);
        if (current != sources)
        {
            if (!MosaicEngine::selectionCurrent(request.inputPath, selection.dbPath, request.config, selection))
            {
                return false;
            }
            sources = current;
        }
        return true;
    }

    bool canReuseSelection(const EditorPreviewRequest &input) const
    {
        const auto &a = input.mosaic.config;
        const auto &b = request.config;
        const bool same = frame.raster && document >= 0 && document == input.document &&
            request.inputPath == input.mosaic.inputPath && request.dbPath == input.mosaic.dbPath &&
            a.seed == b.seed && a.threads == b.threads && MosaicEngine::matchingKey(a) == selection.matchingKey &&
            a.outputTileExplicit == b.outputTileExplicit && (input.edits.empty() || input.layout == layout);
        const bool changed = a.nativeTileW != b.nativeTileW || a.nativeTileH != b.nativeTileH ||
            a.overlayStrength != b.overlayStrength;
        if (!same || !changed || input.edits.size() != edits.size() ||
            !std::equal(input.edits.begin(), input.edits.end(), edits.begin(), [](const EditorEdit &left, const EditorEdit &right)
            {
                return left.position == right.position && left.imageId == right.imageId && left.version == right.version;
            }))
        {
            return false;
        }
        // The selection's asset key already incorporates the library UUID and feature revision.
        return MosaicEngine::selectionCurrent(input.mosaic.inputPath, selection.dbPath, a, selection);
    }
};

EditorSession::EditorSession() : m_state(std::make_unique<State>())
{
}

EditorSession::~EditorSession() = default;

const MosaicSelection &EditorSession::selection() const
{
    return m_state->selection;
}

void EditorSession::reset()
{
    m_state = std::make_unique<State>();
}

EditorPreviewResult EditorSession::preview(EditorPreviewRequest input, RuntimeContext &runtime, int memoryPercent)
{
    auto &nextRequest = input.mosaic;
    const auto seed = nextRequest.config.seed ? *nextRequest.config.seed : std::random_device{}();
    nextRequest.config.seed = seed;
    runtime.checkCanceled();
    MosaicSelection nextSelection;
    nextSelection.useReferencePixels = true;
    auto &state = *m_state;
    auto &workspace = state.workspace;
    EditorPreviewResult result;
    if (state.canReuseSelection(input))
    {
        EditorFrame nextFrame;
        nextFrame.compose(state.selection, nextRequest, input.snapshot, runtime, memoryPercent, input.viewportPixels,
                          &state.frame);
        runtime.backends(state.selection.featureBackend, state.selection.scoreBackend);
        runtime.metric("editorPreviewSelectionReused", 1);
        result.status = ServiceResult::success();
        result.reusedSelection = true;
        state.publish(result, state.selection, nextFrame, state.layout, seed, runtime);
        runtime.checkCanceled();
        state.request = std::move(nextRequest);
        state.frame = std::move(nextFrame);
        return result;
    }
    // The workspace is scratch storage; the previously published frame and selection survive failures.
    state.workspaceCurrent = false;
    const std::atomic_bool canceled{false};
    result.status = MosaicService().preview(nextRequest, seed, workspace, canceled, nextSelection, runtime);
    if (!result.status.ok)
    {
        return result;
    }

    const auto &config = nextRequest.config;
    auto layoutIdentity = std::to_string(nextSelection.targetVersion) + ":" +
        std::to_string(config.outW) + ":" + std::to_string(config.outH) + ":" +
        std::to_string(config.tileW) + ":" + std::to_string(config.tileH) + ":" + nextSelection.dbPath;
    // Keep the persisted edit identity compatible with existing projects.
    if (config.targetPercentMilli > 0)
    {
        layoutIdentity += ":" + std::to_string(config.targetPercentMilli) + "%";
    }
    auto layout = std::to_string(previewFileVersion({layoutIdentity.begin(), layoutIdentity.end()}));
    decltype(state.automatic) automatic;
    try
    {
        if (input.edits.size() > nextSelection.indices.size() ||
            (!input.edits.empty() && input.layout != layout))
        {
            throw std::invalid_argument("saved edits no longer match the target, library, or grid");
        }
        for (const auto &edit : input.edits)
        {
            requirePosition(edit.position, nextSelection);
            automatic.try_emplace(edit.position, nextSelection.indices[edit.position], nextSelection.imageIds[edit.position]);
            replaceAsset(nextSelection, edit);
        }
    }
    catch (const std::invalid_argument &error)
    {
        result.status = runtimeResult(runtimeFailure(runtime, 1, error.what(), "saved_edits_stale"), runtime);
        return result;
    }

    EditorFrame nextFrame;
    nextFrame.compose(nextSelection, nextRequest, input.snapshot, runtime, memoryPercent, input.viewportPixels);
    runtime.metric("editorPreviewSelectionReused", 0);
    state.publish(result, nextSelection, nextFrame, layout, seed, runtime);
    const auto sources = inputStamps(nextRequest, nextSelection);
    runtime.checkCanceled();
    state.selection = std::move(nextSelection);
    state.request = std::move(nextRequest);
    state.sources = sources;
    state.layout = std::move(layout);
    state.edits = std::move(input.edits);
    state.automatic = std::move(automatic);
    state.document = input.document;
    state.frame = std::move(nextFrame);
    state.workspaceCurrent = true;
    return result;
}

EditorPreviewResult EditorSession::applyEdits(EditorPreviewRequest input, RuntimeContext &runtime, int memoryPercent)
{
    auto &state = *m_state;
    state.requirePreview();
    if (input.document != state.document || input.layout != state.layout || !state.sourcesCurrent())
    {
        return {runtimeResult(runtimeFailure(runtime, 1, "the target or library changed; generate a new preview",
                                            "preview_stale"), runtime)};
    }
    auto next = state.selection;
    auto automatic = state.automatic;
    for (const auto &[position, original] : automatic)
    {
        next.indices[position] = original.first;
        next.imageIds[position] = original.second;
    }
    next.manualEdits = 0;
    for (const auto &edit : input.edits)
    {
        runtime.checkCanceled();
        requirePosition(edit.position, next);
        automatic.try_emplace(edit.position, next.indices[edit.position], next.imageIds[edit.position]);
        replaceAsset(next, edit);
    }
    EditorFrame frame;
    frame.compose(next, state.request, input.snapshot, runtime, memoryPercent, input.viewportPixels);
    EditorPreviewResult result;
    result.status = ServiceResult::success();
    state.publish(result, next, frame, state.layout, *state.request.config.seed, runtime);
    runtime.checkCanceled();
    state.selection = std::move(next);
    state.frame = std::move(frame);
    state.automatic = std::move(automatic);
    state.edits = std::move(input.edits);
    return result;
}

ServiceResult EditorSession::exportSelection(MosaicRequest output, RuntimeContext &runtime)
{
    auto &state = *m_state;
    state.requirePreview();
    output.config.seed = state.request.config.seed;
    const DesktopOutputScope memory;
    return MosaicService().run(output, runtime, &state.selection);
}

EditorReplaceResult EditorSession::replace(const EditorEdit &edit, RuntimeContext &runtime, int memoryPercent)
{
    auto &state = *m_state;
    state.requirePreview();
    runtime.checkCanceled();
    auto &selection = state.selection;
    auto &frame = state.frame;
    requirePosition(edit.position, selection);
    if (!state.sourcesCurrent())
    {
        return {runtimeResult(runtimeFailure(runtime, 1, "the target or library changed; generate a new preview",
                                            "preview_stale"), runtime)};
    }
    const auto previousId = selection.imageIds[edit.position];
    const auto previousIndex = selection.indices[edit.position];
    const auto previousEdits = selection.manualEdits;
    const auto oldKey = frame.cells[edit.position];
    const auto oldTileCount = frame.tiles.size();
    const auto oldBytes = frame.snapshotBytes;
    const auto existing = selection.assets.find(edit.imageId);
    const auto oldAsset = existing == selection.assets.end() ? std::optional<PreviewAsset>{} : existing->second;
    if (oldAsset && frame.sharedTiles.count(edit.imageId) && !oldAsset->current())
    {
        return {runtimeResult(runtimeFailure(runtime, 1, "the material changed; generate a new preview",
                                            "preview_stale"), runtime)};
    }
    auto oldOverview = frame.image;
    auto nextEdits = state.edits;
    nextEdits.erase(std::remove_if(nextEdits.begin(), nextEdits.end(), [&](const EditorEdit &previous)
    {
        return previous.position == edit.position;
    }), nextEdits.end());
    nextEdits.push_back(edit);
    const auto insertedAutomatic = state.automatic.try_emplace(edit.position, previousIndex, previousId).second;
    try
    {
        replaceAsset(selection, edit);
        const LibraryAccess access(selection.dbPath, false);
        if (!access.acquired())
        {
            throw std::runtime_error(access.error());
        }
        uint32_t key = 0;
        {
            PreviewMaterialWriter output(frame.raster->file, *frame.raster->materials, memoryPercent);
            key = frame.storeTile(selection, edit.position, output);
            output.close();
        }
        if (!key)
        {
            throw std::runtime_error("cannot read replacement preview tile");
        }
        const auto &span = frame.tiles[key];
        const auto original = frame.raster->original(span, key);
        if (!original)
        {
            throw std::runtime_error("cannot read replacement preview tile");
        }
        frame.image = oldOverview.clone();
        if (!frame.overviewRegion(int(edit.position % frame.raster->columns),
                                  int(edit.position / frame.raster->columns)).empty())
        {
            frame.paintPixels(edit.position, *original);
        }
        auto result = EditorReplaceResult{ServiceResult::success(), std::make_shared<const cv::Mat>(frame.image),
                                          key, frame.tiles[key], selection.imageIds[edit.position]};
        runtime.checkCanceled();
        frame.cells[edit.position] = key;
        state.edits = std::move(nextEdits);
        return result;
    }
    catch (...)
    {
        if (insertedAutomatic)
        {
            state.automatic.erase(edit.position);
        }
        selection.imageIds[edit.position] = previousId;
        selection.indices[edit.position] = previousIndex;
        selection.manualEdits = previousEdits;
        if (oldAsset)
        {
            selection.assets.insert_or_assign(edit.imageId, *oldAsset);
        }
        else
        {
            selection.assets.erase(edit.imageId);
        }
        if (const auto tile = frame.sharedTiles.find(edit.imageId); tile != frame.sharedTiles.end() &&
            (tile->second >= oldTileCount || !tile->second))
        {
            frame.sharedTiles.erase(tile);
        }
        if (const auto cache = frame.raster->decodedCache())
        {
            for (size_t key = oldTileCount; key < frame.tiles.size(); ++key)
            {
                // 失败后下次追加会重用键，不能让未发布像素留在共享缓存。
                cache->remove(static_cast<int>(key), 0, 0);
            }
        }
        frame.tiles.resize(oldTileCount);
        frame.snapshotBytes = oldBytes;
        frame.cells[edit.position] = oldKey;
        frame.image = std::move(oldOverview);
        throw;
    }
}

EditorCandidatesResult EditorSession::candidates(size_t position, RuntimeContext &runtime)
{
    auto &state = *m_state;
    state.requirePreview();
    runtime.stage("checking_preview");
    runtime.checkCanceled();
    const auto &selection = state.selection;
    requirePosition(position, selection);
    EditorCandidatesResult result;
    if (!state.sourcesCurrent())
    {
        result.status = runtimeResult(runtimeFailure(runtime, 1,
            "the target or library changed; generate a new preview", "preview_stale"), runtime);
        return result;
    }
    PreviewCandidateRow row;
    // A canceled rematch may have repurposed its workspace. Recompute one candidate row from the published selection.
    const PreviewWorkspace emptyWorkspace;
    const auto &workspace = state.workspaceCurrent ? state.workspace : emptyWorkspace;
    result.status = previewCandidates(state.request, selection, workspace, position,
                                      state.request.config.candidates, row, &runtime);
    if (!result.status.ok)
    {
        return result;
    }
    // 延迟工作图的裁块也由后台任务读取，避免在界面线程等待磁盘或 AV1 解码。
    if (const auto &target = selection.referencePixels; target && target->resident().empty())
    {
        const auto task = imageRead(&runtime, state.request.config.threads);
        result.targetTile = std::make_shared<const cv::Mat>(target->readTile(position, selection.gridSize(), task));
    }
    runtime.stage("loading_candidates");
    const auto count = row.candidates.size();
    size_t completed = 0;
    runtime.advance("candidates", 0, count, "images");
    const auto append = [&](int imageId, std::optional<double> weight)
    {
        if (const auto *entry = selection.catalog->find(imageId))
        {
            const auto asset = previewAsset(*entry);
            result.items.push_back({entry->id, asset.available ? entry->path : "", entry->name, asset.version(), weight});
        }
    };
    result.imageId = selection.imageIds[position];
    if (position < selection.decisions.size())
    {
        result.automaticRank = selection.decisions[position].rank;
        result.automaticTopN = selection.decisions[position].topN;
    }
    bool containsCurrent = false;
    for (const auto &candidate : row.candidates)
    {
        runtime.checkCanceled();
        append(candidate.imageId, 1.0 / (1.0 + std::max(0.0, candidate.matchScore)));
        containsCurrent = containsCurrent || candidate.imageId == result.imageId;
        ++completed;
        runtime.advance("candidates", completed, count, "images", completed == count);
    }
    if (!containsCurrent && result.imageId > 0)
    {
        append(result.imageId, std::nullopt);
    }
    std::vector<PreviewTileScore> scores;
    if (result.imageId > 0 && evaluatePreview(state.request, selection, {{position}}, false, scores, &runtime).ok && !scores.empty())
    {
        result.error = scores.front().score;
    }
    result.status = runtimeResult(std::move(result.status), runtime);
    return result;
}

EditorHeatmapResult EditorSession::heatmap(RuntimeContext &runtime)
{
    auto &state = *m_state;
    state.requirePreview();
    const auto &selection = state.selection;
    const auto columns = std::min(96, selection.columns);
    const auto rows = std::min(96, selection.rows);
    // 大网格按等距区域中心采样，避免诊断重算所有格子。
    std::vector<PreviewProbe> probes;
    probes.reserve(size_t(columns) * rows);
    for (int row = 0; row < rows; ++row)
    {
        for (int col = 0; col < columns; ++col)
        {
            const auto y = (2LL * row + 1) * selection.rows / (2 * rows);
            const auto x = (2LL * col + 1) * selection.columns / (2 * columns);
            probes.push_back({size_t(y * selection.columns + x)});
        }
    }
    runtime.stage("checking_preview");
    std::vector<PreviewTileScore> measured;
    auto status = evaluatePreview(state.request, selection, probes, false, measured, &runtime);
    std::vector<float> scores;
    scores.reserve(measured.size());
    for (const auto &sample : measured)
    {
        scores.push_back(float(sample.score.value_or(-1.0)));
    }
    return {std::move(status), columns, rows, std::move(scores)};
}
} // namespace mosaicraft
