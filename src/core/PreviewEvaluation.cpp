#include "PreviewEvaluation.h"
#include "LibraryAccess.h"
#include "ImageCache.h"
#include "MosaicPlanning.h"
#include "MosaicSelection.h"
#include "UnicodeIO.h"
#include <opencv2/imgcodecs.hpp>
#include <numeric>
#include <unordered_set>

namespace mosaicraft
{
namespace
{
struct SourceStamp
{
    uintmax_t bytes = 0;
    std::filesystem::file_time_type modified{};
    bool operator==(const SourceStamp &other) const { return bytes == other.bytes && modified == other.modified; }
};

SourceStamp stamp(const std::string &file)
{
    std::error_code error;
    const auto path = u8path(file);
    const auto bytes = std::filesystem::file_size(path, error);
    if (error)
    {
        return {};
    }
    const auto modified = std::filesystem::last_write_time(path, error);
    return error ? SourceStamp{} : SourceStamp{bytes, modified};
}

struct TargetFeatures
{
    cv::Scalar lab;
    std::vector<float> grid;
    LibraryFeatureStore::Reader::Row texture;
    double edge = 0;
};

struct EvaluationCache
{
    std::string key;
    SourceStamp targetStamp;
    std::string libraryKey;
    cv::Mat target;
    std::vector<ImageRecord> records;
    std::unordered_map<int, int> index;
    LibraryFeatureStore::Reader::Session session;

    TargetFeatures features(size_t position, int columns, cv::Size size, const MosaicEngine::Config &config) const
    {
        const cv::Rect region(static_cast<int>(position % columns) * config.tileW,
                             static_cast<int>(position / columns) * config.tileH, config.tileW, config.tileH);
        cv::Mat tile, lab, gray;
        cv::resize(target(region), tile, size, 0, 0, cv::INTER_LINEAR);
        cv::cvtColor(tile, lab, cv::COLOR_BGR2Lab);
        cv::cvtColor(tile, gray, cv::COLOR_BGR2GRAY);
        TargetFeatures result;
        result.lab = cv::mean(lab);
        result.grid = computeGrid8x8FromLab(lab);
        result.edge = computeEdgeDensityFromGray(gray);
        const auto tiny = computeTinyImageFromGray(gray);
        const auto lbp = computeLBPHistogramFromGray(gray);
        std::copy_n(tiny.begin(), result.texture.tiny.size(), result.texture.tiny.begin());
        std::copy_n(lbp.begin(), result.texture.lbp.size(), result.texture.lbp.begin());
        result.texture.tinyValid = result.texture.lbpValid = true;
        return result;
    }

