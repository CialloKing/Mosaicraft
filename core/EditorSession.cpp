#include "EditorSession.h"

#include "ImageCache.h"
#include "DesktopPreviewMemory.h"
#include "LibraryAccess.h"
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
#include <limits>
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

cv::Mat readSnapshot(std::istream &input, EditorTileSpan span, cv::Size size)
{
    if (!span.bytes || span.bytes > uint64_t(INT_MAX) ||
        span.offset > uint64_t(std::numeric_limits<std::streamoff>::max()))
    {
        return {};
    }
    input.clear();
    input.seekg(static_cast<std::streamoff>(span.offset));
    std::vector<uchar> bytes(static_cast<size_t>(span.bytes));
    if (!input.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(span.bytes)))
    {
        return {};
    }
    cv::Mat source;
    try
    {
        source = cv::imdecode(bytes, cv::IMREAD_COLOR);
    }
    catch (const cv::Exception &)
    {
        return {};
    }
    if (source.empty() || source.size() == size)
    {
        return source;
    }
    cv::Mat resized;
    cv::resize(source, resized, size, 0, 0, cv::INTER_AREA);
    return resized;
}

struct EditorFrame
{
    cv::Mat image, reference, valid;
    std::shared_ptr<const EditorTileRaster> raster;
    cv::Size tileSize;
    std::unordered_map<int, uint32_t> sharedTiles;
    std::vector<EditorTileSpan> tiles{{}};
    std::vector<uint32_t> cells;
    uint64_t snapshotBytes = 0;

    EditorOverview layers() const
    {
        return {std::make_shared<const cv::Mat>(image), std::make_shared<const cv::Mat>(reference),
                std::make_shared<const cv::Mat>(valid)};
    }

    void paintOverview(size_t position, uint32_t key, const EditorTileSpan &span, std::istream &input, ImageCache &cache)
    {
        const auto column = static_cast<int>(position % raster->columns);
        const auto row = static_cast<int>(position / raster->columns);
        const auto left = boundary(column, raster->columns, image.cols);
        const auto right = boundary(column + 1, raster->columns, image.cols);
        const auto top = boundary(row, raster->rows, image.rows);
        const auto bottom = boundary(row + 1, raster->rows, image.rows);
        if (left == right || top == bottom)
        {
            return;
        }
        const cv::Rect region(left, top, right - left, bottom - top);
        auto tile = image(region);
        if (key)
        {
            const auto pixels = cache.getSharedWithLoader(int(key), region.width, region.height, [&]
            {
                return readSnapshot(input, span, region.size());
            });
            if (pixels)
            {
                pixels->copyTo(tile);
                valid(region).setTo(255);
                return;
            }
        }
        tile.setTo(cv::Scalar());
        valid(region).setTo(0);
    }

    uint32_t storeTile(const MosaicSelection &selection, size_t position, std::ostream &output)
    {
        const int id = selection.imageIds[position];
        const auto asset = selection.assets.find(id);
        if (asset == selection.assets.end())
        {
            return 0;
        }
        if (const auto previous = sharedTiles.find(id); previous != sharedTiles.end())
        {
            return previous->second;
        }
        const auto &source = asset->second;
        if (!source.current())
        {
            throw std::runtime_error("a material changed while the preview was being captured");
        }
        const auto bytes = source.available ? readBytesUnicode(source.path) : std::vector<uchar>{};
        if (!source.current())
        {
            throw std::runtime_error("a material changed while the preview was being captured");
        }
        if (bytes.empty() || bytes.size() > size_t(INT_MAX))
        {
            sharedTiles.emplace(id, 0);
            return 0;
        }
        if (tiles.size() > size_t(INT_MAX) || bytes.size() > uint64_t(std::numeric_limits<std::streamoff>::max()) - snapshotBytes)
        {
            throw std::runtime_error("editor preview snapshot is too large");
        }
        output.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        const auto key = static_cast<uint32_t>(tiles.size());
        tiles.push_back({snapshotBytes, bytes.size()});
        snapshotBytes += bytes.size();
        sharedTiles.emplace(id, key);
        return key;
    }

