#include "EditorFrame.h"
#include "core/library/storage/Database.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/image/ImageFile.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/output/TileCompositor.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"
#include "core/library/storage/LibraryAccess.h"

#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>
#include <thread>
#include <unordered_map>

namespace mosaicraft
{
namespace editor_detail
{
namespace
{
constexpr int previewEdge = 1800;

int boundary(int cell, int cells, int pixels)
{
    return static_cast<int>((int64_t(cell) * pixels + cells - 1) / cells);
}

// 先画中间的一块，再画其余互不重叠的格子。用全图顺序填满缓存只会预热画布的一侧。
size_t overviewCell(size_t index, size_t columns, size_t rows, size_t seedColumns, size_t seedRows)
{
    const auto top = (rows - seedRows) / 2;
    const auto left = (columns - seedColumns) / 2;
    const auto seeded = seedColumns * seedRows;
    if (index < seeded)
    {
        return (top + index / seedColumns) * columns + left + index % seedColumns;
    }
    index -= seeded;
    if (index < top * columns)
    {
        return index;
    }
    index -= top * columns;
    const auto sideColumns = columns - seedColumns;
    if (index < seedRows * sideColumns)
    {
        const auto side = index % sideColumns;
        return (top + index / sideColumns) * columns + side + (side >= left ? seedColumns : 0);
    }
    return index + (top + seedRows) * columns - seedRows * sideColumns;
}
} // namespace

cv::Rect EditorFrame::overviewRegion(int column, int row) const
{
    const auto left = boundary(column, raster->columns, image.cols);
    const auto right = boundary(column + 1, raster->columns, image.cols);
    const auto top = boundary(row, raster->rows, image.rows);
    const auto bottom = boundary(row + 1, raster->rows, image.rows);
    return {left, top, right - left, bottom - top};
}

void EditorFrame::paintPixels(size_t position, const cv::Mat &pixels)
{
    if (pixels.empty())
    {
        return;
    }
    const auto region = overviewRegion(int(position % raster->columns), int(position / raster->columns));
    auto target = image(region);
    ImageCache::resizeTile(pixels, region.size()).copyTo(target);
    if (!reference.empty())
    {
        cv::addWeighted(target, 1 - raster->overlay, reference(region), raster->overlay, 0, target);
    }
}

void EditorFrame::createOverview(cv::Size fullSize, const cv::Mat &saved)
{
    const double scale = std::min(1.0, double(previewEdge) / std::max(fullSize.width, fullSize.height));
    const cv::Size size(std::max(1, cvRound(fullSize.width * scale)),
                        std::max(1, cvRound(fullSize.height * scale)));
    if (!saved.empty() && (saved.type() != CV_8UC3 || saved.size() != size))
    {
        throw std::invalid_argument("invalid saved preview overview");
    }
    image = saved.empty() ? cv::Mat::zeros(size, CV_8UC3) : saved;
    if (raster->reference)
    {
        reference = raster->reference->scaledWindow(size, {{}, size});
    }
}

void EditorFrame::bindMaterials(const MosaicSelection &selection, RuntimeContext &runtime)
{
    // Publish immutable file references only. The canvas reads and verifies compressed pixels on demand.
    cells.reserve(selection.imageIds.size());
    for (int id : selection.imageIds)
    {
        runtime.checkCanceled();
        if (id <= 0)
        {
            cells.push_back(0);
            continue;
        }
        auto [entry, inserted] = sharedTiles.try_emplace(id, static_cast<uint32_t>(tiles.size()));
        if (inserted)
        {
            const auto &asset = selection.assets.at(id);
            if (!asset.available || !asset.bytes)
            {
                throw std::runtime_error("missing preview material: " + asset.path);
            }
            auto material = std::make_shared<EditorMaterial>();
            material->source = std::make_unique<const PreviewAsset>(asset);
            tiles.push_back({0, asset.bytes, std::move(material)});
        }
        cells.push_back(entry->second);
    }
}

void EditorFrame::paintOverview(size_t position, uint32_t key, const EditorTileSpan &span, ImageCache &cache,
                   ImageCache *seed)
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
            cv::Mat native;
            const auto original = raster->original(span, key);
            if (original)
            {
                native = *original;
            }
            auto decoded = ImageCache::resizeTile(native, region.size());
            if (seed)
            {
                seed->insertIfSpace(int(key), native, true);
            }
            return decoded;
        });
        if (pixels)
        {
            pixels->copyTo(tile);
            if (!reference.empty())
            {
                cv::addWeighted(tile, 1 - raster->overlay, reference(region), raster->overlay, 0, tile);
            }
            return;
        }
    }
    tile.setTo(cv::Scalar());
}

