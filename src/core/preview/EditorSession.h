#pragma once

#include "core/mosaic/MosaicService.h"
#include "core/image/TargetImage.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace mosaicraft
{

inline constexpr int defaultEditorMemoryPercent = 0;

struct EditorEdit
{
    size_t position = 0;
    int imageId = 0;
    std::string version;
};

struct EditorPreviewRequest
{
    MosaicRequest mosaic;
    std::filesystem::path snapshot;
    std::vector<EditorEdit> edits;
    std::string layout;
    int document = -1;
    cv::Size viewportPixels;
};

// Captured at selection time. The original choices let edits be removed without rematching.
struct EditorPreviewIdentity
{
    uint64_t targetVersion = 0, libraryVersion = 0;
    std::string assetDigest, featureBackend, scoreBackend;
    std::map<size_t, int> originals;
};

struct EditorPreviewSnapshot
{
    EditorPreviewIdentity identity;
    cv::Size grid;
    std::vector<int> imageIds;
    cv::Mat overview;
};

struct EditorPreviewMaterial
{
    int id = 0;
    std::string path, sha256;
    uint64_t bytes = 0;
    int width = 0, height = 0;
    std::filesystem::file_time_type modified{};
    bool available = false, verifyContent = false;
};

struct EditorPreviewLayout
{
    MosaicEngine::Config config;
    std::string libraryPath, layout;
    std::filesystem::path snapshot;
    uint32_t seed = 0;
    int columns = 0, rows = 0;
    int matchTileWidth = 0, matchTileHeight = 0;
    cv::Size viewportPixels;
    std::shared_ptr<TargetImage> referencePixels;
    std::vector<int> imageIds;
    std::vector<EditorPreviewMaterial> materials;
    cv::Mat savedOverview;
};

// BGR pixels share storage with the published frame. Replacements create a new overview.
using EditorPixels = std::shared_ptr<const cv::Mat>;

struct EditorMaterial;
struct EditorMaterialFile;

struct EditorTileSpan
{
    uint64_t offset = 0, bytes = 0;
    std::shared_ptr<EditorMaterial> compressed;

    static EditorTileSpan fromMemory(std::vector<uint8_t> &&bytes);
};

class ImageCache;

struct EditorTileRaster
{
    std::filesystem::path file;
    std::shared_ptr<TargetImage> reference;
    double overlay = 0;
    int columns = 0, rows = 0, width = 0, height = 0;
    std::shared_ptr<EditorMaterialFile> materials;

    EditorPixels load(const EditorTileSpan &span, uint32_t key, size_t position, ImageCache &base) const;
    std::shared_ptr<ImageCache> decodedCache() const;
    EditorPixels original(const EditorTileSpan &span, uint32_t key, bool evict = true) const;
    bool canSpillMaterials() const;
    size_t spillMaterials(size_t bytes, const std::atomic_bool *canceled = nullptr) const;
    size_t spillMaterials(size_t bytes, std::chrono::milliseconds slice) const;
};

size_t editorSnapshotResidentBytes();

struct EditorPreviewResult
{
    ServiceResult status;
    EditorPixels overview, reference;
    std::shared_ptr<TargetImage> referenceSource;
    std::filesystem::path snapshot;
    std::shared_ptr<const EditorTileRaster> raster;
    std::shared_ptr<ImageCache> detailTiles;
    std::vector<uint32_t> cells;
    std::vector<int> imageIds;
    std::vector<EditorTileSpan> tiles;
    uint32_t seed = 0;
    bool reusedSelection = false;
    int columns = 0, rows = 0, tileWidth = 0, tileHeight = 0;
    std::string layout;
    EditorPreviewIdentity identity;
};

EditorPreviewResult buildEditorPreview(EditorPreviewLayout layout, RuntimeContext &runtime,
                                       int memoryPercent = defaultEditorMemoryPercent);

struct EditorCandidate
{
    int imageId = 0;
    std::string path, name, version;
    std::optional<double> weight;
};

struct EditorCandidatesResult
{
    ServiceResult status;
    int imageId = 0;
    std::vector<EditorCandidate> items;
    EditorPixels targetTile;
    std::optional<double> error;
    int automaticRank = 0, automaticTopN = 0;
};

struct EditorHeatmapResult
{
    ServiceResult status;
    int columns = 0, rows = 0;
    std::vector<float> scores;
};

struct EditorReplaceResult
{
    ServiceResult status;
    EditorPixels overview;
    uint32_t tileKey = 0;
    EditorTileSpan tile;
    int imageId = 0;
};

// A single caller serializes this session. Selection and caches stay on its task thread.
class EditorSession
{
public:
    EditorSession();
    ~EditorSession();
    EditorPreviewResult preview(EditorPreviewRequest request, RuntimeContext &runtime,
                                int memoryPercent = defaultEditorMemoryPercent);
    EditorPreviewResult restore(EditorPreviewRequest request, EditorPreviewSnapshot snapshot, RuntimeContext &runtime);
    EditorCandidatesResult candidates(size_t position, RuntimeContext &runtime);
    EditorHeatmapResult heatmap(RuntimeContext &runtime);
    EditorPreviewResult applyEdits(EditorPreviewRequest input, RuntimeContext &runtime,
                                   int memoryPercent = defaultEditorMemoryPercent);
    EditorReplaceResult replace(const EditorEdit &edit, RuntimeContext &runtime,
                                int memoryPercent = defaultEditorMemoryPercent);
    ServiceResult exportSelection(MosaicRequest request, RuntimeContext &runtime);
    const MosaicSelection &selection() const;
    void reset();

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace mosaicraft