    void compose(const MosaicSelection &selection, const MosaicRequest &request, const std::filesystem::path &files,
                 RuntimeContext &runtime, int memoryPercent, const EditorFrame *previous = nullptr)
    {
        auto renderConfig = request.config;
        orientOutputTile(renderConfig, selection.featureWidth, selection.featureHeight);
        tileSize = {renderConfig.nativeTileW, renderConfig.nativeTileH};
        const auto width = int64_t(tileSize.width) * selection.columns;
        const auto height = int64_t(tileSize.height) * selection.rows;
        if (width <= 0 || height <= 0 || width > INT_MAX || height > INT_MAX ||
            selection.imageIds.size() > size_t(INT_MAX))
        {
            throw std::invalid_argument("editor preview dimensions exceed INT_MAX");
        }
        const auto snapshot = previous ? previous->raster->file : files / "materials.bin";
        raster = std::make_shared<const EditorTileRaster>(EditorTileRaster{snapshot,
            renderConfig.overlayStrength > 0 ? selection.referencePixels : nullptr, renderConfig.overlayStrength,
            selection.columns, selection.rows, tileSize.width, tileSize.height});
        if (renderConfig.overlayStrength > 0 && !raster->reference)
        {
            throw std::invalid_argument("editor preview requires reference pixels for overlay");
        }

        using Clock = std::chrono::steady_clock;
        const auto snapshotStart = Clock::now();
        if (previous)
        {
            sharedTiles = previous->sharedTiles;
            tiles = previous->tiles;
            cells = previous->cells;
            snapshotBytes = previous->snapshotBytes;
        }
        else
        {
            // 保存原始压缩字节，旧预览可在图库同步后重建同一张原尺寸贴图。
            if (!std::filesystem::is_directory(files) || !std::filesystem::is_empty(files))
            {
                throw std::invalid_argument("editor preview requires an empty temporary directory");
            }
            const LibraryAccess access(selection.dbPath, false);
            if (!access.acquired())
            {
                throw std::runtime_error(access.error());
            }
            std::ofstream output(raster->file, std::ios::binary);
            output.exceptions(std::ios::failbit | std::ios::badbit);
            runtime.stage("writing_preview");
            const auto count = selection.imageIds.size();
            cells.reserve(count);
            runtime.advance("tiles", 0, count, "tiles");
            for (size_t position = 0; position < count; ++position)
            {
                runtime.checkCanceled();
                cells.push_back(storeTile(selection, position, output));
                runtime.advance("tiles", position + 1, count, "tiles", position + 1 == count);
            }
            output.close();
        }
        runtime.metric("editorPreviewSnapshotBytes", previous ? 0 : double(snapshotBytes));
        const auto overviewStart = Clock::now();
        runtime.metric("editorPreviewSnapshotMs", std::chrono::duration<double, std::milli>(overviewStart - snapshotStart).count());
        runtime.stage("composing_preview");
        const double scale = std::min(1.0, double(previewEdge) / std::max(width, height));
        const cv::Size size(std::max(1, cvRound(width * scale)), std::max(1, cvRound(height * scale)));
        if (previous && previous->image.size() == size)
        {
            image = previous->image;
            reference = previous->reference;
            valid = previous->valid;
            runtime.metric("editorPreviewOverviewReused", 1);
            runtime.metric("editorPreviewOverviewMs", 0);
            return;
        }
        std::ifstream input(raster->file, std::ios::binary);
        if (!input)
        {
            throw std::runtime_error("cannot read editor preview snapshot");
        }
        ImageCache cache(desktopPixelBudget(PreviewPixels::Worker, memoryPercent, 0));
        auto nextSample = Clock::now() + std::chrono::seconds(1);
        const auto updateBudget = [&]()
        {
            const auto now = Clock::now();
            if (now >= nextSample)
            {
                cache.setBudget(desktopPixelBudget(PreviewPixels::Worker, memoryPercent, cache.cachedBytes()));
                nextSample = now + std::chrono::seconds(1);
            }
        };
        image.create(size, CV_8UC3);
        valid.create(size, CV_8UC1);
        if (selection.referencePixels)
        {
            cv::resize(*selection.referencePixels, reference, size, 0, 0, cv::INTER_AREA);
        }
        for (int top = 0; top < size.height;)
        {
            runtime.checkCanceled();
            const int row = static_cast<int>(int64_t(top) * selection.rows / size.height);
            for (int left = 0; left < size.width;)
            {
                const int column = static_cast<int>(int64_t(left) * selection.columns / size.width);
                updateBudget();
                const auto position = size_t(row) * selection.columns + column;
                const auto key = cells[position];
                paintOverview(position, key, tiles[key], input, cache);
                left = boundary(column + 1, selection.columns, size.width);
            }
            top = boundary(row + 1, selection.rows, size.height);
        }
        runtime.metric("editorPreviewOverviewMs", std::chrono::duration<double, std::milli>(Clock::now() - overviewStart).count());
    }
};

} // namespace

EditorPixels EditorOverview::blend(double strength) const
{
    if (strength <= 0 || !target || target->empty())
    {
        return mosaic;
    }
    cv::Mat pixels;
    cv::addWeighted(*mosaic, 1 - strength, *target, strength, 0, pixels);
    // A missing material has always painted black, regardless of the target strength.
    pixels.setTo(cv::Scalar(), *valid == 0);
    return std::make_shared<const cv::Mat>(std::move(pixels));
}

EditorPixels EditorTileRaster::loadBase(EditorTileSpan span, uint32_t key, ImageCache &base) const
{
    return base.getSharedWithLoader(int(key), width, height, [&]
    {
        std::ifstream input(file, std::ios::binary);
        return readSnapshot(input, span, {width, height});
    });
}