uint32_t EditorFrame::storeTile(const MosaicSelection &selection, size_t position, PreviewMaterialWriter &output)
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
    auto bytes = captureMaterial(asset->second);
    const auto key = appendTile(std::make_shared<const std::vector<uint8_t>>(std::move(bytes)), output);
    sharedTiles.emplace(id, key);
    return key;
}

uint32_t EditorFrame::appendTile(const MaterialBytes &bytes, PreviewMaterialWriter &output)
{
    if (bytes->empty())
    {
        return 0;
    }
    if (tiles.size() > size_t(INT_MAX) || bytes->size() > std::numeric_limits<uint64_t>::max() - snapshotBytes)
    {
        throw std::runtime_error("editor preview snapshot is too large");
    }
    const auto key = static_cast<uint32_t>(tiles.size());
    tiles.push_back(output.append(bytes));
    snapshotBytes += tiles.back().bytes;
    return key;
}

void EditorFrame::compose(const MosaicSelection &selection, const MosaicRequest &request, const std::filesystem::path &files,
             RuntimeContext &runtime, int memoryPercent, cv::Size viewport, const EditorFrame *previous,
             const cv::Mat &saved)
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
    const cv::Size fullSize(static_cast<int>(width), static_cast<int>(height));
    uint64_t diskBytes = 0;
    raster = std::make_shared<const EditorTileRaster>(EditorTileRaster{snapshot,
        renderConfig.overlayStrength > 0 ? selection.referencePixels : nullptr, renderConfig.overlayStrength,
        selection.columns, selection.rows, tileSize.width, tileSize.height,
        previous ? previous->raster->materials : std::make_shared<EditorMaterialFile>()});
    if (renderConfig.overlayStrength > 0 && !raster->reference)
    {
        throw std::invalid_argument("editor preview requires reference pixels for overlay");
    }
    createOverview(fullSize, saved);

    if (!saved.empty())
    {
        bindMaterials(selection, runtime);
    }
    else if (previous)
    {
        sharedTiles = previous->sharedTiles;
        tiles = previous->tiles;
        cells = previous->cells;
        snapshotBytes = previous->snapshotBytes;
        const auto originalBytes = uint64_t(selection.featureWidth) * selection.featureHeight * 3;
        composeOverview(renderConfig.threads, runtime, memoryPercent, originalBytes, viewport);
    }
    else
    {
        // 保存原始压缩字节，旧预览可在图库同步后重建同一张原尺寸贴图。
        if (!std::filesystem::is_directory(files) || !std::filesystem::is_empty(files))
        {
            throw std::invalid_argument("editor preview requires an empty temporary directory");
        }
        std::unique_ptr<LibraryAccess> access;
        if (!selection.dbPath.empty())
        {
            access = std::make_unique<LibraryAccess>(selection.dbPath, false);
            if (!access->acquired())
            {
                throw std::runtime_error(access->error());
            }
        }
        const auto captureStarted = Clock::now();
        try
        {
            PreviewMaterialWriter output(raster->file, *raster->materials, memoryPercent);
            capture(selection, output, runtime, renderConfig.threads, memoryPercent, viewport);
            const auto closeStarted = Clock::now();
            diskBytes = output.close();
            runtime.metric("editorPreviewSnapshotCloseMs", std::chrono::duration<double, std::milli>(
                Clock::now() - closeStarted).count());
            runtime.checkCanceled();
        }
        catch (...)
        {
            // 此文件属于未发布的帧；旧帧始终持有自己的快照。
            std::error_code ignored;
            std::filesystem::remove(snapshot, ignored);
            throw;
        }
        runtime.metric("editorPreviewCaptureMs", std::chrono::duration<double, std::milli>(
            Clock::now() - captureStarted).count());
    }
    runtime.metric("editorPreviewSnapshotBytes", previous ? 0 : double(snapshotBytes));
    runtime.metric("editorPreviewSnapshotDiskBytes", previous ? 0 : double(diskBytes));
    runtime.metric("editorPreviewSeedBytes", detailTiles ? double(detailTiles->cachedBytes()) : 0);
}

