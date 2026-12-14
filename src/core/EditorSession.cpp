#include "EditorSession.h"

#include "ImageCache.h"
#include "ImageFile.h"
#include "DesktopPreviewMemory.h"
#include "LibraryAccess.h"
#include "MosaicPlanning.h"
#include "MosaicSelection.h"
#include "PreviewCandidates.h"
#include "PreviewEvaluation.h"
#include "TileCompositor.h"
#include "UnicodeIO.h"
#include "WorkerPool.h"
#include "third_party/picosha2/picosha2.h"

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
#include <future>
#include <limits>
#include <mutex>
#include <random>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>
#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace mosaicraft
{

namespace
{
constexpr int previewEdge = 1800;
using MaterialBytes = std::shared_ptr<const std::vector<uint8_t>>;
using Clock = std::chrono::steady_clock;

std::atomic<size_t> residentMaterials{0};
std::mutex materialAdmission;

struct ResidentMaterial
{
    explicit ResidentMaterial(MaterialBytes data) : owner(std::move(data)), bytes(*owner)
    {
        residentMaterials.fetch_add(bytes.capacity(), std::memory_order_relaxed);
    }

    ~ResidentMaterial()
    {
        residentMaterials.fetch_sub(bytes.capacity(), std::memory_order_relaxed);
    }

    const MaterialBytes owner;
    const std::vector<uint8_t> &bytes;
};

} // namespace

struct EditorMaterial
{
    std::mutex mutex;
    std::shared_ptr<const ResidentMaterial> resident;
    uint64_t offset = 0;
};

// 每个快照有自己的解码键空间，追加素材时已发布的键保持不变。
class PreviewDecodedCache final : public ImageCache
{
public:
    PreviewDecodedCache() : ImageCache(0) {}
};

struct EditorMaterialFile
{
    ~EditorMaterialFile()
    {
#ifdef _WIN32
        if (reader != INVALID_HANDLE_VALUE)
        {
            CloseHandle(reader);
        }
#else
        if (reader >= 0)
        {
            close(reader);
        }
#endif
    }

    std::vector<uint8_t> read(const std::filesystem::path &path, uint64_t offset, size_t length)
    {
        // 一个快照保留一个句柄。按偏移读，解码不持有读锁或写锁。
        std::unique_lock lock(readerMutex);
#ifdef _WIN32
        if (reader == INVALID_HANDLE_VALUE)
        {
            reader = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        }
        const auto input = reader;
        lock.unlock();
        if (input == INVALID_HANDLE_VALUE)
        {
            return {};
        }
        std::vector<uint8_t> bytes(length);
        OVERLAPPED position{};
        position.Offset = static_cast<DWORD>(offset);
        position.OffsetHigh = static_cast<DWORD>(offset >> 32);
        DWORD count = 0;
        if (!ReadFile(input, bytes.data(), static_cast<DWORD>(length), &count, &position) || count != length)
        {
            return {};
        }
#else
        if (reader < 0)
        {
            reader = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        }
        const auto input = reader;
        lock.unlock();
        if (input < 0 || offset > uint64_t(std::numeric_limits<off_t>::max()) - length)
        {
            return {};
        }
        std::vector<uint8_t> bytes(length);
        size_t completed = 0;
        while (completed < length)
        {
            const auto count = pread(input, bytes.data() + completed, length - completed, static_cast<off_t>(offset + completed));
            if (count < 0 && errno == EINTR)
            {
                continue;
            }
            if (count <= 0)
            {
                return {};
            }
            completed += static_cast<size_t>(count);
        }
#endif
        return bytes;
    }

    std::shared_ptr<ImageCache> decoded = std::make_shared<PreviewDecodedCache>();
    std::mutex writer;
    uint64_t end = 0;
    double spillBytesPerSecond = 0;
    std::vector<std::weak_ptr<EditorMaterial>> pending;
    std::atomic<size_t> pendingCount{0};
    std::atomic<Clock::time_point> retryAfter{Clock::time_point::min()};
    std::mutex readerMutex;
#ifdef _WIN32
    HANDLE reader = INVALID_HANDLE_VALUE;
#else
    int reader = -1;
#endif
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

    EditorTileSpan append(const MaterialBytes &bytes)
    {
        const auto size = bytes->size();
        if (auto material = retain(bytes))
        {
            m_state.pending.emplace_back(material);
            m_state.pendingCount.store(m_state.pending.size(), std::memory_order_relaxed);
            return {0, size, std::move(material)};
        }
        return {appendDisk(*bytes), size, {}};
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
    std::shared_ptr<EditorMaterial> retain(const MaterialBytes &bytes)
    {
        const std::lock_guard lock(materialAdmission);
        const auto resident = residentMaterials.load(std::memory_order_relaxed);
        const auto now = Clock::now();
        if (now >= m_nextSample)
        {
            m_limit = desktopPixelBudget(PreviewPixels::Snapshot, m_memoryPercent, resident);
            m_nextSample = now + std::chrono::seconds(1);
        }
        if (resident > m_limit || bytes->capacity() > m_limit - resident)
        {
            return {};
        }
        try
        {
            // 同一份压缩字节由会话、画布和在途读取共享，最后一个引用释放时归还预算。
            auto material = std::make_shared<EditorMaterial>();
            material->resident = std::make_shared<ResidentMaterial>(bytes);
            return material;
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

cv::Mat decodeSnapshot(const std::vector<uint8_t> &bytes, cv::Size size)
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
    if (source.empty() || size.empty() || source.size() == size)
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
    if (source.available && needsFileDecoder(source.bytes))
    {
        // 快照中的压缩块要交给 imdecode。超长源文件直接解码，只在快照中保存无损 BGR 副本。
        ImageFile file(source.path);
        if (file.length != source.bytes || (!source.verifyContent && !source.current()))
        {
            throw std::runtime_error("a material changed while the preview was being captured");
        }
        if (source.verifyContent)
        {
            picosha2::hash256_one_by_one hash;
            file.readBlocks([&](const uint8_t *data, size_t count)
            {
                hash.process(data, data + count);
                return true;
            });
            hash.finish();
            if (picosha2::get_hash_hex_string(hash) != source.hash)
            {
                throw std::runtime_error("project material checksum mismatch: " + source.path);
            }
        }
        const auto pixels = file.decode();
        std::vector<uint8_t> bytes;
        if (pixels.empty() || (!source.verifyContent && !source.current()) ||
            !cv::imencode(".png", pixels, bytes, {cv::IMWRITE_PNG_COMPRESSION, 1}))
        {
            throw std::runtime_error("cannot capture preview material: " + source.path);
        }
        return bytes;
    }
    if (source.verifyContent)
    {
        // 便携素材的摘要校验与快照共用同一份字节，避免校验后再读一次文件。
        std::error_code error;
        if (!source.available || !source.bytes ||
            std::filesystem::file_size(u8path(source.path), error) != source.bytes || error)
        {
            throw std::runtime_error("project material is missing, truncated or has an invalid size: " + source.path);
        }
        std::ifstream input(u8path(source.path), std::ios::binary);
        auto bytes = readCompressed(input, static_cast<size_t>(source.bytes));
        if (bytes.size() != source.bytes || input.peek() != std::char_traits<char>::eof() || input.bad() ||
            picosha2::hash256_hex_string(bytes) != source.hash)
        {
            throw std::runtime_error("project material checksum mismatch: " + source.path);
        }
        return bytes;
    }
    if (!source.current())
    {
        throw std::runtime_error("a material changed while the preview was being captured");
    }
    std::vector<uint8_t> bytes;
    if (source.available && source.bytes)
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

cv::Mat readSnapshot(EditorMaterialFile *materials, const std::filesystem::path &file, const EditorTileSpan &span, cv::Size size)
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
            return decodeSnapshot(resident->bytes, size);
        }
    }
    if (!span.bytes || span.bytes > uint64_t(INT_MAX) ||
        offset > uint64_t(std::numeric_limits<std::streamoff>::max()))
    {
        return {};
    }
    if (materials)
    {
        const auto bytes = materials->read(file, offset, static_cast<size_t>(span.bytes));
        return bytes.empty() ? cv::Mat{} : decodeSnapshot(bytes, size);
    }
    std::ifstream input(file, std::ios::binary);
    input.seekg(static_cast<std::streamoff>(offset));
    const auto bytes = readCompressed(input, static_cast<size_t>(span.bytes));
    return bytes.empty() ? cv::Mat{} : decodeSnapshot(bytes, size);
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

    cv::Rect overviewRegion(int column, int row) const
    {
        const auto left = boundary(column, raster->columns, image.cols);
        const auto right = boundary(column + 1, raster->columns, image.cols);
        const auto top = boundary(row, raster->rows, image.rows);
        const auto bottom = boundary(row + 1, raster->rows, image.rows);
        return {left, top, right - left, bottom - top};
    }

    void paintPixels(size_t position, const cv::Mat &pixels)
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

    void createOverview(cv::Size fullSize)
    {
        const double scale = std::min(1.0, double(previewEdge) / std::max(fullSize.width, fullSize.height));
        const cv::Size size(std::max(1, cvRound(fullSize.width * scale)),
                            std::max(1, cvRound(fullSize.height * scale)));
        image = cv::Mat::zeros(size, CV_8UC3);
        if (raster->reference)
        {
            reference = raster->reference->scaledWindow(size, {{}, size});
        }
    }

    void paintOverview(size_t position, uint32_t key, const EditorTileSpan &span, ImageCache &cache,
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
        const auto key = appendTile(std::make_shared<const std::vector<uint8_t>>(std::move(bytes)), output);
        sharedTiles.emplace(id, key);
        return key;
    }

    uint32_t appendTile(const MaterialBytes &bytes, PreviewMaterialWriter &output)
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

    void capture(const MosaicSelection &selection, PreviewMaterialWriter &output, RuntimeContext &runtime,
                 int requestedThreads, int memoryPercent, cv::Size viewport)
    {
        const auto captureStartedAt = Clock::now();
        // 首次发布只保留中心工作集，后台高清有自己的调度时机。
        const auto view = viewport.empty() ? image.size() : viewport;
        const auto seedCols = std::min<int64_t>(raster->columns, 1 + int64_t(view.width) / raster->width);
        const auto seedRows = std::min<int64_t>(raster->rows, 1 + int64_t(view.height) / raster->height);
        const auto startCol = (raster->columns - seedCols) / 2;
        const auto startRow = (raster->rows - seedRows) / 2;
        const uint64_t featureBytes = uint64_t(selection.featureWidth) * selection.featureHeight * 3;
        const auto decodedBytes = [&](const PreviewAsset &asset)
        {
            return asset.verifyContent
                ? uint64_t(asset.expectedWidth) * asset.expectedHeight * 3
                : featureBytes;
        };
        struct Material
        {
            const PreviewAsset *source;
            uint32_t key = 0;
            std::vector<size_t> display, seed;
        };
        std::vector<Material> materials;
        std::unordered_map<int, size_t> indices;
        const auto count = selection.imageIds.size();
        for (size_t position = 0; position < count; ++position)
        {
            runtime.checkCanceled();
            const auto id = selection.imageIds[position];
            const auto asset = selection.assets.find(id);
            if (asset == selection.assets.end())
            {
                continue;
            }
            if (indices.try_emplace(id, materials.size()).second)
            {
                materials.push_back({&asset->second, 0, {}, {}});
            }
            const auto column = int(position % raster->columns), row = int(position / raster->columns);
            const auto area = overviewRegion(column, row);
            if (!area.empty())
            {
                materials[indices.at(id)].display.push_back(position);
            }
            if (column >= startCol && column < startCol + seedCols && row >= startRow && row < startRow + seedRows)
            {
                materials[indices.at(id)].seed.push_back(position);
            }
        }

        runtime.stage("writing_preview");
        runtime.checkCanceled();
        runtime.stage("composing_preview");
        const auto total = size_t(std::min(raster->columns, image.cols)) * std::min(raster->rows, image.rows);
        auto composed = total;
        for (const auto &material : materials)
        {
            composed -= material.display.size();
        }
        runtime.advance("tiles", 0, total, "tiles", true);
        const auto workers = cpuWorkers(materials.size(), requestedThreads);
        WorkerPool pool(workers);
        const auto tileBytes = uint64_t(raster->width) * raster->height * 3;
        detailTiles = raster->decodedCache();
        std::vector<size_t> centerMaterials;
        for (size_t i = 0; i < materials.size(); ++i)
        {
            if (!materials[i].seed.empty())
            {
                centerMaterials.push_back(i);
            }
        }
        uint64_t seedBytes = 0;
        for (const auto index : centerMaterials)
        {
            const auto demand = tileBytes + decodedBytes(*materials[index].source);
            seedBytes += std::min(demand, UINT64_MAX - seedBytes);
        }
        seedBytes = std::min<uint64_t>(overviewCacheBudget(memoryPercent, 0), seedBytes);
        detailTiles->setBudget(static_cast<size_t>(seedBytes));
        bool centerReady = centerMaterials.empty();
        bool overviewReady = composed == total;
        if (overviewReady)
        {
            runtime.metric("editorPreviewOverviewReadyMs", 0);
        }
        if (centerReady)
        {
            runtime.metric("editorPreviewCenterReadyMs", 0);
        }
        std::atomic<uint64_t> materialReadMicros{0};
        std::atomic<uint64_t> snapshotAppendMicros{0};
        std::atomic<uint64_t> overviewComposeMicros{0};

        size_t concurrency = 1;
        size_t bestConcurrency = 1;
        double bestRate = 0;
        double sampledSeconds = 0;
        size_t sampledWork = 0;
        auto sampleStart = Clock::now();
        for (size_t first = 0; first < materials.size();)
        {
            runtime.checkCanceled();
            const auto started = Clock::now();
            const auto budget = overviewCacheBudget(memoryPercent, detailTiles->cachedBytes()) / 2;
            HostAllocation allocation;
            size_t last = first, reserved = 0;
            for (; last < materials.size() && last - first < concurrency; ++last)
            {
                const auto &asset = *materials[last].source;
                const auto decoded = decodedBytes(asset);
                const auto compressed = needsFileDecoder(asset.bytes) ? decoded : asset.bytes;
                const auto demand = compressed + tileBytes + decoded;
                if (last > first && demand > budget - reserved)
                {
                    break;
                }
                if (!allocation.grow(demand) && last > first)
                {
                    break;
                }
                reserved += static_cast<size_t>(std::min<uint64_t>(demand, budget - reserved));
            }
            struct Read
            {
                std::promise<MaterialBytes> bytes;
                cv::Mat seed;
                std::exception_ptr error;
            };
            std::vector<Read> reads(last - first);
            std::vector<std::future<MaterialBytes>> ready;
            ready.reserve(reads.size());
            for (auto &read : reads)
            {
                ready.push_back(read.bytes.get_future());
            }
            std::atomic_bool stopped{false};
            pool.start(reads.size(), [&](size_t index)
            {
                auto &read = reads[index];
                const auto &material = materials[first + index];
                bool delivered = false;
                try
                {
                    runtime.checkCanceled();
                    if (stopped.load(std::memory_order_relaxed))
                    {
                        read.bytes.set_value({});
                        return;
                    }
                    const auto readStarted = Clock::now();
                    auto captured = captureMaterial(*material.source);
                    materialReadMicros.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<
                        std::chrono::microseconds>(Clock::now() - readStarted).count()), std::memory_order_relaxed);
                    const auto bytes = std::make_shared<const std::vector<uint8_t>>(std::move(captured));
                    // 写入和合成各自持有压缩字节，磁盘素材不需要从快照重读。
                    read.bytes.set_value(bytes);
                    delivered = true;
                    if ((!material.display.empty() || !material.seed.empty() || material.source->verifyContent) &&
                        !bytes->empty())
                    {
                        const auto composeStarted = Clock::now();
                        auto pixels = decodeSnapshot(*bytes, {});
                        if (material.source->verifyContent &&
                            (pixels.empty() || pixels.cols != material.source->expectedWidth ||
                             pixels.rows != material.source->expectedHeight))
                        {
                            throw std::runtime_error("project material decode or dimension mismatch: " +
                                                     material.source->path);
                        }
                        for (const auto position : material.display)
                        {
                            if (stopped.load(std::memory_order_relaxed))
                            {
                                return;
                            }
                            runtime.checkCanceled();
                            paintPixels(position, pixels);
                        }
                        if (!pixels.empty() && !material.seed.empty())
                        {
                            read.seed = std::move(pixels);
                        }
                        overviewComposeMicros.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<
                            std::chrono::microseconds>(Clock::now() - composeStarted).count()),
                            std::memory_order_relaxed);
                    }
                }
                catch (...)
                {
                    read.error = std::current_exception();
                    if (!delivered)
                    {
                        read.bytes.set_exception(read.error);
                    }
                }
            });
            std::exception_ptr writeError;
            try
            {
                for (size_t index = 0; index < reads.size(); ++index)
                {
                    runtime.checkCanceled();
                    auto bytes = ready[index].get();
                    if (bytes)
                    {
                        const auto appendStarted = Clock::now();
                        materials[first + index].key = appendTile(bytes, output);
                        snapshotAppendMicros.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<
                            std::chrono::microseconds>(Clock::now() - appendStarted).count()),
                            std::memory_order_relaxed);
                    }
                }
            }
            catch (...)
            {
                writeError = std::current_exception();
                stopped.store(true, std::memory_order_relaxed);
            }
            pool.wait();
            if (writeError)
            {
                std::rethrow_exception(writeError);
            }
            for (size_t index = 0; index < reads.size(); ++index)
            {
                const auto &read = reads[index];
                if (read.error)
                {
                    std::rethrow_exception(read.error);
                }
                const auto key = materials[first + index].key;
                if (key)
                {
                    detailTiles->insertIfSpace(static_cast<int>(key), read.seed, true);
                    if (!raster->reference && !read.seed.empty() && read.seed.size() != tileSize)
                    {
                        const auto resized = ImageCache::resizeTile(read.seed, tileSize);
                        detailTiles->insertIfSpace(static_cast<int>(key), resized);
                    }
                }
                composed += materials[first + index].display.size();
            }
            if (!overviewReady && composed >= total)
            {
                overviewReady = true;
                runtime.metric("editorPreviewOverviewReadyMs", std::chrono::duration<double, std::milli>(
                    Clock::now() - captureStartedAt).count());
            }
            if (!centerReady)
            {
                centerReady = std::all_of(centerMaterials.begin(), centerMaterials.end(), [&](size_t index)
                {
                    const auto key = materials[index].key;
                    return key && (detailTiles->find(static_cast<int>(key), 0, 0) ||
                                   detailTiles->find(static_cast<int>(key), tileSize.width, tileSize.height));
                });
                if (centerReady)
                {
                    runtime.metric("editorPreviewCenterReadyMs", std::chrono::duration<double, std::milli>(
                        Clock::now() - captureStartedAt).count());
                }
            }
            // 合并多批样本再试探，避免单张素材的尺寸或文件缓存扰动使并发在最低档反复跳动。
            if (reads.size() == concurrency && workers > 1)
            {
                const auto elapsed = std::chrono::duration<double>(Clock::now() - started).count();
                sampledSeconds += elapsed;
                sampledWork += reads.size();
                if (Clock::now() - sampleStart >= std::chrono::milliseconds(20) && sampledSeconds > 0)
                {
                    const auto rate = sampledWork / sampledSeconds;
                    if (rate >= bestRate)
                    {
                        bestConcurrency = concurrency;
                        bestRate = rate;
                        concurrency += std::min<size_t>(workers - concurrency, concurrency);
                    }
                    else
                    {
                        concurrency = bestConcurrency;
                        bestRate = 0;
                    }
                    sampledSeconds = 0;
                    sampledWork = 0;
                    sampleStart = Clock::now();
                }
            }
            else if (reads.size() < concurrency)
            {
                concurrency = reads.size();
                bestRate = 0;
                sampledWork = 0;
                sampledSeconds = 0;
                sampleStart = Clock::now();
            }
            first = last;
            runtime.advance("tiles", composed, total, "tiles");
        }

        runtime.metric("editorPreviewMaterialReadVerifyMs",
                       double(materialReadMicros.load(std::memory_order_relaxed)) / 1000);
        runtime.metric("editorPreviewSnapshotAppendMs",
                       double(snapshotAppendMicros.load(std::memory_order_relaxed)) / 1000);
        runtime.metric("editorPreviewMaterialComposeMs",
                       double(overviewComposeMicros.load(std::memory_order_relaxed)) / 1000);
        if (!centerReady)
        {
            runtime.metric("editorPreviewCenterReadyMs", -1);
        }

        sharedTiles.reserve(indices.size());
        for (const auto &[id, index] : indices)
        {
            sharedTiles.emplace(id, materials[index].key);
        }
        cells.reserve(count);
        for (const auto id : selection.imageIds)
        {
            const auto key = sharedTiles.find(id);
            cells.push_back(key != sharedTiles.end() ? key->second : 0);
        }
        runtime.advance("tiles", total, total, "tiles", true);
    }

    void compose(const MosaicSelection &selection, const MosaicRequest &request, const std::filesystem::path &files,
                 RuntimeContext &runtime, int memoryPercent, cv::Size viewport, const EditorFrame *previous = nullptr)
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
        createOverview(fullSize);

        if (previous)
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

    void composeOverview(int requestedThreads, RuntimeContext &runtime, int memoryPercent, uint64_t originalBytes,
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
};

} // namespace

