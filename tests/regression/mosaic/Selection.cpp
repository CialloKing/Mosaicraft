#include "doctest.h"
#include "core/image/ImageSource.h"
#include "core/mosaic/MosaicSelection.h"
#include "core/preview/PreviewCache.h"
#include "core/preview/PreviewCandidates.h"
#include "core/preview/PreviewEvaluation.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <opencv2/core.hpp>
#include <sqlite3.h>
#include <string>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("preview asset version detects a timestamp-only change")
{
    TempWorkspace workspace;
    const auto path = workspace.inputDir() / u8path("预览素材.jpg");
    PreviewCatalogEntry entry{1, 0, {}, utf8(path), "hash"};
    REQUIRE(writeBytesUnicode(entry.path, {1, 2, 3}));
    const auto saved = previewAsset(entry);
    REQUIRE(saved.available);
    CHECK(saved.bytes == fs::file_size(path));
    CHECK(saved.modified == fs::last_write_time(path));
    CHECK(saved.current());

    fs::last_write_time(path, saved.modified - std::chrono::seconds(10));
    CHECK_FALSE(saved.current());
    const auto updated = previewAsset(entry);
    CHECK(updated.bytes == saved.bytes);
    CHECK(updated.modified == fs::last_write_time(path));
    CHECK(updated.version() != saved.version());
    REQUIRE(fs::remove(path));
    CHECK_FALSE(updated.current());
    CHECK_FALSE(previewAsset(entry).available);
}

