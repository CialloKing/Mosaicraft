#include "doctest.h"
#include "compute/cuda/CudaBackend.h"
#include "compute/cuda/scoring/CompatibleScoring.h"
#include "core/features/FeatureExtractor.h"
#include "core/features/FeatureUtils.h"
#include "core/library/storage/LibraryFeatureStore.h"
#include "core/mosaic/matching/MatchingBatch.h"
#include "core/mosaic/matching/MatchingScore.h"
#include "tests/support/RegressionFixtures.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <opencv2/core.hpp>
#include <stdexcept>
#include <string>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("compatible CUDA scores are exact and failures never publish partial results")
{
    using namespace mosaicraft::cuda;
    CompatibleScoreWorkspace scoring;
    if (!isCudaAvailable())
    {
        CHECK_FALSE(scoring.prepare(1, 1, 1, 1024 * 1024));
        return;
    }
    TempWorkspace workspace;
    fs::create_directories(workspace.libraryDir());
    Database database(utf8(workspace.dbPath()));
    REQUIRE(database.createTables());
    REQUIRE(database.beginImmediateTransaction());
    std::vector<TextureFeatures> textures(67);
    std::vector<ImageRecord> records(67);
    cv::RNG rng(5739);
    for (size_t i = 0; i < records.size(); ++i)
    {
        cv::Mat image(17, 31, CV_8UC3);
        rng.fill(image, cv::RNG::UNIFORM, 0, 256);
        FeatureExtractor().compute(image, records[i], &textures[i]);
        records[i].id = static_cast<int>(i);
        records[i].useCount = static_cast<int>(i * 37);
        if (i % 2)
        {
            for (float &value : records[i].gridLab)
            {
                value = rng.uniform(0.0f, 255.0f);
            }
        }
    }
    records[3] = records[2]; // 完全平分的两个图库索引。
    textures[3] = textures[2];
    for (size_t i = 0; i < records.size(); ++i)
    {
        records[i].id = static_cast<int>(i + 1);
        records[i].filePath = utf8(workspace.libraryDir() / (std::to_string(i) + ".png"));
        REQUIRE(database.insertImage(records[i], textures[i]));
    }
    REQUIRE(database.commitTransaction());
    LibraryFeatureStore::Reader reader(database, records);
    const int candidates = 73;
    MatchingBuffers tiles;
    tiles.resize(256, 0, candidates, false, false);
    for (int row = 0; row < 256; ++row)
    {
        const auto &record = records[row % records.size()];
        const auto &features = reader.get(row % records.size());
        tiles.l[row] = record.avgL;
        tiles.a[row] = record.avgA;
        tiles.b[row] = record.avgB;
        tiles.edge[row] = record.edgeDensity;
        tiles.grid[row] = record.gridLab;
        std::copy(features.tiny.begin(), features.tiny.end(), tiles.tiny[row].data());
        std::copy(features.lbp.begin(), features.lbp.end(), tiles.lbp[row].data());
        if (row % 3)
        {
            for (int bin = 0; bin < 256; ++bin)
            {
                tiles.lbp[row][bin] = std::nextafter(tiles.lbp[row][bin], 1.0f);
            }
            for (int cell = 0; cell < 192; ++cell)
            {
                tiles.grid[row][cell] = std::nextafter(tiles.grid[row][cell], 0.0f);
            }
        }
        tiles.labW[row] = row % 7 == 0 ? 0 : rng.uniform(0.0, 1.0);
        tiles.gridW[row] = rng.uniform(0.0, 1.0);
        tiles.tinyW[row] = rng.uniform(0.0, 1.0);
        tiles.edgeW[row] = rng.uniform(0.0, 1.0);
        tiles.lbpW[row] = rng.uniform(0.0, 1.0);
        for (int j = 0; j < candidates; ++j)
        {
            tiles.indices[size_t(row) * candidates + j] = j < 67 ? j : (j % 2 ? -1 : 67);
        }
    }
    constexpr size_t budget = 1024 * 1024;
    REQUIRE(scoring.prepare(256, candidates, 67, budget, budget));
    REQUIRE(scoring.capacity() == 256);
    GpuTimings upload, timing;
    scoring.uploadLibrary(records, reader, &upload);
    CHECK(upload.uploadBytes == scoring.libraryBytes());
    for (int count : {256, 1, 7})
    {
        for (double penalty : {0.0, 0.01, 0.123456789})
        {
            std::vector<double> result(size_t(count) * candidates);
            scoring.score(tiles, count, penalty, result.data(), &timing);
            for (int row = 0; row < count; ++row)
            {
                for (int j = 0; j < candidates; ++j)
                {
                    const double expected = j < 67 ? cpuBaseScore(tiles, row, records[j], reader.get(j), penalty)
                                                    : std::numeric_limits<double>::max();
                    CAPTURE(row);
                    CAPTURE(j);
                    CAPTURE(penalty);
                    REQUIRE(result[size_t(row) * candidates + j] == expected);
                }
            }
        }
    }
    std::vector<float> compact(candidates);
    const auto wideBytes = scoring.deviceBytes();
    REQUIRE(scoring.prepare(256, candidates, 67, budget, budget, CompatibleScoreFault::None, nullptr, true));
    REQUIRE(scoring.capacity() == 256);
    CHECK(scoring.deviceBytes() + 256 * candidates * sizeof(float) == wideBytes);
    scoring.uploadLibrary(records, reader);
    GpuTimings fastTiming;
    std::vector<double> incompatible(candidates);
    CHECK_THROWS_AS(scoring.score(tiles, 1, 0, incompatible.data()), std::invalid_argument);
    scoring.score(tiles, 1, 0, nullptr, &fastTiming, compact.data());
    CHECK(fastTiming.downloadBytes == candidates * sizeof(float));
    for (int i = 0; i < 67; ++i)
    {
        CHECK(compact[i] == doctest::Approx(cpuBaseScore(tiles, 0, records[i], reader.get(i), 0)).epsilon(0.0001));
    }
    CHECK(timing.eventComputeMs > 0);
    CHECK(timing.downloadBytes > 0);
    CHECK(scoring.hostBytes() <= budget);
    CHECK(scoring.deviceBytes() <= budget);
    std::vector<double> result(candidates, -1234);
    CHECK_THROWS_AS(scoring.score(tiles, 257, 0, result.data()), std::invalid_argument);
    CHECK_FALSE(scoring.prepare(1, candidates, 67, 1));
    CHECK_FALSE(scoring.prepare(1, candidates, 67, budget, 1));
    for (auto fault : {CompatibleScoreFault::LibraryAllocation, CompatibleScoreFault::TemporaryAllocation,
                       CompatibleScoreFault::PinnedAllocation})
    {
        CHECK_FALSE(scoring.prepare(1, candidates, 67, budget, budget, fault));
        CHECK(scoring.hostBytes() == 0);
        CHECK(scoring.deviceBytes() == 0);
        CHECK(scoring.libraryBytes() == 0);
    }
    for (auto fault : {CompatibleScoreFault::LibraryUpload, CompatibleScoreFault::ScoreUpload,
                       CompatibleScoreFault::Kernel, CompatibleScoreFault::Synchronize})
    {
        REQUIRE(scoring.prepare(1, candidates, 67, budget, budget, fault));
        if (fault == CompatibleScoreFault::LibraryUpload)
        {
            CHECK_THROWS_AS(scoring.uploadLibrary(records, reader), std::runtime_error);
        }
        else
        {
            scoring.uploadLibrary(records, reader);
            CHECK_THROWS_AS(scoring.score(tiles, 1, 0, result.data()), std::runtime_error);
        }
        CHECK(std::all_of(result.begin(), result.end(), [](double value)
        {
            return value == -1234;
        }));
        CHECK_THROWS_AS(scoring.score(tiles, 1, 0, result.data()), std::invalid_argument);
    }
    REQUIRE(scoring.prepare(256, candidates, 67, 16384, 16384));
    CHECK(scoring.capacity() < 256);
    scoring.uploadLibrary(records, reader);
    scoring.score(tiles, 1, 0, result.data());
    CHECK(result[2] == result[3]);
}
