#include "EditorSession.h"

#include "ImageCache.h"
#include "DesktopPreviewMemory.h"
#include "LibraryAccess.h"
#include "MosaicPlanning.h"
#include "MosaicSelection.h"
#include "PreviewCandidates.h"
#include "UnicodeIO.h"
#include "WorkerPool.h"

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <fstream>
#include <list>
#include <limits>
#include <random>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace mosaicraft
{

struct EditorSnapshotSegment
{
    std::filesystem::path file;
    std::shared_ptr<const void> owner;
    uint64_t bytes = 0;

    ~EditorSnapshotSegment()
    {
        std::error_code error;
        std::filesystem::remove(file, error);
    }
};

namespace
{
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

struct SnapshotStore
{
    static constexpr uint64_t idleBudget = 512ull * 1024 * 1024;
    struct Entry
    {
        std::weak_ptr<const EditorSnapshotSegment> segment;
        uint64_t offset, bytes;
        int identity;
    };

    std::unordered_map<std::string, Entry> entries;
    std::list<std::shared_ptr<const EditorSnapshotSegment>> retained;
    std::vector<std::weak_ptr<const EditorSnapshotSegment>> segments;
    uint64_t retainedBytes = 0, sequence = 0;
    int nextIdentity = 0;

    EditorTileSpan find(const std::string &version)
    {
        const auto entry = entries.find(version);
        if (entry == entries.end())
        {
            return {};
        }
        auto segment = entry->second.segment.lock();
        if (!segment)
        {
            entries.erase(entry);
            return {};
        }
        const auto idle = std::find(retained.begin(), retained.end(), segment);
        if (idle != retained.end())
        {
            retained.splice(retained.end(), retained, idle);
        }
        return {entry->second.offset, entry->second.bytes, std::move(segment), entry->second.identity};
    }

    void retain(const std::shared_ptr<const EditorSnapshotSegment> &segment)
    {
        segments.push_back(segment);
        if (segment->bytes <= idleBudget)
        {
            retained.push_back(segment);
            retainedBytes += segment->bytes;
        }
        while (retainedBytes > idleBudget)
        {
            // A live frame/read separately owns its segments, including those dropped from idle retention.
            retainedBytes -= retained.front()->bytes;
            retained.pop_front();
        }
    }

    void report(RuntimeContext &runtime)
    {
        uint64_t pinned = 0, idle = 0;
        segments.erase(std::remove_if(segments.begin(), segments.end(), [&](const auto &weak)
        {
            const auto segment = weak.lock();
            if (!segment)
            {
                return true;
            }
            const auto cached = std::find(retained.begin(), retained.end(), segment) != retained.end();
            if (segment.use_count() > (cached ? 2 : 1))
            {
                pinned += segment->bytes;
            }
            else
            {
                idle += segment->bytes;
            }
            return false;
        }), segments.end());
        for (auto entry = entries.begin(); entry != entries.end();)
        {
            if (entry->second.segment.expired())
            {
                entry = entries.erase(entry);
            }
            else
            {
                ++entry;
            }
        }
        runtime.metric("editorPreviewSnapshotPinnedBytes", double(pinned));
        runtime.metric("editorPreviewSnapshotIdleBytes", double(idle));
    }
};

class SnapshotCapture
{
public:
    SnapshotCapture(SnapshotStore &store, const std::filesystem::path &directory, std::shared_ptr<const void> owner)
        : store(store), directory(directory), owner(std::move(owner))
    {
        output.exceptions(std::ios::failbit | std::ios::badbit);
    }

    EditorTileSpan material(const std::string &library, int id, const PreviewAsset &source)
    {
        if (!source.current())
        {
            throw std::runtime_error("a material changed while the preview was being captured");
        }
        auto version = library + ':' + std::to_string(id) + ':' + source.version();
        if (auto span = store.find(version); span.bytes)
        {
            reused += span.bytes;
            return span;
        }
        const auto bytes = source.available ? readBytesUnicode(source.path) : std::vector<uchar>{};
        if (!source.current())
        {
            throw std::runtime_error("a material changed while the preview was being captured");
        }
        if (bytes.empty() || bytes.size() > size_t(INT_MAX))
        {
            return {};
        }
        constexpr uint64_t packSize = 32ull * 1024 * 1024;
        if (!current || current->bytes + bytes.size() > packSize)
        {
            seal();
            auto file = directory / "materials.bin";
            if (std::filesystem::exists(file))
            {
                file = directory / ("materials-" + std::to_string(++store.sequence) + ".bin");
            }
            current = std::make_shared<EditorSnapshotSegment>();
            current->file = std::move(file);
            current->owner = owner;
            newSegments.push_back(current);
            output.open(current->file, std::ios::binary);
        }
        if (store.nextIdentity == INT_MAX)
        {
            throw std::runtime_error("editor material cache exhausted its identifiers");
        }
        const EditorTileSpan span{current->bytes, bytes.size(), current, ++store.nextIdentity};
        output.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        current->bytes += bytes.size();
        written += bytes.size();
        pending.emplace_back(std::move(version), span);
        return span;
    }

    void seal()
    {
        if (current)
        {
            output.close();
            if (std::filesystem::file_size(current->file) != current->bytes)
            {
                throw std::runtime_error("incomplete editor material snapshot");
            }
            current.reset();
        }
    }

    void publish()
    {
        for (const auto &segment : newSegments)
        {
            store.retain(segment);
        }
        for (auto &[version, span] : pending)
        {
            store.entries.insert_or_assign(std::move(version), SnapshotStore::Entry{span.segment, span.offset, span.bytes, span.identity});
        }
        pending.clear();
        newSegments.clear();
    }

    uint64_t written = 0, reused = 0;

private:
    SnapshotStore &store;
    std::filesystem::path directory;
    std::shared_ptr<const void> owner;
    std::shared_ptr<EditorSnapshotSegment> current;
    std::vector<std::shared_ptr<const EditorSnapshotSegment>> newSegments;
    std::vector<std::pair<std::string, EditorTileSpan>> pending;
    std::ofstream output;
};

struct EditorFrame
{
    std::shared_ptr<const EditorTileRaster> raster;
    cv::Size tileSize;
    std::unordered_map<int, uint32_t> sharedTiles;
    std::vector<EditorTileSpan> tiles{{}};
    std::vector<uint32_t> cells;
    std::shared_ptr<const void> snapshotOwner;
    std::shared_ptr<ImageCache> pixels;

    void warmMaterials(const MosaicSelection &selection, const MosaicRequest &request, RuntimeContext &runtime,
                       bool newReference = false)
    {
        using Clock = std::chrono::steady_clock;
        const auto started = Clock::now();
        runtime.stage("decoding_preview_materials");
        const auto tileBytes = uint64_t(tileSize.width) * tileSize.height * 3;
        const auto sourceBytes = uint64_t(selection.featureWidth) * selection.featureHeight * 3;
        std::vector<size_t> distance(tiles.size(), std::numeric_limits<size_t>::max());
        std::vector<uint32_t> used;
        for (size_t i = 0; i < cells.size(); ++i)
        {
            const auto key = cells[i];
            if (!key)
            {
                continue;
            }
            if (distance[key] == std::numeric_limits<size_t>::max())
            {
                used.push_back(key);
            }
            const auto dx = std::abs(int(i % selection.columns) - selection.columns / 2);
            const auto dy = std::abs(int(i / selection.columns) - selection.rows / 2);
            distance[key] = std::min(distance[key], size_t(dx) + dy);
        }
        const size_t total = used.size();
        used.erase(std::remove_if(used.begin(), used.end(), [&](uint32_t key)
        {
            return tiles[key].bytes && pixels->findShared(raster->cacheKey(tiles[key], key), tileSize.width, tileSize.height);
        }), used.end());
        std::stable_sort(used.begin(), used.end(), [&](uint32_t a, uint32_t b)
        {
            return distance[a] < distance[b];
        });
        const auto report = [&](size_t completed, bool force)
        {
            runtime.advance("preview_pixel_bytes", pixels->cachedBytes(), -1, "bytes", force);
            runtime.advance("preview_materials", completed, total, "images", force);
        };
        const auto requested = request.config.threads > 0 ? unsigned(request.config.threads) :
            std::min(8u, std::max(1u, std::thread::hardware_concurrency()));
        const auto spill = std::min<uint64_t>(pixels->budget() / 8, 128ull * 1024 * 1024);
        const auto referenceBytes = newReference && selection.referencePixels ?
            selection.referencePixels->total() * selection.referencePixels->elemSize() : 0;
        // Until the desktop publishes the new reference, its periodic accounting only sees the previous reference.
        const auto referenceLease = referenceBytes ? pixels->tryWorkspace(referenceBytes, true, desktopPreviewFallbackBytes) : nullptr;
        const auto workerLimit = referenceBytes && !referenceLease ? 0 :
            std::min<size_t>({requested, used.size(), size_t(spill / std::max<uint64_t>(1, sourceBytes))});
        size_t processed = total - used.size(), offset = 0;
        std::atomic_size_t failed{0};
        report(processed, true);
        if (workerLimit)
        {
            WorkerPool pool(static_cast<unsigned>(workerLimit));
            while (offset < used.size())
            {
                runtime.checkCanceled();
                const auto budget = pixels->budget();
                const auto free = budget - std::min(budget, pixels->residentBytes());
                size_t count = 0;
                uint64_t bytes = 0, scratch = 0;
                while (count < pool.size() && offset + count < used.size())
                {
                    const auto &span = tiles[used[offset + count]];
                    if (tileBytes > free - bytes || span.bytes > free - bytes - tileBytes ||
                        sourceBytes > free - bytes - tileBytes - span.bytes)
                    {
                        break;
                    }
                    bytes += tileBytes + span.bytes + sourceBytes;
                    scratch += span.bytes + sourceBytes;
                    ++count;
                }
                if (!count)
                {
                    break;
                }
                auto workspace = pixels->tryWorkspace(scratch, false);
                if (!workspace)
                {
                    break;
                }
                pool.run(count, [&](size_t index)
                {
                    runtime.checkCanceled();
                    const auto key = used[offset + index];
                    if (!raster->loadBase(tiles[key], key, *pixels, false))
                    {
                        ++failed;
                    }
                });
                offset += count;
                processed += count;
                report(processed, false);
            }
        }
        report(processed, true);
        runtime.metric("editorPreviewDecodeMs", std::chrono::duration<double, std::milli>(Clock::now() - started).count());
        runtime.metric("editorPreviewDecodedMaterials", double(offset));
        runtime.metric("editorPreviewFailedMaterials", double(failed.load()));
        runtime.metric("editorPreviewDeferredMaterials", double(total - processed));
    }

    uint32_t storeTile(const MosaicSelection &selection, size_t position, SnapshotCapture &capture)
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
        auto span = capture.material(selection.libraryUuid.empty() ? selection.dbPath : selection.libraryUuid, id, asset->second);
        if (tiles.size() > size_t(INT_MAX))
        {
            throw std::runtime_error("editor preview snapshot is too large");
        }
        const auto key = static_cast<uint32_t>(tiles.size());
        tiles.push_back(std::move(span));
        sharedTiles.emplace(id, key);
        return key;
    }

    void prepareSnapshot(const MosaicSelection &selection, const MosaicRequest &request, const std::filesystem::path &files,
                         RuntimeContext &runtime, const EditorFrame *previous, SnapshotCapture *capture)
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
            selection.columns, selection.rows, tileSize.width, tileSize.height, selection.featureWidth, selection.featureHeight});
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
            snapshotOwner = previous->snapshotOwner;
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
            runtime.stage("writing_preview");
            const auto count = selection.imageIds.size();
            cells.reserve(count);
            runtime.advance("tiles", 0, count, "tiles");
            for (size_t position = 0; position < count; ++position)
            {
                runtime.checkCanceled();
                cells.push_back(storeTile(selection, position, *capture));
                runtime.advance("tiles", position + 1, count, "tiles", position + 1 == count);
            }
            capture->seal();
        }
        runtime.metric("editorPreviewSnapshotBytes", capture ? double(capture->written) : 0);
        runtime.metric("editorPreviewSnapshotReusedBytes", capture ? double(capture->reused) : 0);
        const auto snapshotEnd = Clock::now();
        runtime.metric("editorPreviewSnapshotMs", std::chrono::duration<double, std::milli>(snapshotEnd - snapshotStart).count());
    }
};

} // namespace