void EditorFrame::composeOverview(int requestedThreads, RuntimeContext &runtime, int memoryPercent, uint64_t originalBytes,
                     cv::Size viewport)
{
    const auto size = image.size();
    // 总览缩小时有些格子不占像素，进度只统计实际绘制的格子。
    const int rows = std::min(raster->rows, size.height);
    const int columns = std::min(raster->columns, size.width);
    const auto total = size_t(rows) * columns;
    runtime.stage("composing_preview");
    runtime.advance("tiles", 0, total, "tiles", true);
    runtime.checkCanceled();
    constexpr size_t chunkSize = 32;
    const auto workers = std::min<size_t>(cpuLimit(requestedThreads), (total + chunkSize - 1) / chunkSize);
    const auto budget = overviewCacheBudget(memoryPercent, 0);
    const auto tileBytes = uint64_t(raster->width) * raster->height * 3;
    const auto view = viewport.empty() ? size : viewport;
    const auto seedColumns = std::min<size_t>(columns, 1 + size_t(view.width) / raster->width);
    const auto seedRows = std::min<size_t>(rows, 1 + size_t(view.height) / raster->height);
    const auto seedCount = seedColumns * seedRows;
    const auto detailBudget = static_cast<size_t>(std::min<uint64_t>(budget / 4,
        seedCount * std::max(tileBytes, originalBytes)));
    detailTiles = raster->decodedCache();
    detailTiles->setBudget(std::max(detailBudget, detailTiles->cachedBytes()));
    ImageCache cache(budget - (detailTiles ? detailBudget : 0));
    auto nextSample = Clock::now() + std::chrono::seconds(1);
    std::atomic<size_t> next{0};
    std::mutex progressMutex;
    size_t completed = 0;
    const auto paint = [&](size_t)
    {
        try
        {
            for (auto first = next.fetch_add(chunkSize); first < total; first = next.fetch_add(chunkSize))
            {
                const auto end = std::min(first + chunkSize, total);
                for (auto tile = first; tile < end; ++tile)
                {
                    if (runtime.cancellationRequested())
                    {
                        return;
                    }
                    const auto cell = seedRows ? overviewCell(tile, columns, rows, seedColumns, seedRows) : tile;
                    // 当网格密于总览像素时，取包含该像素的原网格坐标。
                    const auto row = int64_t(cell / columns) * raster->rows / rows;
                    const auto column = int64_t(cell % columns) * raster->columns / columns;
                    const auto position = size_t(row) * raster->columns + column;
                    const auto key = cells[position];
                    const auto seed = tile < seedColumns * seedRows ? detailTiles.get() : nullptr;
                    paintOverview(position, key, tiles[key], cache, seed);
                }
                // 整块完成后报告，保证并行完成的计数有序。
                const std::lock_guard lock(progressMutex);
                completed += end - first;
                const auto now = Clock::now();
                if (now >= nextSample)
                {
                    const auto seeded = detailTiles ? detailTiles->cachedBytes() : 0;
                    const auto current = overviewCacheBudget(memoryPercent, cache.cachedBytes() + seeded);
                    const auto reserved = detailTiles ? std::min(detailBudget, current / 4) : 0;
                    if (detailTiles)
                    {
                        detailTiles->setBudget(reserved);
                    }
                    cache.setBudget(current - reserved);
                    nextSample = now + std::chrono::seconds(1);
                }
                if (completed < total)
                {
                    runtime.advance("tiles", completed, total, "tiles");
                }
            }
        }
        catch (...)
        {
            // 让其他线程完成当前块后退出，由线程池把原异常带回任务线程。
            next.store(total);
            throw;
        }
    };
    if (workers == 1)
    {
        paint(0);
    }
    else
    {
        WorkerPool pool(static_cast<unsigned>(workers));
        pool.run(workers, paint);
    }
    runtime.checkCanceled();
    runtime.metric("editorPreviewSeedBytes", detailTiles ? double(detailTiles->cachedBytes()) : 0);
    runtime.metric("editorPreviewSeedCells", double(seedColumns * seedRows));
    runtime.advance("tiles", total, total, "tiles", true);
}
} // namespace editor_detail

