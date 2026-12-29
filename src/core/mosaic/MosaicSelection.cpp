#include "MosaicSelection.h"
#include "core/library/storage/Database.h"
#include "MosaicPlanning.h"
#include "core/preview/PreviewCandidates.h"
#include "core/runtime/platform/UnicodeIO.h"

#include <algorithm>
#include <list>
#include <mutex>

namespace mosaicraft
{
namespace
{
class Fingerprint
{
    uint64_t m_hash = 14695981039346656037ULL;

  public:
    void add(const void *data, size_t size)
    {
        const auto *bytes = static_cast<const unsigned char *>(data);
        for (size_t i = 0; i < size; ++i)
        {
            m_hash ^= bytes[i];
            m_hash *= 1099511628211ULL;
        }
    }

    template <typename T> void add(const T &value)
    {
        add(&value, sizeof(value));
    }

    void add(const std::string &value)
    {
        add(value.size());
        add(value.data(), value.size());
    }

    uint64_t value() const
    {
        return m_hash;
    }
};

struct AssetStamp
{
    uintmax_t bytes;
    std::filesystem::file_time_type modified{};
    bool available = false;
};

AssetStamp assetStamp(const std::string &path)
{
    const auto file = u8path(path);
#if defined(_WIN32) && defined(_MSVC_STL_VERSION)
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &attributes) &&
        !(attributes.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)))
    {
        // MSVC 的文件时钟直接使用 FILETIME 的纪元和刻度。一次查询同时取得大小和修改时间。
        using FileTime = std::filesystem::file_time_type;
        static_assert(std::ratio_equal_v<FileTime::duration::period, std::ratio<1, 10000000>>);
        const auto &time = attributes.ftLastWriteTime;
        const auto ticks = (uint64_t(time.dwHighDateTime) << 32) | time.dwLowDateTime;
        const auto bytes = (uintmax_t(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
        return {bytes, FileTime{FileTime::duration{static_cast<FileTime::rep>(ticks)}}, true};
    }
#endif
    // 沿用标准库对符号链接目标、特殊文件和查询错误的处理。
    std::error_code error;
    AssetStamp stamp{std::filesystem::file_size(file, error)};
    if (!error)
    {
        stamp.modified = std::filesystem::last_write_time(file, error);
    }
    stamp.available = !error;
    return stamp;
}

PreviewAsset assetVersion(const std::string &path, const std::string &hash)
{
    const auto stamp = assetStamp(path);
    return {path, hash, stamp.bytes, stamp.modified, stamp.available};
}
} // namespace

PreviewScores::PreviewScores() = default;

PreviewScores::~PreviewScores() = default;

std::shared_ptr<PreviewScores> PreviewScores::create(size_t tiles, int candidates,
                                                     const std::vector<ImageRecord> &records,
                                                     const PreviewCachePolicy &policy, PreviewCacheMiss &miss)
{
    constexpr size_t cellBytes = sizeof(int) + sizeof(double);
    constexpr size_t rowBytes = sizeof(int);
    const size_t limit = policy.limits[static_cast<size_t>(PreviewCacheKind::Scores)];
    if (policy.tier == PreviewCachePolicy::Tier::Disabled)
    {
        miss = PreviewCacheMiss::Memory;
        return {};
    }
    if (limit < sizeof(PreviewScores) || records.size() > (limit - sizeof(PreviewScores)) / rowBytes ||
        candidates <= 0 || tiles > (limit - sizeof(PreviewScores) - records.size() * rowBytes) / cellBytes / candidates)
    {
        miss = PreviewCacheMiss::Size;
        return {};
    }
    const size_t cells = tiles * candidates;
    try
    {
        auto scores = std::make_shared<PreviewScores>();
        if (!scores->storage.grow(sizeof(PreviewScores) + cells * cellBytes + records.size() * rowBytes, policy, miss))
        {
            return {};
        }
        scores->candidates = candidates;
        scores->indices.resize(cells);
        scores->values.resize(cells);
        scores->imageIds.resize(records.size());
        for (size_t i = 0; i < records.size(); ++i)
        {
            scores->imageIds[i] = records[i].id;
        }
        const size_t bytes = sizeof(PreviewScores) + scores->indices.capacity() * sizeof(int) +
            scores->values.capacity() * sizeof(double) + scores->imageIds.capacity() * rowBytes;
        return scores->storage.grow(bytes, policy, miss) ? scores : nullptr;
    }
    catch (const std::bad_alloc &)
    {
        miss = PreviewCacheMiss::Allocation;
        return {};
    }
}