TEST_CASE("interactive selection is read-only and pins the exported tiles and analysis")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    writeTargetImage(workspace.targetPath());
    REQUIRE(BuildService().run(makeBuildRequest(workspace)).ok);
    auto request = makeMosaicRequest(workspace);
    request.config.nativeTileW = 36;
    request.config.nativeTileH = 64;
    request.config.lRange = 255;
    request.config.topNRandom = 3;
    request.config.analyze = true;
    const auto before = readBytesUnicode(request.dbPath);

    PreviewWorkspace cache;
    std::atomic_bool canceled{false};
    MosaicSelection selection;
    REQUIRE(MosaicService().preview(request, 42, cache, canceled, selection).ok);
    CHECK(readBytesUnicode(request.dbPath) == before);
    CHECK(fs::is_empty(workspace.outputDir()));
    REQUIRE(selection.imageIds.size() == 4);
    CHECK(selection.analysis.imageIds == selection.imageIds);

    auto different = request;
    different.config.topNRandom = 1;
    CHECK_FALSE(MosaicEngine::selectionCurrent(different.inputPath, different.dbPath, different.config, selection));
    MosaicSelection adjusted;
    different.config.lRange = 254;
    const auto hot = MosaicService().preview(different, 42, cache, canceled, adjusted);
    REQUIRE(hot.ok);
    CHECK(hot.runtime.metrics.at("previewIndexReused") == 1);
    CHECK(hot.runtime.metrics.at("previewCandidatesReused") == 1);

    different.config.analyze = false;
    different.config.neighborPenalty = 0.1;
    MosaicSelection cached, fresh;
    const auto reused = MosaicService().preview(different, 42, cache, canceled, cached);
    REQUIRE(reused.ok);
    CHECK(reused.runtime.metrics.at("previewScoresReused") == 1);
    PreviewWorkspace freshCache;
    REQUIRE(MosaicService().preview(different, 42, freshCache, canceled, fresh).ok);
    CHECK(cached.imageIds == fresh.imageIds);
    CHECK(cached.referenceSize == fresh.referenceSize);
    for (size_t position = 0; position < cached.imageIds.size(); ++position)
    {
        CHECK(cached.recommendationsAt(position) == fresh.recommendationsAt(position));
    }

    PreviewCandidateRow fromCache, recomputed;
    const PreviewWorkspace coldCandidates;
    REQUIRE(previewCandidates(different, cached, cache, 1, 3, fromCache).ok);
    REQUIRE(previewCandidates(different, cached, coldCandidates, 1, 3, recomputed).ok);
    CHECK(fromCache.source == PreviewScoreSource::PreviewCache);
    CHECK(recomputed.source == PreviewScoreSource::CpuRecomputed);
    REQUIRE(fromCache.candidates.size() == 3);
    REQUIRE(recomputed.candidates.size() == fromCache.candidates.size());
    for (size_t i = 0; i < fromCache.candidates.size(); ++i)
    {
        const auto &expected = fromCache.candidates[i];
        const auto &actual = recomputed.candidates[i];
        CHECK(actual.imageId == expected.imageId);
        CHECK(actual.matchScore == doctest::Approx(expected.matchScore).epsilon(1e-6));
    }

    // 延迟取格必须使用本次任务。解释图与评分共享一次读取，不能再以空任务取第二次。
    struct ProbeSource : ImageSource
    {
        explicit ProbeSource(const cv::Mat &image) : pixels(image)
        {
            info.width = image.cols;
            info.height = image.rows;
            info.supportsEfficientRegionRead = true;
        }
        cv::Mat read(cv::Rect area, const ImageRead &task) override
        {
            CHECK(task.threads == 2);
            REQUIRE(task.check);
            ++reads;
            return pixels(area);
        }
        cv::Mat pixels;
        int reads = 0;
    };
    auto probe = std::make_shared<ProbeSource>(cache.target.resident());
    auto lazy = cached;
    lazy.referencePixels = std::make_shared<TargetImage>(probe, cache.target.size());
    lazy.referencePixels->pad({cached.columns * different.config.tileW, cached.rows * different.config.tileH});
    auto query = different;
    query.config.threads = 2;
    RuntimeContext readTask(false);
    REQUIRE(previewCandidates(query, lazy, coldCandidates, 1, 3, recomputed, &readTask).ok);
    CHECK(probe->reads == 1);
    std::vector<PreviewTileScore> scores;
    REQUIRE(evaluatePreview(query, lazy, {{1}}, true, scores, &readTask).ok);
    CHECK(probe->reads == 2);
    CHECK_FALSE(scores.front().targetPng.empty());

    // 改变下一格的首选是否在上一格出现，推荐顺序仍应相同。
    const auto originalRank = cached.recommendationsAt(1);
    const int replacement = originalRank[originalRank[0] == cached.imageIds[0] ? 1 : 0];
    REQUIRE(replacement > 0);
    const auto *asset = cached.catalog->find(replacement);
    REQUIRE(asset);
    const auto version = previewAsset(*asset).version();
    auto edited = cached;
    REQUIRE(edited.replaceAsset(0, replacement, version) == PreviewEditResult::Applied);
    CHECK(edited.replaceAsset(0, replacement, version) == PreviewEditResult::Unchanged);
    CHECK(edited.manualEdits == 1);
    const auto editedRank = edited.recommendationsAt(1);
    CHECK(editedRank == originalRank);
    CHECK(cached.recommendationsAt(1) == originalRank);
    REQUIRE(previewCandidates(different, edited, cache, 1, 1, fromCache).ok);
    REQUIRE(fromCache.candidates.size() == 1);
    CHECK(fromCache.candidates.front().imageId == editedRank[0]);

    auto weighted = different;
    weighted.config.labWeight += 0.1;
    weighted.config.benchmark = true;
    MosaicSelection afterWeight, freshWeight;
    const auto weightResult = MosaicService().preview(weighted, 42, cache, canceled, afterWeight);
    REQUIRE(weightResult.ok);
    CHECK(weightResult.runtime.metrics.at("previewScoresReused") == 0);
    CHECK(weightResult.runtime.metrics.at("previewTileFeaturesReused") == 1);
    CHECK(weightResult.runtime.metrics.at("previewCandidatesReused") == 1);
    CHECK(weightResult.runtime.metrics.at("previewCacheReservedBytes") > 0);
    PreviewWorkspace empty;
    REQUIRE(MosaicService().preview(weighted, 42, empty, canceled, freshWeight).ok);
    CHECK(afterWeight.imageIds == freshWeight.imageIds);
    CHECK(afterWeight.referenceSize == freshWeight.referenceSize);
    REQUIRE(cache.candidates);
    REQUIRE(empty.candidates);
    CHECK(cache.candidates->data == empty.candidates->data);
    REQUIRE(cache.scores);
    REQUIRE(empty.scores);
    CHECK(cache.scores->indices == empty.scores->indices);
    CHECK(cache.scores->values == empty.scores->values);

    auto scaled = request;
    scaled.config.outW = scaled.config.outH = 0;
    scaled.config.targetPercentMilli = 50000;
    MosaicSelection half, twice;
    REQUIRE(MosaicService().preview(scaled, 42, cache, canceled, half).ok);
    CHECK(half.columns == 2);
    CHECK(half.rows == 2);
    scaled.config.targetPercentMilli = 200000;
    CHECK_FALSE(MosaicEngine::selectionCurrent(scaled.inputPath, scaled.dbPath, scaled.config, half));
    REQUIRE(MosaicService().preview(scaled, 42, cache, canceled, twice).ok);
    CHECK(twice.columns == 8);
    CHECK(twice.rows == 8);

    const auto reserved = PreviewCacheReservation::totalBytes();
    canceled = true;
    PreviewWorkspace canceledWorkspace;
    MosaicSelection canceledSelection;
    CHECK_FALSE(MosaicService().preview(weighted, 42, canceledWorkspace, canceled, canceledSelection).ok);
    CHECK(PreviewCacheReservation::totalBytes() == reserved);
    canceled = false;

    const auto original = readBytesUnicode(request.inputPath);
    requireWriteImage(workspace.targetPath(), cv::Mat(64, 36, CV_8UC3, cv::Scalar(40, 90, 140)));
    CHECK_FALSE(MosaicEngine::selectionCurrent(request.inputPath, request.dbPath, request.config, selection));
    RuntimeContext staleRuntime(false);
    const auto stale = MosaicService().run(request, staleRuntime, &selection);
    CHECK_FALSE(stale.ok);
    CHECK(stale.runtime.diagnostic.code == "preview_stale");
    CHECK_FALSE(fs::exists(workspace.mosaicPath()));
    REQUIRE(writeBytesUnicode(request.inputPath, original));

    REQUIRE(MosaicEngine::selectionCurrent(request.inputPath, request.dbPath, request.config, selection));
    RuntimeContext runtime(false);
    const auto result = MosaicService().run(request, runtime, &selection);
    REQUIRE(result.ok);
    CHECK(result.runtime.metrics.at("reusedPreviewSelection") == 1);
    const auto output = imreadUnicode(request.outputPath);
    REQUIRE(output.size() == cv::Size(72, 128));
    for (size_t position = 0; position < selection.imageIds.size(); ++position)
    {
        const auto image = imreadUnicode(selection.assets.at(selection.imageIds[position]).path);
        const cv::Rect region(static_cast<int>(position % 2) * 36, static_cast<int>(position / 2) * 64, 36, 64);
        REQUIRE(image.size() == region.size());
        CHECK(cv::norm(output(region), image, cv::NORM_INF) == 0);
    }
    CHECK(request.config.usePenalty == 0);
    auto penalized = request;
    penalized.config.usePenalty = 0.01;
    MosaicSelection withHistory;
    REQUIRE(MosaicService().preview(penalized, 42, cache, canceled, withHistory).ok);
    CHECK(MosaicEngine::selectionCurrent(penalized.inputPath, penalized.dbPath, penalized.config, withHistory));
    const int bestMatch = withHistory.recommendationsAt(0)[0];
    REQUIRE(bestMatch > 0);
    // 提高匹配首选的历史计数，自动选图应避开它，手动推荐仍将它排在首位。
    REQUIRE(fixtureSql(workspace.dbPath(),
                       "UPDATE images SET use_count = 100 WHERE id = " + std::to_string(bestMatch)) == SQLITE_OK);
    CHECK(MosaicEngine::selectionCurrent(request.inputPath, request.dbPath, request.config, selection));
    CHECK_FALSE(MosaicEngine::selectionCurrent(penalized.inputPath, penalized.dbPath, penalized.config, withHistory));

    penalized.config.analyze = false;
    penalized.config.topNRandom = 1;
    penalized.config.usePenalty = 1000;
    MosaicSelection penalizedSelection, reranked;
    REQUIRE(MosaicService().preview(penalized, 42, cache, canceled, penalizedSelection).ok);
    CHECK(penalizedSelection.imageIds[0] != bestMatch);
    CHECK(penalizedSelection.recommendationsAt(0) == withHistory.recommendationsAt(0));
    REQUIRE(previewCandidates(penalized, penalizedSelection, cache, 0, 1, fromCache).ok);
    REQUIRE(previewCandidates(penalized, penalizedSelection, coldCandidates, 0, 1, recomputed).ok);
    REQUIRE(fromCache.candidates.size() == 1);
    REQUIRE(recomputed.candidates.size() == 1);
    CHECK(fromCache.candidates.front().imageId == bestMatch);
    CHECK(recomputed.candidates.front().imageId == bestMatch);
    CHECK(recomputed.candidates.front().matchScore == doctest::Approx(fromCache.candidates.front().matchScore));
    const auto historyReplay = MosaicService().preview(penalized, 42, cache, canceled, reranked);
    REQUIRE(historyReplay.ok);
    CHECK(historyReplay.runtime.metrics.at("previewScoresReused") == 1);
    CHECK(reranked.imageIds == penalizedSelection.imageIds);
}

