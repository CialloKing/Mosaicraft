#pragma once

#include "core/mosaic/analysis/AnalysisTiles.h"
#include "core/image/TargetImage.h"
#include "core/preview/PreviewCache.h"
#include <opencv2/core/mat.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace mosaicraft
{
using FileStamp = std::pair<uintmax_t, std::filesystem::file_time_type>;
FileStamp fileStamp(const std::string &path);

class FeatureIndex;
struct ImageRecord;
struct MosaicRequest;
class PreviewRecommendationCache;

struct PreviewScores
{
  private:
    // 在所有数据成员析构后才退还预算。
    PreviewCacheReservation storage{PreviewCacheKind::Scores};

  public:
    static std::shared_ptr<PreviewScores> create(size_t tiles, int candidates,
                                                 const std::vector<ImageRecord> &records,
                                                 const PreviewCachePolicy &policy, PreviewCacheMiss &miss);
    PreviewScores();
    ~PreviewScores();
    PreviewScores(const PreviewScores &) = delete;
    PreviewScores &operator=(const PreviewScores &) = delete;

    int candidates = 0;
    std::vector<int> indices;
    // 保存纯匹配分，供手动推荐以及自动选图时重新叠加惩罚使用。
    std::vector<double> values;
    std::vector<int> imageIds;

    size_t bytes() const
    {
        return storage.bytes();
    }
};

struct PreviewTileFeatures
{
    double l, a, b, edge;
    std::array<float, 192> grid;
    std::array<uint8_t, 256> tiny;
    std::array<float, 256> lbp;
};

struct SelectionAnalysis
{
    std::vector<double> scores, lab, grid, edge, gaps;
    std::vector<int> imageIds, ranks, annRanks, categories;
    double gridCells[64]{};
    WorstTiles worstTiles;
};

struct PreviewAsset
{
    std::string path, hash;
    uintmax_t bytes = 0;
    std::filesystem::file_time_type modified{};
    bool available = false;
    bool verifyContent = false;
    int expectedWidth = 0, expectedHeight = 0;

    bool current() const;
    std::string version() const;
};

struct PreviewCatalogEntry
{
    int id, index;
    std::string name, path, hash;
};

struct PreviewCatalog
{
    std::vector<PreviewCatalogEntry> entries;
    const PreviewCatalogEntry *find(int id) const;
};

enum class PreviewEditResult
{
    Applied, Unchanged, InvalidPosition, InvalidImageId, UnknownImage, StaleAsset
};

struct MosaicSelection
{
    struct PreviewDecision
    {
        uint16_t rank = 0, topN = 0;
        float neighborPenalty = 0;
    };
    static constexpr int recommendationLimit = 60;
    std::string matchingKey, dbPath, featureBackend, scoreBackend;
    uint64_t targetVersion = 0, libraryVersion = 0;
    FileStamp targetStamp;
    std::string editKey;
    size_t manualEdits = 0;
    int columns = 0, rows = 0, featureWidth = 0, featureHeight = 0;
    std::vector<int> imageIds, indices;
    std::vector<PreviewDecision> decisions;
    std::unordered_map<int, PreviewAsset> assets;
    std::shared_ptr<const PreviewCatalog> catalog;
    std::vector<std::array<int, recommendationLimit>> recommendations;
    bool useReferencePixels = false;
    std::shared_ptr<TargetImage> referencePixels;
    cv::Size referenceSize;
    SelectionAnalysis analysis;

    cv::Size gridSize() const
    {
        return {columns, rows};
    }
    void updateEditKey(const MosaicRequest &request);
    TargetImage restoreTarget(const MosaicRequest &request, const ImageRead &task, bool versionChecked,
                              const TargetImage &working = {}) const;
    PreviewEditResult replaceAsset(size_t position, int imageId, std::string_view version);
    void deferRecommendations(std::shared_ptr<const PreviewScores> scores);
    std::array<int, recommendationLimit> recommendationsAt(size_t position) const;

  private:
    std::shared_ptr<PreviewRecommendationCache> m_recommendations;
};

struct PreviewWorkspace
{
    std::string targetKey, libraryPath, candidateKey;
    TargetImage target;
    std::shared_ptr<FeatureIndex> index;
    std::shared_ptr<const PreviewCatalog> catalog;
    uint64_t libraryVersion = 0;
    std::string libraryFeatureKey;
    std::unique_ptr<PreviewCacheRows<int>> candidates;
    std::string tileFeatureKey, scoreKey;
    std::unique_ptr<PreviewCacheRows<PreviewTileFeatures>> tileFeatures;
    std::shared_ptr<const PreviewScores> scores;
    std::string distanceKey;
    std::unique_ptr<PreviewCacheRows<std::array<float, 5>>> distances;
};

uint64_t previewPathVersion(const std::string &path, const ImageRead &task = {});
uint64_t previewFileVersion(const std::vector<unsigned char> &bytes);
uint64_t previewLibraryVersion(const std::string &assetKey, const std::vector<ImageRecord> &records, int width, int height,
                               bool includeUseCounts = true);
PreviewAsset previewAsset(const ImageRecord &record);
PreviewAsset previewAsset(const PreviewCatalogEntry &entry);
std::shared_ptr<const PreviewCatalog> makePreviewCatalog(const std::vector<ImageRecord> &records);
bool previewAssetsCurrent(const MosaicSelection &selection);
} // namespace mosaicraft
