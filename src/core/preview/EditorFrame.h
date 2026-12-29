#pragma once

#include "EditorMaterials.h"

#include <unordered_map>
#include <vector>

namespace mosaicraft::editor_detail
{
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
    cv::Rect overviewRegion(int column, int row) const;
    void paintPixels(size_t position, const cv::Mat &pixels);
    void createOverview(cv::Size fullSize, const cv::Mat &saved);
    void bindMaterials(const MosaicSelection &selection, RuntimeContext &runtime);
    void paintOverview(size_t position, uint32_t key, const EditorTileSpan &span, ImageCache &cache,
                       ImageCache *seed = nullptr);
    uint32_t storeTile(const MosaicSelection &selection, size_t position, PreviewMaterialWriter &output);
    uint32_t appendTile(const MaterialBytes &bytes, PreviewMaterialWriter &output);
    void capture(const MosaicSelection &selection, PreviewMaterialWriter &output, RuntimeContext &runtime,
                 int requestedThreads, int memoryPercent, cv::Size viewport);
    void compose(const MosaicSelection &selection, const MosaicRequest &request, const std::filesystem::path &files,
                 RuntimeContext &runtime, int memoryPercent, cv::Size viewport, const EditorFrame *previous = nullptr,
                 const cv::Mat &saved = {});
    void composeOverview(int requestedThreads, RuntimeContext &runtime, int memoryPercent, uint64_t originalBytes,
                         cv::Size viewport);
};
} // namespace mosaicraft::editor_detail