using namespace editor_detail;

EditorPreviewResult buildEditorPreview(EditorPreviewLayout layout, RuntimeContext &runtime, int memoryPercent)
{
    const auto cellCount = uint64_t(layout.columns) * layout.rows;
    if (layout.columns <= 0 || layout.rows <= 0 || cellCount > uint64_t(INT_MAX) ||
        layout.imageIds.size() != cellCount || layout.matchTileWidth <= 0 || layout.matchTileHeight <= 0 ||
        layout.snapshot.empty())
    {
        throw std::invalid_argument("invalid editor preview layout");
    }

    MosaicSelection selection;
    selection.columns = layout.columns;
    selection.rows = layout.rows;
    selection.featureWidth = layout.matchTileWidth;
    selection.featureHeight = layout.matchTileHeight;
    selection.dbPath = layout.libraryPath;
    selection.imageIds = std::move(layout.imageIds);
    selection.referencePixels = layout.referencePixels;
    selection.assets.reserve(layout.materials.size());
    for (const auto &material : layout.materials)
    {
        if (material.id <= 0 || material.path.empty() ||
            (material.verifyContent && (material.sha256.size() != 64 || material.bytes == 0 ||
                                         material.width <= 0 || material.height <= 0)) ||
            !selection.assets.emplace(material.id, PreviewAsset{}).second)
        {
            throw std::invalid_argument("invalid editor preview material");
        }
        auto &asset = selection.assets.at(material.id);
        asset.path = material.path;
        asset.hash = material.sha256;
        asset.bytes = material.bytes;
        asset.modified = material.modified;
        asset.available = material.available;
        asset.verifyContent = material.verifyContent;
        asset.expectedWidth = material.width;
        asset.expectedHeight = material.height;
    }
    for (const auto id : selection.imageIds)
    {
        if (id < 0 || (id > 0 && !selection.assets.count(id)))
        {
            throw std::invalid_argument("editor preview layout references an unknown material");
        }
    }
    if (layout.config.overlayStrength > 0 && !layout.referencePixels)
    {
        throw std::invalid_argument("editor preview requires reference pixels for overlay");
    }

    MosaicRequest request;
    request.config = layout.config;
    EditorFrame frame;
    frame.compose(selection, request, layout.snapshot, runtime, memoryPercent, layout.viewportPixels,
                  nullptr, layout.savedOverview);
    runtime.checkCanceled();

    EditorPreviewResult result;
    result.status = runtimeResult(ServiceResult::success(), runtime);
    result.overview = std::make_shared<const cv::Mat>(frame.image);
    if (layout.referencePixels && !layout.referencePixels->resident().empty())
    {
        result.reference = std::make_shared<const cv::Mat>(layout.referencePixels->resident());
    }
    else
    {
        result.referenceSource = layout.referencePixels;
    }
    result.snapshot = frame.raster->file.parent_path();
    result.raster = std::move(frame.raster);
    result.detailTiles = std::move(frame.detailTiles);
    result.cells = std::move(frame.cells);
    result.imageIds = std::move(selection.imageIds);
    result.tiles = std::move(frame.tiles);
    result.seed = layout.seed;
    result.columns = layout.columns;
    result.rows = layout.rows;
    result.tileWidth = frame.tileSize.width;
    result.tileHeight = frame.tileSize.height;
    result.layout = std::move(layout.layout);
    return result;
}
} // namespace mosaicraft