EditorTileSpan EditorTileSpan::fromMemory(std::vector<uint8_t> &&bytes)
{
    auto material = std::make_shared<EditorMaterial>();
    material->resident = std::make_shared<ResidentMaterial>(std::make_shared<const std::vector<uint8_t>>(std::move(bytes)));
    return {0, material->resident->bytes.size(), std::move(material)};
}

size_t editorSnapshotResidentBytes()
{
    return residentMaterials.load(std::memory_order_relaxed);
}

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
    for (const auto id : layout.imageIds)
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
    frame.compose(selection, request, layout.snapshot, runtime, memoryPercent, layout.viewportPixels);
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

bool EditorTileRaster::canSpillMaterials() const
{
    return materials && materials->pendingCount.load(std::memory_order_relaxed) &&
           Clock::now() >= materials->retryAfter.load(std::memory_order_relaxed);
}

static size_t spillMaterials(const EditorTileRaster &raster, size_t bytes, const std::atomic_bool *canceled,
                             std::chrono::milliseconds slice)
{
    if (!bytes || !raster.canSpillMaterials())
    {
        return 0;
    }
    const auto &materials = raster.materials;
    try
    {
        PreviewMaterialWriter output(raster.file, *materials, 0);
        const auto started = Clock::now();
        if (slice.count() > 0)
        {
            // 首批只迁移一个素材用于采样，后续批量以预算缺口和实际写盘速率为边界。
            const auto measured = materials->spillBytesPerSecond * std::chrono::duration<double>(slice).count();
            if (measured < bytes)
            {
                bytes = std::max<size_t>(1, static_cast<size_t>(measured));
            }
        }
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
        while (remaining && migrated < bytes)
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
        const auto elapsed = std::chrono::duration<double>(Clock::now() - started).count();
        if (migrated && elapsed > 0)
        {
            materials->spillBytesPerSecond = migrated / elapsed;
        }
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

size_t EditorTileRaster::spillMaterials(size_t bytes, const std::atomic_bool *canceled) const
{
    return mosaicraft::spillMaterials(*this, bytes, canceled, {});
}

size_t EditorTileRaster::spillMaterials(size_t bytes, std::chrono::milliseconds slice) const
{
    return mosaicraft::spillMaterials(*this, bytes, nullptr, slice);
}

std::shared_ptr<ImageCache> EditorTileRaster::decodedCache() const
{
    return materials ? materials->decoded : nullptr;
}

EditorPixels EditorTileRaster::original(const EditorTileSpan &span, uint32_t key, bool evict) const
{
    const auto read = [&]
    {
        return readSnapshot(materials.get(), file, span, {});
    };
    if (const auto cache = decodedCache())
    {
        // 原尺寸未知，固定使用空尺寸键。种子和按需解码共享相同键。
        return cache->getSharedWithLoader(int(key), 0, 0, read, evict);
    }
    auto pixels = read();
    return pixels.empty() ? EditorPixels{} : std::make_shared<const cv::Mat>(std::move(pixels));
}

EditorPixels EditorTileRaster::load(const EditorTileSpan &span, uint32_t key, size_t position, ImageCache &base) const
{
    EditorPixels native;
    if (const auto cache = decodedCache(); cache.get() == &base)
    {
        native = cache->find(int(key), width, height);
        if (!native)
        {
            native = original(span, key);
            if (native && native->size() != cv::Size(width, height))
            {
                native = cache->getSharedWithLoader(int(key), width, height, [&]
                {
                    return ImageCache::resizeTile(*native, {width, height});
                });
            }
        }
    }
    else
    {
        native = base.getSharedWithLoader(int(key), width, height, [&]
        {
            return readSnapshot(materials.get(), file, span, {width, height});
        });
    }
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
        const int w = target->cols / selection.columns, h = target->rows / selection.rows;
        const cv::Rect area(int(position % selection.columns) * w, int(position / selection.columns) * h, w, h);
        const auto task = imageRead(&runtime, state.request.config.threads);
        result.targetTile = std::make_shared<const cv::Mat>(target->readRegion(area, task));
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
