#include "EditorSession.h"

#include "ImageCache.h"
#include "DesktopPreviewMemory.h"
#include "MosaicPlanning.h"
#include "MosaicSelection.h"
#include "PreviewCandidates.h"
#include "TileCompositor.h"
#include "UnicodeIO.h"

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <fstream>
#include <random>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace mosaicraft
{

namespace
{
constexpr int previewEdge = 1800;

using FileStamp = std::pair<uintmax_t, std::filesystem::file_time_type>;

FileStamp fileStamp(const std::string &path)
{
    std::error_code error;
    const auto file = u8path(path);
    const auto size = std::filesystem::file_size(file, error);
    if (error) return {};
    const auto modified = std::filesystem::last_write_time(file, error);
    return error ? FileStamp{} : FileStamp{size, modified};
}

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

int boundary(int cell, int cells, int pixels)
{
    return static_cast<int>((int64_t(cell) * pixels + cells - 1) / cells);
}

struct EditorFrame
{
    cv::Mat image, reference, nativeReference;
    std::filesystem::path directory;
    cv::Size tileSize;
    MosaicEngine::Config renderConfig;
    std::unordered_map<int, uint32_t> sharedTiles;
    uint32_t nextTile = 0;

    void paintOverview(const MosaicSelection &selection, size_t position, ImageCache &cache)
    {
        const auto column = static_cast<int>(position % selection.columns);
        const auto row = static_cast<int>(position / selection.columns);
        const auto left = boundary(column, selection.columns, image.cols);
        const auto right = boundary(column + 1, selection.columns, image.cols);
        const auto top = boundary(row, selection.rows, image.rows);
        const auto bottom = boundary(row + 1, selection.rows, image.rows);
        if (left == right || top == bottom)
        {
            return;
        }
        const cv::Rect region(left, top, right - left, bottom - top);
        auto tile = image(region);
        const auto id = selection.imageIds[position];
        const auto asset = selection.assets.find(id);
        if (asset != selection.assets.end())
        {
            if (auto pixels = cache.getShared(id, asset->second.path, region.width, region.height))
            {
                pixels->copyTo(tile);
                if (!reference.empty())
                {
                    cv::addWeighted(tile, 1 - renderConfig.overlayStrength, reference(region), renderConfig.overlayStrength, 0, tile);
                }
                return;
            }
        }
        tile.setTo(cv::Scalar());
    }

    uint32_t writeTile(const MosaicSelection &selection, size_t position, ImageCache &cache)
    {
        const int id = selection.imageIds[position];
        const auto asset = selection.assets.find(id);
        if (asset == selection.assets.end()) return 0;
        const bool shared = nativeReference.empty();
        if (shared)
        {
            const auto previous = sharedTiles.find(id);
            if (previous != sharedTiles.end()) return previous->second;
        }
        const auto native = cache.getShared(id, asset->second.path, tileSize.width, tileSize.height);
        if (!native) return 0;
        auto pixels = shared ? *native : native->clone();
        if (!shared)
        {
            cv::Mat targetTile;
            TileCompositor(nativeReference, selection.columns, selection.rows, tileSize).sample(position, targetTile);
            cv::addWeighted(pixels, 1 - renderConfig.overlayStrength, targetTile, renderConfig.overlayStrength, 0, pixels);
        }
        const auto key = ++nextTile;
        const auto file = pathToUtf8(directory / (std::to_string(key) + ".png"));
        if (!key || !imwriteUnicode(file, pixels, {cv::IMWRITE_PNG_COMPRESSION, 1}))
            throw std::runtime_error("cannot write original-size preview tile");
        if (shared) sharedTiles.emplace(id, key);
        return key;
    }

    void compose(const MosaicSelection &selection, const MosaicRequest &request, const PreviewWorkspace &workspace,
                 std::filesystem::path files, RuntimeContext &runtime)
    {
        if (!std::filesystem::is_directory(files) || !std::filesystem::is_empty(files))
            throw std::invalid_argument("editor preview requires an empty temporary directory");
        directory = std::move(files);
        renderConfig = request.config;
        orientOutputTile(renderConfig, selection.featureWidth, selection.featureHeight);
        tileSize = {renderConfig.nativeTileW, renderConfig.nativeTileH};
        const auto width = int64_t(tileSize.width) * selection.columns;
        const auto height = int64_t(tileSize.height) * selection.rows;
        if (width <= 0 || height <= 0 || width > INT_MAX || height > INT_MAX)
            throw std::invalid_argument("editor preview dimensions exceed INT_MAX");
        if (renderConfig.overlayStrength > 0)
        {
            nativeReference = workspace.target.clone();
            if (nativeReference.empty())
            {
                nativeReference = imreadUnicode(request.inputPath, cv::IMREAD_COLOR);
                TargetGeometry geometry;
                std::string error;
                if (nativeReference.empty() || !resolveTargetGeometry(nativeReference.cols, nativeReference.rows,
                                                                      renderConfig, geometry, error))
                    throw std::runtime_error("cannot prepare the editor overlay reference");
                resizeTarget(nativeReference, geometry);
            }
            padTarget(nativeReference, renderConfig, selection.columns, selection.rows);
        }

        // 合成结束后可从预览目录重读贴图，不让空闲 worker 或下一次导出背着旧像素。
        ImageCache cache(desktopPixelBudget(PreviewPixels::Worker, 0));
        using Clock = std::chrono::steady_clock;
        auto nextSample = Clock::now() + std::chrono::seconds(1);
        const auto updateBudget = [&]()
        {
            const auto now = Clock::now();
            if (now >= nextSample)
            {
                cache.setBudget(desktopPixelBudget(PreviewPixels::Worker, cache.cachedBytes()));
                nextSample = now + std::chrono::seconds(1);
            }
        };
        // 放大时使用原尺寸快照，只有总览需要缩小。
        std::ofstream index(directory / "cells.bin", std::ios::binary);
        index.exceptions(std::ios::failbit | std::ios::badbit);
        runtime.stage("writing_preview");
        const auto count = selection.imageIds.size();
        runtime.advance("tiles", 0, count, "tiles");
        for (size_t position = 0; position < count; ++position)
        {
            runtime.checkCanceled();
            updateBudget();
            const auto key = writeTile(selection, position, cache);
            index.write(reinterpret_cast<const char *>(&key), sizeof(key));
            runtime.advance("tiles", position + 1, count, "tiles", position + 1 == count);
        }
        index.close();
        runtime.stage("composing_preview");
        const double scale = std::min(1.0, double(previewEdge) / std::max(width, height));
        const cv::Size size(std::max(1, cvRound(width * scale)), std::max(1, cvRound(height * scale)));
        image.create(size, CV_8UC3);
        if (!nativeReference.empty()) cv::resize(nativeReference, reference, size, 0, 0, cv::INTER_AREA);
        for (int top = 0; top < size.height;)
        {
            runtime.checkCanceled();
            const int row = static_cast<int>(int64_t(top) * selection.rows / size.height);
            for (int left = 0; left < size.width;)
            {
                const int column = static_cast<int>(int64_t(left) * selection.columns / size.width);
                updateBudget();
                paintOverview(selection, size_t(row) * selection.columns + column, cache);
                left = boundary(column + 1, selection.columns, size.width);
            }
            top = boundary(row + 1, selection.rows, size.height);
        }
    }
};

} // namespace

struct EditorSession::State
{
    MosaicRequest request;
    MosaicSelection selection;
    PreviewWorkspace workspace;
    std::array<FileStamp, 3> sources{};
    EditorFrame frame;

    void requirePreview() const
    {
        if (frame.directory.empty())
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

EditorPreviewResult EditorSession::preview(EditorPreviewRequest input, RuntimeContext &runtime)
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
    // The workspace is scratch storage; the previously published frame and selection survive failures.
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
    result.layout = std::to_string(previewFileVersion({layoutIdentity.begin(), layoutIdentity.end()}));
    try
    {
        if (input.edits.size() > nextSelection.indices.size() ||
            (!input.edits.empty() && input.layout != result.layout))
        {
            throw std::invalid_argument("saved edits no longer match the target, library, or grid");
        }
        for (const auto &edit : input.edits)
        {
            replaceAsset(nextSelection, edit);
        }
    }
    catch (const std::invalid_argument &error)
    {
        result.status = runtimeResult(runtimeFailure(runtime, 1, error.what(), "saved_edits_stale"), runtime);
        return result;
    }

    EditorFrame nextFrame;
    nextFrame.compose(nextSelection, nextRequest, workspace, input.snapshot, runtime);
    result.overview = std::make_shared<const cv::Mat>(nextFrame.image);
    result.reference = std::move(nextSelection.referencePixels);
    result.snapshot = nextFrame.directory;
    result.seed = seed;
    result.columns = nextSelection.columns;
    result.rows = nextSelection.rows;
    result.tileWidth = nextFrame.tileSize.width;
    result.tileHeight = nextFrame.tileSize.height;
    result.distinctTiles = nextFrame.nextTile;
    result.status = runtimeResult(std::move(result.status), runtime);
    const auto sources = inputStamps(nextRequest, nextSelection);
    runtime.checkCanceled();
    state.selection = std::move(nextSelection);
    state.request = std::move(nextRequest);
    state.sources = sources;
    state.frame = std::move(nextFrame);
    return result;
}

ServiceResult EditorSession::exportSelection(MosaicRequest output, RuntimeContext &runtime)
{
    auto &state = *m_state;
    state.requirePreview();
    output.config.seed = state.request.config.seed;
    TaskResourceMonitor monitor(runtime, output.resourceMonitor);
    return MosaicService().run(output, runtime, &state.selection);
}

EditorReplaceResult EditorSession::replace(const EditorEdit &edit, RuntimeContext &runtime)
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
    auto oldOverview = frame.image;
    replaceAsset(selection, edit);
    try
    {
        ImageCache cache(desktopPixelBudget(PreviewPixels::Worker, 0));
        const auto key = frame.writeTile(selection, edit.position, cache);
        if (!key)
        {
            throw std::runtime_error("cannot read replacement preview tile");
        }
        frame.image = oldOverview.clone();
        frame.paintOverview(selection, edit.position, cache);
        auto result = EditorReplaceResult{ServiceResult::success(), std::make_shared<const cv::Mat>(frame.image),
                                          key, selection.imageIds[edit.position]};
        runtime.checkCanceled();
        return result;
    }
    catch (...)
    {
        selection.imageIds[edit.position] = previousId;
        selection.indices[edit.position] = previousIndex;
        selection.manualEdits = previousEdits;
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
    result.status = previewCandidates(state.request, selection, state.workspace, position,
                                      state.request.config.candidates, row, &runtime);
    if (!result.status.ok)
    {
        return result;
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
    result.status = runtimeResult(std::move(result.status), runtime);
    return result;
}

} // namespace mosaicraft
