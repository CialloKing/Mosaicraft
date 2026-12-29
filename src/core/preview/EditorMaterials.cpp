#include "EditorMaterials.h"
#include "core/library/storage/Database.h"
#include "core/image/ImageFile.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/library/storage/LibraryAccess.h"
#include "core/output/TileCompositor.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"
#include "third_party/picosha2/picosha2.h"

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <chrono>
#include <climits>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>

#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace mosaicraft
{
using namespace editor_detail;

namespace
{
std::atomic<size_t> residentMaterials{0};
std::mutex materialAdmission;
} // namespace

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

EditorMaterialFile::~EditorMaterialFile()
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

std::vector<uint8_t> EditorMaterialFile::read(const std::filesystem::path &path, uint64_t offset, size_t length)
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

namespace editor_detail
{
PreviewMaterialWriter::PreviewMaterialWriter(const std::filesystem::path &file, EditorMaterialFile &state, int memoryPercent)
    : m_file(file), m_state(state), m_lock(state.writer), m_offset(state.end), m_memoryPercent(memoryPercent)
{
}

EditorTileSpan PreviewMaterialWriter::append(const MaterialBytes &bytes)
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

uint64_t PreviewMaterialWriter::appendDisk(const std::vector<uint8_t> &bytes)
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

uint64_t PreviewMaterialWriter::close()
{
    if (m_output.is_open())
    {
        m_output.close();
    }
    m_state.end = m_offset;
    return m_offset;
}

std::shared_ptr<EditorMaterial> PreviewMaterialWriter::retain(const MaterialBytes &bytes)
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

size_t overviewCacheBudget(int memoryPercent, size_t cachedBytes)
{
    const auto compressed = residentMaterials.load(std::memory_order_relaxed);
    const auto budget = desktopPixelBudget(PreviewPixels::Worker, memoryPercent, compressed + cachedBytes);
    return budget - std::min(budget, compressed);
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

namespace
{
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
} // namespace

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
} // namespace editor_detail

namespace
{
cv::Mat readSnapshot(EditorMaterialFile *materials, const std::filesystem::path &file, const EditorTileSpan &span, cv::Size size)
{
    auto offset = span.offset;
    if (span.compressed)
    {
        if (const auto &source = span.compressed->source)
        {
            const auto bytes = captureMaterial(*source);
            return bytes.empty() ? cv::Mat{} : decodeSnapshot(bytes, size);
        }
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
} // namespace mosaicraft
