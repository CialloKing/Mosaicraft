#pragma once

#include "MosaicService.h"

#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace mosaicraft
{

inline constexpr int defaultEditorMemoryPercent = 50;

class ImageCache;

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
    std::shared_ptr<const void> snapshotOwner;
    std::shared_ptr<ImageCache> pixels;
};

// BGR pixels share storage with the published frame. Replacements create a new overview.
using EditorPixels = std::shared_ptr<const cv::Mat>;

struct EditorOverview
{
    EditorPixels mosaic, target, valid;
    EditorPixels blend(double strength) const;
};

struct EditorSnapshotSegment;

struct EditorTileSpan
{
    uint64_t offset = 0, bytes = 0;
    std::shared_ptr<const EditorSnapshotSegment> segment;
    int identity = 0;
};

struct EditorTileRaster
{
    std::filesystem::path file;
    EditorPixels reference;
    double overlay = 0;
    int columns = 0, rows = 0, width = 0, height = 0;

    int cacheKey(const EditorTileSpan &span, uint32_t key) const;
    EditorPixels loadBase(EditorTileSpan span, uint32_t key, ImageCache &base,
                          bool allowEviction = true, bool retain = true) const;
    EditorPixels load(EditorTileSpan span, uint32_t key, size_t position, ImageCache &base) const;
};

struct EditorPreviewResult
{
    ServiceResult status;
    EditorPixels overview, reference;
    std::filesystem::path snapshot;
    std::shared_ptr<const EditorTileRaster> raster;
    std::shared_ptr<ImageCache> pixels;
    std::vector<uint32_t> cells;
    std::vector<EditorTileSpan> tiles;
    uint32_t seed = 0;
    bool reusedSelection = false;
    int columns = 0, rows = 0, tileWidth = 0, tileHeight = 0;
    std::string layout;
    EditorOverview layers;
};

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
};

struct EditorReplaceResult
{
    ServiceResult status;
    EditorPixels overview;
    uint32_t tileKey = 0;
    EditorTileSpan tile;
    int imageId = 0;
    EditorOverview layers;
};

// A single caller serializes this session. Selection and caches stay on its task thread.
class EditorSession
{
public:
    EditorSession();
    ~EditorSession();
    EditorPreviewResult preview(EditorPreviewRequest request, RuntimeContext &runtime,
                                int memoryPercent = defaultEditorMemoryPercent);
    EditorCandidatesResult candidates(size_t position, RuntimeContext &runtime);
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