TEST_CASE("nearby repeat penalty keeps the only matching asset eligible")
{
    TempWorkspace workspace;
    const cv::Scalar color(40, 90, 140);
    requireWriteImage(workspace.inputDir() / "tile.png", cv::Mat(64, 36, CV_8UC3, color));
    REQUIRE(BuildService().run(makeBuildRequest(workspace)).ok);

    auto request = makeMosaicRequest(workspace);
    request.config.outH = request.config.tileH;
    request.config.candidates = 1;
    request.config.neighborPenalty = 0;
    requireWriteImage(workspace.targetPath(), cv::Mat(request.config.outH, request.config.outW, CV_8UC3, color));

    PreviewWorkspace cache;
    std::atomic_bool canceled(false);
    MosaicSelection selection;
    REQUIRE(MosaicService().preview(request, 42, cache, canceled, selection).ok);
    REQUIRE(selection.imageIds.size() == 2);
    REQUIRE(selection.imageIds[0] > 0);
    CHECK(selection.imageIds[1] == selection.imageIds[0]);
    REQUIRE(selection.decisions.size() == 2);
    CHECK(selection.decisions[1].neighborPenalty >= 500.0);

    PreviewCandidateRow row;
    REQUIRE(previewCandidates(request, selection, cache, 1, 1, row).ok);
    REQUIRE(row.candidates.size() == 1);
    const auto &repeat = row.candidates.front();
    CHECK(repeat.imageId == selection.imageIds[0]);
    CHECK(repeat.matchScore == doctest::Approx(0));
}