EditorPixels EditorTileRaster::loadBase(EditorTileSpan span, uint32_t key, ImageCache &base,
                                       bool allowEviction, bool retain) const
{
    if (!span.bytes)
    {
        return {};
    }
    return base.getSharedWithLoader(cacheKey(span, key), width, height, [&]
    {
        std::ifstream input(span.segment ? span.segment->file : file, std::ios::binary);
        return readSnapshot(input, span, {width, height});
    }, allowEviction, retain);
}

uint64_t EditorTileRaster::decodeWorkingBytes(const EditorTileSpan &span, bool includeOutput) const
{
    const auto decoded = uint64_t(std::max(width, sourceWidth)) * std::max(height, sourceHeight) * 3;
    return span.bytes + decoded + (includeOutput ? uint64_t(width) * height * 3 : 0);
}

int EditorTileRaster::cacheKey(const EditorTileSpan &span, uint32_t key) const
{
    return span.identity ? span.identity : int(key);
}

struct EditorSession::State
{
    std::shared_ptr<SnapshotStore> snapshots;
    LibraryIndexSession libraryIndex;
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
    m_state->snapshots = std::make_shared<SnapshotStore>();
}

EditorSession::~EditorSession() = default;

const MosaicSelection &EditorSession::selection() const
{
    return m_state->selection;
}

