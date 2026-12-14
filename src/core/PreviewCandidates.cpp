#include "PreviewCandidates.h"

#include "compute/PortableCompute.h"
#include "FeatureIndex.h"
#include "LibraryAccess.h"
#include "MatchInspection.h"
#include "MatchingScore.h"
#include "MosaicPlanning.h"
#include "MosaicSelection.h"
#include "MosaicService.h"
#include "TileFeatures.h"
#include "UnicodeIO.h"

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <cmath>
#include <limits>
#include <mutex>

namespace mosaicraft
{
namespace detail
{
void rankPreviewCandidates(std::vector<PreviewCandidate> &candidates, size_t limit)
{
    // 同分保留候选原顺序，不按素材属性再次排序。
    std::stable_sort(candidates.begin(), candidates.end(),
        [](const PreviewCandidate &left, const PreviewCandidate &right)
        {
            return left.matchScore < right.matchScore;
        });
    candidates.resize(std::min(limit, candidates.size()));
}

bool cachedPreviewCandidates(const PreviewScores &scores, size_t position, size_t limit,
                             std::vector<PreviewCandidate> &candidates)
{
    if (scores.candidates <= 0)
    {
        return false;
    }
    const auto count = static_cast<size_t>(scores.candidates);
    if (position >= std::min(scores.indices.size(), scores.values.size()) / count)
    {
        return false;
    }
    candidates.reserve(count);
    const auto offset = position * count;
    for (size_t i = offset; i < offset + count; ++i)
    {
        const int index = scores.indices[i];
        if (index >= 0)
        {
            candidates.push_back({scores.imageIds[index], scores.values[i]});
        }
    }
    rankPreviewCandidates(candidates, limit);
    return true;
}
} // namespace detail

namespace
{
void loadFeatures(const cv::Mat &tile, cv::Size size, bool fast, MatchingBuffers &buffers)
{
    cv::Mat resized, lab, gray;
    cv::resize(tile, resized, size, 0, 0, cv::INTER_LINEAR);
    cv::cvtColor(resized, lab, cv::COLOR_BGR2Lab);
    cv::cvtColor(resized, gray, cv::COLOR_BGR2GRAY);
    const bool trial = MOSAICRAFT_TRIAL_CPU_TILES && fast;
    const auto mean = trial ? detail::gridAndMean(lab, buffers.grid[0].data()) : cv::mean(lab);
    buffers.l[0] = mean[0];
    buffers.a[0] = mean[1];
    buffers.b[0] = mean[2];
    buffers.edge[0] = computeEdgeDensityFromGray(gray);
    if (trial)
    {
        cv::Mat tiny(16, 16, CV_8UC1, buffers.tiny[0].data());
        cv::resize(gray, tiny, tiny.size(), 0, 0, cv::INTER_AREA);
        detail::lbpInto(gray, buffers.lbp[0].data(), MOSAICRAFT_TRIAL_LBP_SIMD);
    }
    else
    {
        buffers.grid[0] = computeGrid8x8FromLab(lab);
        buffers.tiny[0] = computeTinyImageFromGray(gray);
        buffers.lbp[0] = computeLBPHistogramFromGray(gray);
    }
}

bool prepareFeatures(const MosaicRequest &request, const MosaicSelection &selection,
                     const PreviewWorkspace &workspace, size_t position, MatchingBuffers &buffers)
{
    if (workspace.tileFeatures && position < workspace.tileFeatures->data.size())
    {
        const auto &features = workspace.tileFeatures->data[position];
        buffers.l[0] = features.l;
        buffers.a[0] = features.a;
        buffers.b[0] = features.b;
        buffers.edge[0] = features.edge;
        std::copy(features.grid.begin(), features.grid.end(), buffers.grid[0].data());
        std::copy(features.tiny.begin(), features.tiny.end(), buffers.tiny[0].data());
        std::copy(features.lbp.begin(), features.lbp.end(), buffers.lbp[0].data());
        return true;
    }

    TargetImage target = selection.referencePixels ? *selection.referencePixels : workspace.target;
    const auto &config = request.config;
    const auto task = imageRead(nullptr, config.threads);
    if (workspace.target.empty() && previewPathVersion(request.inputPath) != selection.targetVersion)
    {
        return false;
    }
    if (target.empty())
    {
        auto source = openImageSource(request.inputPath, task);
        const auto size = source->metadata().size();
        TargetGeometry geometry;
        std::string error;
        if (!resolveTargetGeometry(size.width, size.height, config, geometry, error) ||
            geometry.columns != selection.columns || geometry.rows != selection.rows)
        {
            return false;
        }
        target = TargetImage(source, {geometry.width, geometry.height}, task);
    }
    target.pad({config.tileW * selection.columns, config.tileH * selection.rows});
    const cv::Rect region(static_cast<int>(position % selection.columns) * config.tileW,
                          static_cast<int>(position / selection.columns) * config.tileH, config.tileW, config.tileH);
    loadFeatures(target.readRegion(region, task), {selection.featureWidth, selection.featureHeight},
                 config.scoreMode == ScoreMode::Fast, buffers);
    return true;
}

void setWeights(MatchingBuffers &buffers, const MosaicEngine::Config &config)
{
    auto weights = normalizedMatchWeights(config);
    if (config.adaptiveWeights)
    {
        weights = adaptiveTileWeights(classifyTile(buffers.edge[0], buffers.grid[0], buffers.lbp[0]), weights);
    }
    buffers.labW[0] = weights[0];
    buffers.gridW[0] = weights[1];
    buffers.tinyW[0] = weights[2];
    buffers.edgeW[0] = weights[3];
    buffers.lbpW[0] = weights[4];
}
} // namespace

ServiceResult previewCandidates(const MosaicRequest &request, const MosaicSelection &selection,
                                const PreviewWorkspace &workspace, size_t position, size_t limit,
                                PreviewCandidateRow &result, RuntimeContext *runtime)
try
{
    const auto &config = request.config;
    result = {};
    if (selection.columns <= 0 || position >= selection.indices.size() ||
        position > std::numeric_limits<int>::max() || config.candidates <= 0)
    {
        return ServiceResult::failure(1, "invalid preview tile or candidate count", "invalid_candidate_query");
    }
    if (workspace.catalog && workspace.catalog != selection.catalog)
    {
        return ServiceResult::failure(1, "the candidate workspace belongs to another preview", "preview_stale");
    }
    if (!limit)
    {
        return ServiceResult::success();
    }
    if (workspace.scores && workspace.scores->candidates == config.candidates &&
        detail::cachedPreviewCandidates(*workspace.scores, position, limit, result.candidates))
    {
        return ServiceResult::success();
    }

    std::lock_guard<std::mutex> lock(pipelineMutex());
    if (runtime)
    {
        runtime->stage("reading_library");
    }
    const LibraryAccess library(selection.dbPath, false);
    if (!library.acquired())
    {
        return ServiceResult::failure(1, library.error(), library.errorCode());
    }
    Database database(selection.dbPath, Database::OpenMode::ReadOnly);
    if (!database.isOpen())
    {
        return ServiceResult::failure(1, database.error(), database.errorCode());
    }
    int featureWidth = 0, featureHeight = 0;
    Database::RecordReadProgress reportRead;
    if (runtime)
    {
        const auto total = database.totalCount();
        reportRead = [runtime, total](size_t completed)
        {
            runtime->advance("reading_library", completed, total, "images", completed == size_t(total));
        };
        reportRead(0);
    }
    const auto records = database.allRecords(config.usePenalty > 0, reportRead);
    if (!readLibraryDimensions(database, featureWidth, featureHeight) ||
        featureWidth != selection.featureWidth || featureHeight != selection.featureHeight ||
        records.empty() || previewLibraryVersion(database.assetKey(), records, featureWidth, featureHeight, config.usePenalty > 0) != selection.libraryVersion)
    {
        return ServiceResult::failure(1, "the preview library changed", "preview_stale");
    }
    if (runtime)
    {
        runtime->stage("matching");
    }
    MatchingBuffers buffers;
    buffers.resize(1, 0, config.candidates, false, false);
    if (!prepareFeatures(request, selection, workspace, position, buffers))
    {
        return ServiceResult::failure(1, "the preview target changed", "preview_stale");
    }

    const auto featureDirectory = u8path(database.path()).parent_path() / "index";
    auto &indices = buffers.indices;
    const auto count = indices.size();
    if (workspace.candidates && position < workspace.candidates->data.size() / count)
    {
        std::copy_n(workspace.candidates->data.begin() + position * count, count, indices.begin());
    }
    else
    {
        auto index = workspace.index;
        if (!index)
        {
            index = std::make_shared<FeatureIndex>();
            if (!index->load(pathToUtf8(featureDirectory / "lib.ann196"), FeatureIndex::kDimension, records) &&
                !index->build(records))
            {
                return ServiceResult::failure(1, "cannot open the library search index", "library_unavailable");
            }
        }
        writeTileVector(buffers.l[0], buffers.a[0], buffers.b[0], buffers.grid[0], buffers.edge[0], buffers.queries.data());
        WorkerPool workers(cpuWorkers(buffers.queries.size() / FeatureIndex::kDimension, config.threads));
        index->queryBatch(buffers.queries, config.candidates, indices, workers, MOSAICRAFT_TRIAL_ANN_ROWS);
    }
    for (auto &index : indices)
    {
        filterCandidateLightness(index, records, buffers.l[0], config.lRange);
    }
    setWeights(buffers, config);
    LibraryFeatureStore::Reader reader(database, records, 32ULL * 1024 * 1024);
    reader.prepare(indices);
    result.candidates.reserve(count);
    for (const int index : indices)
    {
        if (index >= 0)
        {
            const auto &asset = records[index];
            const auto &features = reader.get(index);
            const double score = config.scoreMode == ScoreMode::Fast
                ? weightedFastScore(buffers, 0, compute::fp32Distances(buffers, 0, asset, features))
                : cpuBaseScore(buffers, 0, asset, features, 0);
            if (!std::isfinite(score))
            {
                throw std::runtime_error("non-finite feature score");
            }
            result.candidates.push_back({asset.id, score});
        }
    }
    // 补算使用 CPU，不能将它标成原 GPU 预览的分数。
    result.source = PreviewScoreSource::CpuRecomputed;
    detail::rankPreviewCandidates(result.candidates, limit);
    return ServiceResult::success();
}
catch (const InvalidLibraryFeatures &error)
{
    return ServiceResult::failure(2, error.what(), "library_incompatible", "dbPath");
}
} // namespace mosaicraft