TEST_CASE("interactive preview returns the full selection above 160000 tiles")
{
    TempWorkspace workspace;
    const cv::Scalar color(40, 90, 140);
    requireWriteImage(workspace.inputDir() / "tile.png", cv::Mat(1, 1, CV_8UC3, color));
    auto build = makeBuildRequest(workspace);
    build.normalizeWidth = build.normalizeHeight = 1;
    REQUIRE(BuildService().run(build).ok);

    constexpr int columns = 401, rows = 400, tileSize = 4;
    requireWriteImage(workspace.targetPath(), cv::Mat(rows * tileSize, columns * tileSize, CV_8UC3, color));
    auto request = makeMosaicRequest(workspace);
    request.config.outW = request.config.outH = 0;
    request.config.tileW = request.config.tileH = tileSize;
    request.config.candidates = request.config.neighborWindow = 1;

    PreviewWorkspace cache;
    std::atomic_bool canceled{false};
    MosaicSelection selection;
    const auto result = MosaicService().preview(request, 42, cache, canceled, selection);
    REQUIRE_MESSAGE(result.ok, result.message);
    CHECK(selection.columns == columns);
    CHECK(selection.rows == rows);
    REQUIRE(selection.imageIds.size() == columns * rows);
    CHECK(selection.imageIds.back() > 0);
    CHECK(MosaicEngine::selectionCurrent(request.inputPath, request.dbPath, request.config, selection));
}