void EditorSession::reset()
{
    auto next = std::make_unique<State>();
    next->snapshots = m_state->snapshots;
    m_state = std::move(next);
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
    result.pixels = input.pixels ? std::move(input.pixels) :
        (state.frame.pixels ? state.frame.pixels : std::make_shared<ImageCache>(desktopPixelBudget(PreviewPixels::Shared, memoryPercent, 0)));
    const auto publish = [&](const MosaicSelection &selection, const EditorFrame &frame, const std::string &layout)
    {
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
    };
    if (state.canReuseSelection(input))
    {
        EditorFrame nextFrame;
        nextFrame.prepareSnapshot(state.selection, nextRequest, input.snapshot, runtime, &state.frame, nullptr);
        nextFrame.pixels = result.pixels;
        if (nextFrame.tileSize != state.frame.tileSize)
        {
            nextFrame.warmMaterials(state.selection, nextRequest, runtime);
        }
        runtime.backends(state.selection.featureBackend, state.selection.scoreBackend);
        runtime.metric("editorPreviewSelectionReused", 1);
        result.status = ServiceResult::success();
        result.reusedSelection = true;
        publish(state.selection, nextFrame, state.layout);
        runtime.checkCanceled();
        state.request = std::move(nextRequest);
        state.frame = std::move(nextFrame);
        state.snapshots->report(runtime);
        result.status = runtimeResult(std::move(result.status), runtime);
        return result;
    }
    // The workspace is scratch storage; the previously published frame and selection survive failures.
    state.workspaceCurrent = false;
    const std::atomic_bool canceled{false};
    const auto hotLibrary = std::getenv("MOSAICRAFT_BENCH_EDITOR_HOT_LIBRARY");
    auto *index = hotLibrary && std::string_view(hotLibrary) == "0" ? nullptr : &state.libraryIndex;
    result.status = MosaicService(index).preview(nextRequest, seed, workspace, canceled, nextSelection, runtime);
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
    nextFrame.snapshotOwner = input.snapshotOwner;
    SnapshotCapture capture(*state.snapshots, input.snapshot, std::move(input.snapshotOwner));
    nextFrame.prepareSnapshot(nextSelection, nextRequest, input.snapshot, runtime, nullptr, &capture);
    nextFrame.pixels = result.pixels;
    nextFrame.warmMaterials(nextSelection, nextRequest, runtime,
                            nextSelection.referencePixels != state.selection.referencePixels);
    runtime.metric("editorPreviewSelectionReused", 0);
    publish(nextSelection, nextFrame, layout);
    const auto sources = inputStamps(nextRequest, nextSelection);
    runtime.checkCanceled();
    capture.publish();
    state.selection = std::move(nextSelection);
    state.request = std::move(nextRequest);
    state.sources = sources;
    state.layout = std::move(layout);
    state.edits = std::move(input.edits);
    state.document = input.document;
    state.frame = std::move(nextFrame);
    state.workspaceCurrent = true;
    state.snapshots->report(runtime);
    result.status = runtimeResult(std::move(result.status), runtime);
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
    const auto oldKey = frame.cells[edit.position];
    const auto oldTileCount = frame.tiles.size();
    const auto existing = selection.assets.find(edit.imageId);
    const auto oldAsset = existing == selection.assets.end() ? std::optional<PreviewAsset>{} : existing->second;
    if (oldAsset && frame.sharedTiles.count(edit.imageId) && !oldAsset->current())
    {
        return {runtimeResult(runtimeFailure(runtime, 1, "the material changed; generate a new preview",
                                            "preview_stale"), runtime)};
    }
    auto nextEdits = state.edits;
    nextEdits.erase(std::remove_if(nextEdits.begin(), nextEdits.end(), [&](const EditorEdit &previous)
    {
        return previous.position == edit.position;
    }), nextEdits.end());
    nextEdits.push_back(edit);
    replaceAsset(selection, edit);
    try
    {
        const LibraryAccess access(selection.dbPath, false);
        if (!access.acquired())
        {
            throw std::runtime_error(access.error());
        }
        SnapshotCapture capture(*state.snapshots, frame.raster->file.parent_path(), frame.snapshotOwner);
        const auto key = frame.storeTile(selection, edit.position, capture);
        capture.seal();
        if (!key || !frame.tiles[key].bytes)
        {
            throw std::runtime_error("cannot read replacement preview tile");
        }
        const auto &span = frame.tiles[key];
        const auto scratch = frame.raster->decodeWorkingBytes(span);
        const auto base = frame.pixels->findShared(frame.raster->cacheKey(span, key), frame.tileSize.width, frame.tileSize.height);
        const auto workspace = base ? nullptr : frame.pixels->tryWorkspace(scratch, true, desktopPreviewFallbackBytes);
        if (!base && (!workspace || !frame.raster->loadBase(span, key, *frame.pixels, false)))
        {
            throw std::runtime_error("cannot read replacement preview tile");
        }
        auto result = EditorReplaceResult{ServiceResult::success(), key, span, selection.imageIds[edit.position]};
        runtime.checkCanceled();
        capture.publish();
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
        frame.cells[edit.position] = oldKey;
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