EditorPixels EditorTileRaster::load(EditorTileSpan span, uint32_t key, size_t position, ImageCache &base) const
{
    const auto native = loadBase(span, key, base);
    if (!native || !reference)
    {
        return native;
    }
    cv::Mat targetTile, pixels;
    TileCompositor(*reference, columns, rows, {width, height}).sample(position, targetTile);
    cv::addWeighted(*native, 1 - overlay, targetTile, overlay, 0, pixels);
    return std::make_shared<const cv::Mat>(std::move(pixels));
}

struct EditorSession::State
{
    MosaicRequest request;
    MosaicSelection selection;
    PreviewWorkspace workspace;
    std::array<FileStamp, 3> sources{};
    std::string layout;
    std::vector<EditorEdit> edits;
    int document = -1;
    bool workspaceCurrent = false;
    EditorFrame frame;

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
    const auto publish = [&](const MosaicSelection &selection, const EditorFrame &frame, const std::string &layout)
    {
        result.layers = frame.layers();
        result.overview = result.layers.blend(frame.raster->overlay);
        result.reference = selection.referencePixels;
        result.raster = frame.raster;
        result.snapshot = frame.raster->file.parent_path();
        result.seed = seed;
        result.columns = selection.columns;
        result.rows = selection.rows;
        result.tileWidth = frame.tileSize.width;
        result.tileHeight = frame.tileSize.height;
        result.cells = frame.cells;
        result.tiles = frame.tiles;
        result.layout = layout;
        result.status = runtimeResult(std::move(result.status), runtime);
    };
    if (state.canReuseSelection(input))
    {
        EditorFrame nextFrame;
        nextFrame.compose(state.selection, nextRequest, input.snapshot, runtime, memoryPercent, &state.frame);
        runtime.backends(state.selection.featureBackend, state.selection.scoreBackend);
        runtime.metric("editorPreviewSelectionReused", 1);
        result.status = ServiceResult::success();
        result.reusedSelection = true;
        publish(state.selection, nextFrame, state.layout);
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
    try
    {
        if (input.edits.size() > nextSelection.indices.size() ||
            (!input.edits.empty() && input.layout != layout))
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
    nextFrame.compose(nextSelection, nextRequest, input.snapshot, runtime, memoryPercent);
    runtime.metric("editorPreviewSelectionReused", 0);
    publish(nextSelection, nextFrame, layout);
    const auto sources = inputStamps(nextRequest, nextSelection);
    runtime.checkCanceled();
    state.selection = std::move(nextSelection);
    state.request = std::move(nextRequest);
    state.sources = sources;
    state.layout = std::move(layout);
    state.edits = std::move(input.edits);
    state.document = input.document;
    state.frame = std::move(nextFrame);
    state.workspaceCurrent = true;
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
    auto oldValid = frame.valid;
    auto nextEdits = state.edits;
    nextEdits.erase(std::remove_if(nextEdits.begin(), nextEdits.end(), [&](const EditorEdit &previous)
    {
        return previous.position == edit.position;
    }), nextEdits.end());
    nextEdits.push_back(edit);
    replaceAsset(selection, edit);
    try
    {
        ImageCache cache(desktopPixelBudget(PreviewPixels::Worker, memoryPercent, 0));
        const LibraryAccess access(selection.dbPath, false);
        if (!access.acquired())
        {
            throw std::runtime_error(access.error());
        }
        // Append-only data lets existing canvas reads keep using all published offsets.
        std::ofstream output(frame.raster->file, std::ios::binary | std::ios::in | std::ios::out);
        output.exceptions(std::ios::failbit | std::ios::badbit);
        output.seekp(static_cast<std::streamoff>(frame.snapshotBytes));
        const auto key = frame.storeTile(selection, edit.position, output);
        output.close();
        if (!key)
        {
            throw std::runtime_error("cannot read replacement preview tile");
        }
        if (!frame.raster->load(frame.tiles[key], key, edit.position, cache))
        {
            throw std::runtime_error("cannot read replacement preview tile");
        }
        frame.image = oldOverview.clone();
        frame.valid = oldValid.clone();
        std::ifstream input(frame.raster->file, std::ios::binary);
        frame.paintOverview(edit.position, key, frame.tiles[key], input, cache);
        auto layers = frame.layers();
        auto result = EditorReplaceResult{ServiceResult::success(), layers.blend(frame.raster->overlay),
                                          key, frame.tiles[key], selection.imageIds[edit.position], std::move(layers)};
        runtime.checkCanceled();
        frame.cells[edit.position] = key;
        state.edits = std::move(nextEdits);
        return result;
    }
    catch (...)
    {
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
        frame.tiles.resize(oldTileCount);
        frame.snapshotBytes = oldBytes;
        frame.cells[edit.position] = oldKey;
        frame.image = std::move(oldOverview);
        frame.valid = std::move(oldValid);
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
