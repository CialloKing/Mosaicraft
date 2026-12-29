#pragma once

#include "EditorSession.h"
#include "core/image/ImageCache.h"
#include "core/mosaic/MosaicSelection.h"
#include "core/runtime/platform/UnicodeIO.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <vector>

namespace mosaicraft
{
struct ResidentMaterial;

struct EditorMaterial
{
    std::mutex mutex;
    std::shared_ptr<const ResidentMaterial> resident;
    std::unique_ptr<const PreviewAsset> source;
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
    ~EditorMaterialFile();

    std::vector<uint8_t> read(const std::filesystem::path &path, uint64_t offset, size_t length);

    std::shared_ptr<ImageCache> decoded = std::make_shared<PreviewDecodedCache>();
    std::mutex writer;
    uint64_t end = 0;
    double spillBytesPerSecond = 0;
    std::vector<std::weak_ptr<EditorMaterial>> pending;
    std::atomic<size_t> pendingCount{0};
    std::atomic<std::chrono::steady_clock::time_point> retryAfter{std::chrono::steady_clock::time_point::min()};
    std::mutex readerMutex;
#ifdef _WIN32
    HANDLE reader = INVALID_HANDLE_VALUE;
#else
    int reader = -1;
#endif
};

namespace editor_detail
{
using MaterialBytes = std::shared_ptr<const std::vector<uint8_t>>;
using Clock = std::chrono::steady_clock;

class PreviewMaterialWriter
{
public:
    PreviewMaterialWriter(const std::filesystem::path &file, EditorMaterialFile &state, int memoryPercent);

    EditorTileSpan append(const MaterialBytes &bytes);

    uint64_t appendDisk(const std::vector<uint8_t> &bytes);

    uint64_t close();

private:
    std::shared_ptr<EditorMaterial> retain(const MaterialBytes &bytes);

    const std::filesystem::path &m_file;
    EditorMaterialFile &m_state;
    const std::lock_guard<std::mutex> m_lock;
    uint64_t m_offset;
    int m_memoryPercent;
    size_t m_limit = 0;
    Clock::time_point m_nextSample = Clock::time_point::min();
    std::ofstream m_output;
};

size_t overviewCacheBudget(int memoryPercent, size_t cachedBytes);
cv::Mat decodeSnapshot(const std::vector<uint8_t> &bytes, cv::Size size);
std::vector<uint8_t> captureMaterial(const PreviewAsset &source);
} // namespace editor_detail
} // namespace mosaicraft