    std::optional<PreviewCandidateScore> score(LibraryFeatureStore::Reader &reader, const TargetFeatures &tile, int id, const MosaicEngine::Config &config)
    {
        const auto found = index.find(id);
        if (found == index.end())
        {
            return {};
        }
        const auto &record = records[found->second];
        const auto distances = featureDistances(tile.lab[0], tile.lab[1], tile.lab[2], tile.grid, tile.edge,
                                                tile.texture, record, reader.get(found->second));
        double value = inspectionScore(distances, config);
        if (config.adaptiveWeights)
        {
            const double total = config.labWeight + config.gridWeight + config.tinyWeight + config.edgeWeight + config.lbpWeight;
            const MatchWeights defaults{config.labWeight / total, config.gridWeight / total, config.tinyWeight / total,
                                        config.edgeWeight / total, config.lbpWeight / total};
            const auto weights = adaptiveTileWeights(classifyTile(tile.edge, tile.grid, tile.texture.lbp), defaults);
            value = std::inner_product(distances.begin(), distances.end(), weights.begin(), 0.0);
        }
        return PreviewCandidateScore{id, value, distances, record.useCount};
    }
};

std::mutex evaluationMutex;
std::unique_ptr<EvaluationCache> evaluation;

ServiceResult prepareEvaluation(Database &database, const MosaicRequest &request, const MosaicSelection &selection)
{
    const auto input = stamp(request.inputPath);
    const auto libraryKey = database.assetKey();
    if (evaluation && evaluation->key == selection.editKey && evaluation->targetStamp == input &&
        evaluation->libraryKey == libraryKey)
    {
        return ServiceResult::success();
    }
    evaluation.reset();
    auto cache = std::make_unique<EvaluationCache>();
    const auto bytes = readBytesUnicode(request.inputPath);
    if (bytes.empty() || previewFileVersion(bytes) != selection.targetVersion)
    {
        return ServiceResult::failure(1, "target changed", "preview_stale");
    }
    cache->target = cv::imdecode(bytes, cv::IMREAD_COLOR);
    TargetGeometry geometry;
    std::string error;
    if (!resolveTargetGeometry(cache->target.cols, cache->target.rows, request.config, geometry, error) ||
        geometry.columns != selection.columns || geometry.rows != selection.rows)
    {
        return ServiceResult::failure(1, "target grid changed", "preview_stale");
    }
    resizeTarget(cache->target, geometry);
    padTarget(cache->target, request.config, selection.columns, selection.rows);
    const bool includeUseCounts = request.config.usePenalty > 0;
    cache->records = database.allRecords(includeUseCounts);
    if (cache->records.empty() ||
        previewLibraryVersion(libraryKey, cache->records, selection.featureWidth, selection.featureHeight, includeUseCounts) !=
            selection.libraryVersion)
    {
        return ServiceResult::failure(1, "library changed", "preview_stale");
    }
    for (size_t i = 0; i < cache->records.size(); ++i)
    {
        cache->index.emplace(cache->records[i].id, static_cast<int>(i));
    }
    cache->key = selection.editKey;
    cache->targetStamp = input;
    cache->libraryKey = libraryKey;
    evaluation = std::move(cache);
    return ServiceResult::success();
}
} // namespace

ServiceResult evaluatePreview(const MosaicRequest &request, const MosaicSelection &selection,
                              const std::vector<PreviewProbe> &probes, bool explain,
                              std::vector<PreviewTileScore> &scores, RuntimeContext *runtime)
try
{
    const std::unique_lock<std::mutex> lock(evaluationMutex, std::try_to_lock);
    if (!lock.owns_lock())
    {
        return ServiceResult::failure(1, "preview evaluation is busy", "library_busy");
    }
    Database library(selection.dbPath, Database::OpenMode::ReadOnly);
    if (!library.isOpen())
    {
        return ServiceResult::failure(2, library.error(), library.errorCode(), "dbPath");
    }
    if (auto status = prepareEvaluation(library, request, selection); !status.ok)
    {
        return status;
    }
    LibraryFeatureStore::Reader reader(library, evaluation->records, 32ULL * 1024 * 1024, nullptr, &evaluation->session);
    const auto &config = request.config;
    const cv::Size size(selection.featureWidth, selection.featureHeight);
    if (runtime)
    {
        runtime->advance("tiles", 0, probes.size(), "tiles", true);
    }
    for (const auto &probe : probes)
    {
        if (runtime)
        {
            runtime->checkCanceled();
        }
        const int id = probe.replacement ? probe.replacement : selection.imageIds[probe.position];
        PreviewTileScore result{probe.position, id, {}, {}, {}};
        if (id > 0 || explain)
        {
            const auto features = evaluation->features(probe.position, selection.columns, size, config);
            if (auto selected = evaluation->score(reader, features, id, config))
            {
                result.score = selected->score;
                if (explain)
                {
                    result.candidates.push_back(*selected);
                }
            }
            if (explain)
            {
                for (int candidate : selection.recommendationsAt(probe.position))
                {
                    if (candidate != id)
                    {
                        if (auto item = evaluation->score(reader, features, candidate, config))
                        {
                            result.candidates.push_back(*item);
                        }
                    }
                    if (result.candidates.size() >= 12)
                    {
                        break;
                    }
                }
                const cv::Rect rect(static_cast<int>(probe.position % selection.columns) * config.tileW,
                                    static_cast<int>(probe.position / selection.columns) * config.tileH,
                                    config.tileW, config.tileH);
                cv::Mat thumbnail;
                const double scale = std::min(1.0, 128.0 / std::max(rect.width, rect.height));
                cv::resize(evaluation->target(rect), thumbnail, cv::Size(std::max(1, cvRound(rect.width * scale)),
                           std::max(1, cvRound(rect.height * scale))), 0, 0, cv::INTER_AREA);
                cv::imencode(".jpg", thumbnail, result.targetJpeg);
            }
        }
        scores.push_back(std::move(result));
        if (runtime)
        {
            runtime->advance("tiles", scores.size(), probes.size(), "tiles", scores.size() == probes.size());
        }
    }
    return ServiceResult::success();
}
catch (const InvalidLibraryFeatures &error)
{
    return ServiceResult::failure(2, error.what(), "library_incompatible", "dbPath");
}

ServiceResult comparePreview(const MosaicRequest &request, const MosaicSelection &a, const MosaicSelection &b,
                             const std::atomic_bool &canceled, PreviewComparison &result, RuntimeContext *runtime)
try
{
    if (runtime)
    {
        runtime->stage("validating");
    }
    const std::unique_lock<std::mutex> lock(evaluationMutex, std::try_to_lock);
    if (!lock.owns_lock())
    {
        return ServiceResult::failure(1, "preview evaluation is busy", "library_busy");
    }
    Database library(a.dbPath, Database::OpenMode::ReadOnly);
    if (!library.isOpen())
    {
        return ServiceResult::failure(2, library.error(), library.errorCode(), "dbPath");
    }
    if (!previewAssetsCurrent(a) || !previewAssetsCurrent(b))
    {
        return ServiceResult::failure(1, "comparison assets changed", "preview_stale");
    }
    if (auto status = prepareEvaluation(library, request, a); !status.ok)
    {
        return status;
    }
    LibraryFeatureStore::Reader reader(library, evaluation->records, 32ULL * 1024 * 1024, nullptr, &evaluation->session);
    const auto &config = request.config;
    const MosaicEngine::Config fixed;
    const cv::Size featureSize(a.featureWidth, a.featureHeight);
    std::vector<float> scoresA, scoresB;
    std::unordered_set<int> idsA, idsB;
    result.mapColumns = std::min(64, a.columns);
    result.mapRows = std::min(64, a.rows);
    result.changedMap.assign(size_t(result.mapColumns) * result.mapRows, 0);
    const auto total = a.imageIds.size();
    if (runtime)
    {
        runtime->stage("comparing_previews");
        runtime->advance("compared_tiles", 0, total, "tiles", true);
    }
    for (size_t position = 0; position < total; ++position)
    {
        if (canceled.load(std::memory_order_relaxed))
        {
            return ServiceResult::failure(1, "comparison canceled", "preview_canceled");
        }
        const int idA = a.imageIds[position], idB = b.imageIds[position];
        if (idA > 0)
        {
            ++result.matchedA;
            idsA.insert(idA);
        }
        if (idB > 0)
        {
            ++result.matchedB;
            idsB.insert(idB);
        }
        if (idA != idB)
        {
            ++result.changed;
            const auto x = position % a.columns * result.mapColumns / a.columns;
            const auto y = position / a.columns * result.mapRows / a.rows;
            result.changedMap[y * result.mapColumns + x] = 1;
        }
        if (idA > 0 && idB > 0)
        {
            const auto features = evaluation->features(position, a.columns, featureSize, config);
            const auto scoreA = evaluation->score(reader, features, idA, fixed);
            const auto scoreB = idA == idB ? scoreA : evaluation->score(reader, features, idB, fixed);
            if (scoreA && scoreB)
            {
                scoresA.push_back(static_cast<float>(scoreA->score));
                scoresB.push_back(static_cast<float>(scoreB->score));
                result.meanA += scoreA->score;
                result.meanB += scoreB->score;
            }
        }
        // Count unmatched positions as examined, and keep the progress lock out of most iterations.
        const auto completed = position + 1;
        if (runtime && (completed % 64 == 0 || completed == total))
        {
            runtime->advance("compared_tiles", completed, total, "tiles", completed == total);
        }
    }
    result.compared = scoresA.size();
    result.uniqueA = idsA.size();
    result.uniqueB = idsB.size();
    if (result.compared)
    {
        const auto p90 = [](std::vector<float> &values)
        {
            const auto index = values.size() * 9 / 10;
            std::nth_element(values.begin(), values.begin() + index, values.end());
            return values[index];
        };
        result.meanA /= result.compared;
        result.meanB /= result.compared;
        result.p90A = p90(scoresA);
        result.p90B = p90(scoresB);
    }

    // 缩略对照每个分桶取中心素材，差异图层则统计该区域内的所有格子。
    auto display = config;
    orientOutputTile(display, a.featureWidth, a.featureHeight);
    const double bucketWidth = double(display.nativeTileW) * a.columns / result.mapColumns;
    const double bucketHeight = double(display.nativeTileH) * a.rows / result.mapRows;
    const double scale = std::min(768.0 / (bucketWidth * result.mapColumns), 768.0 / (bucketHeight * result.mapRows));
    const int width = std::max(1, int(bucketWidth * scale)), height = std::max(1, int(bucketHeight * scale));
    ImageCache cache(32 * 1024 * 1024);
    const auto overview = [&](const MosaicSelection &selection, std::vector<unsigned char> &jpeg)
    {
        if (runtime)
        {
            runtime->stage("rendering_comparison");
            runtime->advance("comparison_rows", 0, result.mapRows, "rows", true);
        }
        cv::Mat image(result.mapRows * height, result.mapColumns * width, CV_8UC3, cv::Scalar());
        for (int row = 0; row < result.mapRows; ++row)
        {
            const auto y = int64_t(row * 2 + 1) * selection.rows / (2 * result.mapRows);
            for (int col = 0; col < result.mapColumns; ++col)
            {
                if (canceled.load(std::memory_order_relaxed))
                {
                    return false;
                }
                const auto x = int64_t(col * 2 + 1) * selection.columns / (2 * result.mapColumns);
                const auto id = selection.imageIds[y * selection.columns + x];
                const auto asset = selection.assets.find(id);
                if (asset != selection.assets.end())
                {
                    if (auto tile = cache.getShared(id, asset->second.path, width, height))
                    {
                        tile->copyTo(image(cv::Rect(col * width, row * height, width, height)));
                    }
                }
            }
            if (runtime)
            {
                runtime->advance("comparison_rows", row + 1, result.mapRows, "rows", row + 1 == result.mapRows);
            }
        }
        if (runtime)
        {
            runtime->stage("encoding_comparison");
        }
        return cv::imencode(".jpg", image, jpeg, {cv::IMWRITE_JPEG_QUALITY, 84});
    };
    if (!overview(a, result.imageA) || !overview(b, result.imageB))
    {
        return ServiceResult::failure(1, "comparison preview was not encoded", "preview_canceled");
    }
    return ServiceResult::success();
}
catch (const InvalidLibraryFeatures &error)
{
    return ServiceResult::failure(2, error.what(), "library_incompatible", "dbPath");
}
} // namespace mosaicraft
