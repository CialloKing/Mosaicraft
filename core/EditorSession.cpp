#include "EditorSession.h"

#include "ImageCache.h"
#include "DesktopPreviewMemory.h"
#include "LibraryAccess.h"
#include "MosaicPlanning.h"
#include "MosaicSelection.h"
#include "PreviewCandidates.h"
#include "TileCompositor.h"
#include "UnicodeIO.h"
#include "WorkerPool.h"

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <mutex>
#include <random>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

namespace mosaicraft
{

namespace
{
constexpr int previewEdge = 1800;
constexpr size_t maxPreviewSeed = 128 * hostMiB;
using Clock = std::chrono::steady_clock;

std::atomic<size_t> residentMaterials{0};
std::mutex materialAdmission;

struct ResidentMaterial
{
    explicit ResidentMaterial(std::vector<uint8_t> &&data) : bytes(std::move(data))
    {
        residentMaterials.fetch_add(bytes.capacity(), std::memory_order_relaxed);
    }

    ~ResidentMaterial()
    {
        residentMaterials.fetch_sub(bytes.capacity(), std::memory_order_relaxed);
    }

    const std::vector<uint8_t> bytes;
};

} // namespace

struct EditorMaterial
{
    std::mutex mutex;
    std::shared_ptr<const ResidentMaterial> resident;
    uint64_t offset = 0;
};

struct EditorMaterialFile
{
    std::mutex writer;
    uint64_t end = 0;
    std::vector<std::weak_ptr<EditorMaterial>> pending;
    std::atomic<size_t> pendingCount{0};
    std::atomic<Clock::time_point> retryAfter{Clock::time_point::min()};
};

namespace
{
class PreviewMaterialWriter
{
public:
    PreviewMaterialWriter(const std::filesystem::path &file, EditorMaterialFile &state, int memoryPercent)
        : m_file(file), m_state(state), m_lock(state.writer), m_offset(state.end), m_memoryPercent(memoryPercent)
    {
    }

    EditorTileSpan append(std::vector<uint8_t> &bytes)
    {
        const auto size = bytes.size();
        if (auto material = retain(bytes))
        {
            m_state.pending.emplace_back(material);
            m_state.pendingCount.store(m_state.pending.size(), std::memory_order_relaxed);
            return {0, size, std::move(material)};
        }
        return {appendDisk(bytes), size, {}};
    }

    uint64_t appendDisk(const std::vector<uint8_t> &bytes)
    {
        const auto size = bytes.size();
        if (size > uint64_t(std::numeric_limits<std::streamoff>::max()) - m_offset)
        {
            throw std::runtime_error("editor preview snapshot is too large");
        }
        if (!m_output.is_open())
        {
            auto mode = std::ios::binary;
            if (m_offset || std::filesystem::exists(m_file))
            {
                // 已发布的磁盘跨度仍可能被画布读取，不能截断文件。
                mode |= std::ios::in;
            }
            m_output.exceptions(std::ios::failbit | std::ios::badbit);
            m_output.open(m_file, mode);
            m_output.seekp(static_cast<std::streamoff>(m_offset));
        }
        m_output.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(size));
        const auto offset = m_offset;
        m_offset += size;
        return offset;
    }

    uint64_t close()
    {
        if (m_output.is_open())
        {
            m_output.close();
        }
        m_state.end = m_offset;
        return m_offset;
    }

private:
    std::shared_ptr<EditorMaterial> retain(std::vector<uint8_t> &bytes)
    {
        const std::lock_guard lock(materialAdmission);
        const auto resident = residentMaterials.load(std::memory_order_relaxed);
        const auto now = Clock::now();
        if (now >= m_nextSample)
        {
            m_limit = desktopPixelBudget(PreviewPixels::Snapshot, m_memoryPercent, resident);
            m_nextSample = now + std::chrono::seconds(1);
        }
        if (resident > m_limit || bytes.capacity() > m_limit - resident)
        {
            return {};
        }
        try
        {
            // 同一份压缩字节由会话、画布和在途读取共享，最后一个引用释放时归还预算。
            return EditorTileSpan::fromMemory(std::move(bytes)).compressed;
        }
        catch (const std::bad_alloc &)
        {
            return {};
        }
    }