class PreviewRecommendationCache
{
    using Row = std::array<int, MosaicSelection::recommendationLimit>;
    std::shared_ptr<const PreviewScores> m_scores;
    std::mutex m_mutex;
    std::list<std::pair<size_t, Row>> m_recent;

  public:
    explicit PreviewRecommendationCache(std::shared_ptr<const PreviewScores> scores)
        : m_scores(std::move(scores))
    {
    }

    Row get(size_t position)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto hit = std::find_if(m_recent.begin(), m_recent.end(), [position](const auto &entry)
        {
            return entry.first == position;
        });
        if (hit != m_recent.end())
        {
            m_recent.splice(m_recent.begin(), m_recent, hit);
            return hit->second;
        }

        std::vector<PreviewCandidate> ranked;
        detail::cachedPreviewCandidates(*m_scores, position, MosaicSelection::recommendationLimit, ranked);
        Row row{};
        for (size_t i = 0; i < ranked.size(); ++i)
        {
            row[i] = ranked[i].imageId;
        }
        m_recent.emplace_front(position, row);
        if (m_recent.size() > 128)
        {
            m_recent.pop_back();
        }
        return row;
    }
};

PreviewEditResult MosaicSelection::replaceAsset(size_t position, int imageId, std::string_view version)
{
    if (position >= indices.size() || position >= imageIds.size())
    {
        return PreviewEditResult::InvalidPosition;
    }
    if (imageId <= 0)
    {
        return PreviewEditResult::InvalidImageId;
    }
    const auto *entry = catalog ? catalog->find(imageId) : nullptr;
    if (!entry)
    {
        return PreviewEditResult::UnknownImage;
    }
    auto asset = previewAsset(*entry);
    if (!asset.available || asset.version() != version)
    {
        return PreviewEditResult::StaleAsset;
    }
    if (indices[position] == entry->index)
    {
        return PreviewEditResult::Unchanged;
    }

    assets.insert_or_assign(entry->id, std::move(asset));
    indices[position] = entry->index;
    imageIds[position] = entry->id;
    ++manualEdits;
    return PreviewEditResult::Applied;
}

void MosaicSelection::deferRecommendations(std::shared_ptr<const PreviewScores> scores)
{
    m_recommendations = std::make_shared<PreviewRecommendationCache>(std::move(scores));
}

std::array<int, MosaicSelection::recommendationLimit> MosaicSelection::recommendationsAt(size_t position) const
{
    if (position >= indices.size())
    {
        return {};
    }
    if (m_recommendations)
    {
        return m_recommendations->get(position);
    }
    return position < recommendations.size() ? recommendations[position] : std::array<int, recommendationLimit>{};
}

FileStamp fileStamp(const std::string &path)
{
    std::error_code error;
    const auto file = u8path(path);
    const auto size = std::filesystem::file_size(file, error);
    if (error)
    {
        return {};
    }
    const auto modified = std::filesystem::last_write_time(file, error);
    return error ? FileStamp{} : FileStamp{size, modified};
}

uint64_t previewPathVersion(const std::string &path, const ImageRead &task)
{
    std::ifstream input(u8path(path), std::ios::binary);
    Fingerprint version;
    std::array<char, 64 * 1024> buffer;
    const auto total = task.progress ? fileStamp(path).first : 0;
    uint64_t done = 0;
    while (input)
    {
        task.update("image_version", done, total);
        input.read(buffer.data(), buffer.size());
        version.add(buffer.data(), size_t(input.gcount()));
        done += uint64_t(input.gcount());
    }
    if (done && input.eof())
    {
        task.update("image_version", done, total);
        return version.value();
    }
    return 0;
}