    const std::filesystem::path &m_file;
    EditorMaterialFile &m_state;
    const std::lock_guard<std::mutex> m_lock;
    uint64_t m_offset;
    int m_memoryPercent;
    size_t m_limit = 0;
    Clock::time_point m_nextSample = Clock::time_point::min();
    std::ofstream m_output;
};

size_t overviewCacheBudget(int memoryPercent, size_t cachedBytes)
{
    const auto compressed = residentMaterials.load(std::memory_order_relaxed);
    const auto budget = desktopPixelBudget(PreviewPixels::Worker, memoryPercent, compressed + cachedBytes);
    return budget - std::min(budget, compressed);
}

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

cv::Mat decodeSnapshot(const std::vector<uint8_t> &bytes, cv::Size size, cv::Mat *native, cv::Size nativeSize)
{
    cv::Mat source;
    try
    {
        source = cv::imdecode(bytes, cv::IMREAD_COLOR);
    }
    catch (const cv::Exception &)
    {
        return {};
    }
    // 只交接已经解码到目标尺寸的像素。总览仍从源尺寸一次缩放。
    if (native && source.size() == nativeSize)
    {
        *native = source;
    }
    if (source.empty() || source.size() == size)
    {
        return source;
    }
    cv::Mat resized;
    cv::resize(source, resized, size, 0, 0, cv::INTER_AREA);
    return resized;
}

std::vector<uint8_t> readCompressed(std::istream &input, size_t bytes)
{
    if (!input)
    {
        return {};
    }
    std::vector<uint8_t> data(bytes);
    if (!input.read(reinterpret_cast<char *>(data.data()), static_cast<std::streamsize>(bytes)))
    {
        return {};
    }
    return data;
}

std::vector<uint8_t> captureMaterial(const PreviewAsset &source)
{
    if (!source.current())
    {
        throw std::runtime_error("a material changed while the preview was being captured");
    }
    std::vector<uint8_t> bytes;
    if (source.available && source.bytes && source.bytes <= uintmax_t(INT_MAX))
    {
        // 选图时已记录压缩文件大小，可直接填充最终缓冲区，前后仍校验源素材版本。
        std::ifstream input(u8path(source.path), std::ios::binary);
        bytes = readCompressed(input, static_cast<size_t>(source.bytes));
    }
    if (!source.current())
    {
        throw std::runtime_error("a material changed while the preview was being captured");
    }
    return bytes;
}

cv::Mat readSnapshot(std::ifstream &input, const std::filesystem::path &file, const EditorTileSpan &span, cv::Size size,
                     cv::Mat *native = nullptr, cv::Size nativeSize = {})
{
    auto offset = span.offset;
    if (span.compressed)
    {
        std::shared_ptr<const ResidentMaterial> resident;
        {
            const std::lock_guard lock(span.compressed->mutex);
            resident = span.compressed->resident;
            offset = span.compressed->offset;
        }
        if (resident)
        {
            return decodeSnapshot(resident->bytes, size, native, nativeSize);
        }
    }
    if (!span.bytes || span.bytes > uint64_t(INT_MAX) ||
        offset > uint64_t(std::numeric_limits<std::streamoff>::max()))
    {
        return {};
    }
    if (!input.is_open())
    {
        input.open(file, std::ios::binary);
    }
    input.clear();
    input.seekg(static_cast<std::streamoff>(offset));
    const auto bytes = readCompressed(input, static_cast<size_t>(span.bytes));
    return bytes.empty() ? cv::Mat{} : decodeSnapshot(bytes, size, native, nativeSize);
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

struct EditorFrame
{
    cv::Mat image, reference;
    std::shared_ptr<const EditorTileRaster> raster;
    std::shared_ptr<ImageCache> detailTiles;
    cv::Size tileSize;
    std::unordered_map<int, uint32_t> sharedTiles;
    std::vector<EditorTileSpan> tiles{{}};
    std::vector<uint32_t> cells;
    uint64_t snapshotBytes = 0;

    void paintOverview(size_t position, uint32_t key, const EditorTileSpan &span, std::ifstream &input, ImageCache &cache,
                       ImageCache *seed = nullptr)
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
                auto decoded = readSnapshot(input, raster->file, span, region.size(), seed ? &native : nullptr,
                                            {raster->width, raster->height});
                if (seed)
                {
                    // 同尺寸总览的缩放结果也是合法的高清素材。
                    seed->insertIfSpace(int(key), region.size() == cv::Size(raster->width, raster->height) ? decoded : native);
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

    uint32_t storeTile(const MosaicSelection &selection, size_t position, PreviewMaterialWriter &output)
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
        const auto key = appendTile(bytes, output);
        sharedTiles.emplace(id, key);
        return key;
    }

    uint32_t appendTile(std::vector<uint8_t> &bytes, PreviewMaterialWriter &output)
    {
        if (bytes.empty())
        {
            return 0;
        }
        if (tiles.size() > size_t(INT_MAX) || bytes.size() > std::numeric_limits<uint64_t>::max() - snapshotBytes)
        {
            throw std::runtime_error("editor preview snapshot is too large");
        }
        const auto key = static_cast<uint32_t>(tiles.size());
        tiles.push_back(output.append(bytes));
        snapshotBytes += tiles.back().bytes;
        return key;
    }

    void capture(const MosaicSelection &selection, PreviewMaterialWriter &output, RuntimeContext &runtime,
                 int requestedThreads)
    {
        runtime.stage("writing_preview");
        const auto count = selection.imageIds.size();
        cells.reserve(count);
        runtime.advance("tiles", 0, count, "tiles");
        const auto cpuCount = std::max(1u, std::thread::hardware_concurrency());
        const auto workers = std::min({4u, cpuCount, requestedThreads > 0 ? unsigned(requestedThreads) : cpuCount});
        if (workers == 1 || selection.assets.size() < 64)
        {
            for (size_t position = 0; position < count; ++position)
            {
                runtime.checkCanceled();
                cells.push_back(storeTile(selection, position, output));
                runtime.advance("tiles", position + 1, count, "tiles", position + 1 == count);
            }
            return;
        }

        struct Read
        {
            const PreviewAsset *source;
            uint32_t *key;
            std::vector<uint8_t> bytes;
        };
        constexpr size_t batchSize = 64, maxCells = 1024;
        const auto maxBytes = hostBufferBudget(16 * hostMiB, 128 * hostMiB, 32);
        std::vector<Read> reads;
        std::vector<const uint32_t *> pending;
        reads.reserve(batchSize);
        pending.reserve(maxCells);
        WorkerPool pool(workers);
        for (size_t position = 0; position < count;)
        {
            runtime.checkCanceled();
            size_t bytes = 0;
            reads.clear();
            pending.clear();
            for (; position < count && pending.size() < maxCells && reads.size() < batchSize; ++position)
            {
                const auto id = selection.imageIds[position];
                const auto previous = sharedTiles.find(id);
                if (previous != sharedTiles.end())
                {
                    pending.push_back(&previous->second);
                    continue;
                }
                const auto asset = selection.assets.find(id);
                if (asset == selection.assets.end())
                {
                    pending.push_back(nullptr);
                    continue;
                }
                const auto &source = asset->second;
                const auto expected = source.bytes <= uintmax_t(INT_MAX) ? static_cast<size_t>(source.bytes) : 0;
                // 超预算的单个素材独占一批，避免并行保留多个超大文件。
                if (!reads.empty() && expected > maxBytes - bytes)
                {
                    break;
                }
                bytes += std::min(expected, maxBytes);
                // unordered_map 扩容不会使元素指针失效，同批的重复格子共用这一项。
                auto &key = sharedTiles.emplace(id, 0).first->second;
                reads.push_back({&source, &key, {}});
                pending.push_back(&key);
            }
            if (!reads.empty())
            {
                pool.run(reads.size(), [&](size_t index)
                {
                    runtime.checkCanceled();
                    auto &read = reads[index];
                    read.bytes = captureMaterial(*read.source);
                });
                runtime.checkCanceled();
                // 读取并行，仍按首次出现的顺序分配快照键并写入同一个文件。
                for (auto &read : reads)
                {
                    *read.key = appendTile(read.bytes, output);
                }
            }
            for (const auto *key : pending)
            {
                cells.push_back(key ? *key : 0);
            }
            runtime.advance("tiles", position, count, "tiles", position == count);
        }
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
        uint64_t diskBytes = 0;
        raster = std::make_shared<const EditorTileRaster>(EditorTileRaster{snapshot,
            renderConfig.overlayStrength > 0 ? selection.referencePixels : nullptr, renderConfig.overlayStrength,
            selection.columns, selection.rows, tileSize.width, tileSize.height,
            previous ? previous->raster->materials : std::make_shared<EditorMaterialFile>()});
        if (renderConfig.overlayStrength > 0 && !raster->reference)
        {
            throw std::invalid_argument("editor preview requires reference pixels for overlay");
        }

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
            PreviewMaterialWriter output(raster->file, *raster->materials, memoryPercent);
            const auto captureStarted = Clock::now();
            capture(selection, output, runtime, renderConfig.threads);
            diskBytes = output.close();
            runtime.metric("editorPreviewCaptureMs", std::chrono::duration<double, std::milli>(
                Clock::now() - captureStarted).count());
        }
        runtime.metric("editorPreviewSnapshotBytes", previous ? 0 : double(snapshotBytes));
        runtime.metric("editorPreviewSnapshotDiskBytes", previous ? 0 : double(diskBytes));
        const auto composeStarted = Clock::now();
        composeOverview({static_cast<int>(width), static_cast<int>(height)}, renderConfig.threads, runtime,
                        memoryPercent);
        runtime.metric("editorPreviewComposeMs", std::chrono::duration<double, std::milli>(
            Clock::now() - composeStarted).count());
    }

    void composeOverview(cv::Size fullSize, int requestedThreads, RuntimeContext &runtime, int memoryPercent)
    {
        const double scale = std::min(1.0, double(previewEdge) / std::max(fullSize.width, fullSize.height));
        const cv::Size size(std::max(1, cvRound(fullSize.width * scale)),
                            std::max(1, cvRound(fullSize.height * scale)));
        // 总览缩小时有些格子不占像素，进度只统计实际绘制的格子。
        const int rows = std::min(raster->rows, size.height);
        const int columns = std::min(raster->columns, size.width);
        const auto total = size_t(rows) * columns;
        runtime.stage("composing_preview");
        runtime.advance("tiles", 0, total, "tiles", true);
        runtime.checkCanceled();
        image.create(size, CV_8UC3);
        if (raster->reference)
        {
            cv::resize(*raster->reference, reference, size, 0, 0, cv::INTER_AREA);
        }

        constexpr size_t chunkSize = 32;
        const auto cpuCount = std::max(1u, std::thread::hardware_concurrency());
        const auto threadLimit = std::min(cpuCount, requestedThreads > 0 ? static_cast<unsigned>(requestedThreads) : 8u);
        const auto workers = std::min<size_t>(threadLimit, (total + chunkSize - 1) / chunkSize);
        const auto budget = overviewCacheBudget(memoryPercent, 0);
        // 在相同构建中比较两种交接策略。动态档把显示对象和缓存索引也计入额度。
        const auto *policy = std::getenv("MOSAICRAFT_PREVIEW_SEED");
        const bool dynamicSeed = policy && std::string_view(policy) == "dynamic";
        const auto detailBudget = dynamicSeed ? budget / 4 : std::min(maxPreviewSeed, budget / 4);
        const auto tileBytes = uint64_t(raster->width) * raster->height * 3;
        constexpr uint64_t entryBytes = 256; // cv::Mat、QImage、缓存节点和共享所有权的保守估算。
        const auto seedCount = dynamicSeed
            ? std::min<uint64_t>(total, detailBudget / (tileBytes + entryBytes))
            : std::min<uint64_t>(2048, detailBudget / tileBytes);
        const auto seedColumns = std::min<size_t>(columns, static_cast<size_t>(
            std::clamp(std::sqrt(seedCount * 2.0 * raster->height / raster->width), 1.0, double(seedCount + 1))));
        const auto seedRows = std::min<size_t>(rows, seedCount / seedColumns);
        if (seedRows)
        {
            detailTiles = std::make_shared<ImageCache>(detailBudget);
        }
        ImageCache cache(budget - (detailTiles ? detailBudget : 0));
        auto nextSample = Clock::now() + std::chrono::seconds(1);
        std::atomic<size_t> next{0};
        std::mutex progressMutex;
        size_t completed = 0;
        const auto paint = [&](size_t)
        {
            try
            {
                std::ifstream input;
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
                        paintOverview(position, key, tiles[key], input, cache, seed);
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
};

} // namespace

EditorTileSpan EditorTileSpan::fromMemory(std::vector<uint8_t> &&bytes)
{
    auto material = std::make_shared<EditorMaterial>();
    material->resident = std::make_shared<ResidentMaterial>(std::move(bytes));
    return {0, material->resident->bytes.size(), std::move(material)};
}

size_t editorSnapshotResidentBytes()
{
    return residentMaterials.load(std::memory_order_relaxed);
}

bool EditorTileRaster::canSpillMaterials() const
{
    return materials && materials->pendingCount.load(std::memory_order_relaxed) &&
           Clock::now() >= materials->retryAfter.load(std::memory_order_relaxed);
}

size_t EditorTileRaster::spillMaterials(size_t bytes, const std::atomic_bool *canceled) const
{
    if (!bytes || !canSpillMaterials())
    {
        return 0;
    }
    try
    {
        PreviewMaterialWriter output(file, *materials, 0);
        auto &pending = materials->pending;
        struct Written
        {
            std::shared_ptr<EditorMaterial> entry;
            uint64_t offset;
        };
        std::vector<Written> written;
        auto remaining = pending.size();
        size_t migrated = 0;
        // 每次让出写锁，给手动换图留机会。单个大素材可独占一批。
        while (remaining && pending.size() - remaining < 256 && migrated < bytes)
        {
            if (canceled && canceled->load(std::memory_order_relaxed))
            {
                return 0;
            }
            auto entry = pending[--remaining].lock();
            if (entry)
            {
                const auto &data = entry->resident->bytes;
                if (migrated && data.capacity() > bytes - migrated)
                {
                    ++remaining;
                    break;
                }
                const auto offset = output.appendDisk(data);
                migrated += data.capacity();
                written.push_back({std::move(entry), offset});
            }
        }
        if (canceled && canceled->load(std::memory_order_relaxed))
        {
            return 0;
        }
        output.close();
        // 写入失败时没有跨度被发布。在途解码保有自己的压缩字节引用。
        for (const auto &item : written)
        {
            const std::lock_guard lock(item.entry->mutex);
            item.entry->offset = item.offset;
            item.entry->resident.reset();
        }
        pending.resize(remaining);
        materials->pendingCount.store(remaining, std::memory_order_relaxed);
        return migrated;
    }
    catch (const std::exception &)
    {
        materials->retryAfter.store(Clock::now() + std::chrono::seconds(5), std::memory_order_relaxed);
        return 0;
    }
}

EditorPixels EditorTileRaster::load(const EditorTileSpan &span, uint32_t key, size_t position, ImageCache &base) const
{
    const auto native = base.getSharedWithLoader(int(key), width, height, [&]
    {
        std::ifstream input;
        return readSnapshot(input, file, span, {width, height});
    });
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
    const auto publish = [&](const MosaicSelection &selection, EditorFrame &frame, const std::string &layout)
    {
        result.overview = std::make_shared<const cv::Mat>(frame.image);
        result.reference = selection.referencePixels;
        result.raster = frame.raster;
        result.detailTiles = std::move(frame.detailTiles);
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
    const DesktopOutputScope memory;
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
        ImageCache cache(overviewCacheBudget(memoryPercent, 0));
        const auto &span = frame.tiles[key];
        if (!frame.raster->load(span, key, edit.position, cache))
        {
            throw std::runtime_error("cannot read replacement preview tile");
        }
        frame.image = oldOverview.clone();
        std::ifstream input;
        frame.paintOverview(edit.position, key, span, input, cache);
        auto result = EditorReplaceResult{ServiceResult::success(), std::make_shared<const cv::Mat>(frame.image),
                                          key, frame.tiles[key], selection.imageIds[edit.position]};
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