uint64_t previewFileVersion(const std::vector<unsigned char> &bytes)
{
    Fingerprint version;
    version.add(bytes.data(), bytes.size());
    return version.value();
}

uint64_t previewLibraryVersion(const std::string &assetKey, const std::vector<ImageRecord> &records,
                               int width, int height, bool includeUseCounts)
{
    Fingerprint version;
    version.add(assetKey);
    version.add(width);
    version.add(height);
    version.add(includeUseCounts);
    if (includeUseCounts)
    {
        for (const auto &record : records)
        {
            version.add(record.id);
            version.add(record.useCount);
        }
    }
    return version.value();
}

PreviewAsset previewAsset(const ImageRecord &record)
{
    return assetVersion(record.filePath, record.fileHash);
}

PreviewAsset previewAsset(const PreviewCatalogEntry &entry)
{
    return assetVersion(entry.path, entry.hash);
}

std::string PreviewAsset::version() const
{
    // libc++ can use 128-bit file clock ticks, so fingerprint the full value without narrowing it.
    Fingerprint timestamp;
    timestamp.add(modified.time_since_epoch().count());
    return hash + ":" + std::to_string(bytes) + ":" + std::to_string(timestamp.value());
}

const PreviewCatalogEntry *PreviewCatalog::find(int id) const
{
    const auto it = std::lower_bound(entries.begin(), entries.end(), id, [](const auto &entry, int value)
    {
        return entry.id < value;
    });
    return it != entries.end() && it->id == id ? &*it : nullptr;
}

std::shared_ptr<const PreviewCatalog> makePreviewCatalog(const std::vector<ImageRecord> &records)
{
    auto catalog = std::make_shared<PreviewCatalog>();
    catalog->entries.reserve(records.size());
    for (size_t i = 0; i < records.size(); ++i)
    {
        const auto &record = records[i];
        catalog->entries.push_back({record.id, static_cast<int>(i), pathToUtf8(u8path(record.filePath).filename()),
                                    record.filePath, record.fileHash});
    }
    std::sort(catalog->entries.begin(), catalog->entries.end(), [](const auto &left, const auto &right)
    {
        return left.id < right.id;
    });
    return catalog;
}

bool PreviewAsset::current() const
{
    const auto latest = assetStamp(path);
    return available == latest.available && (!available || (bytes == latest.bytes && modified == latest.modified));
}

void MosaicSelection::updateEditKey(const MosaicRequest &request)
{
    const auto &cfg = request.config;
    const auto identity = std::to_string(targetVersion) + ":" + std::to_string(cfg.outW) + ":" +
        std::to_string(cfg.outH) + ":" + std::to_string(cfg.targetPercentMilli) + ":" +
        std::to_string(cfg.tileW) + ":" + std::to_string(cfg.tileH) + ":" +
        std::to_string(libraryVersion) + ":" + dbPath;
    editKey = std::to_string(previewFileVersion({identity.begin(), identity.end()}));
}

TargetImage MosaicSelection::restoreTarget(const MosaicRequest &request, const ImageRead &task, bool versionChecked,
                                           const TargetImage &working) const
{
    if (!versionChecked && previewPathVersion(request.inputPath, task) != targetVersion)
    {
        return {};
    }
    // 已发布的快照含镜像补边；工作区缓存的是补边前的缩放结果，只能在副本上补边。
    if (referencePixels)
    {
        return *referencePixels;
    }
    const auto &cfg = request.config;
    auto target = working;
    if (target.empty())
    {
        auto source = openImageSource(request.inputPath, task);
        const auto size = source->metadata().size();
        TargetGeometry geometry;
        std::string error;
        if (!resolveTargetGeometry(size.width, size.height, cfg, geometry, error) ||
            geometry.columns != columns || geometry.rows != rows)
        {
            return {};
        }
        target = TargetImage(std::move(source), {geometry.width, geometry.height}, task);
    }
    target.pad({cfg.tileW * columns, cfg.tileH * rows});
    return target;
}

bool previewAssetsCurrent(const MosaicSelection &selection)
{
    return std::all_of(selection.assets.begin(), selection.assets.end(), [](const auto &item)
    {
        return item.second.current();
    });
}
} // namespace mosaicraft
