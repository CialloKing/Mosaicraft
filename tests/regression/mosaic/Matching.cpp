#include "doctest.h"
#include "compute/cuda/CudaBackend.h"
#include "core/mosaic/matching/MatchingAccess.h"
#include "core/mosaic/matching/MatchingBatch.h"
#include "core/mosaic/matching/SelectionPolicy.h"
#include "core/runtime/WorkerPool.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <fstream>
#include <ios>
#include <iterator>
#include <limits>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <sqlite3.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("match-only uses feature payloads without photos output or usage writes")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    writeTargetImage(workspace.targetPath());
    REQUIRE(BuildService().run(makeBuildRequest(workspace)).ok);
    auto request = makeMosaicRequest(workspace);
    request.config.lRange = 255;
    Database db(request.dbPath, Database::OpenMode::Existing);
    REQUIRE(db.isOpen());
    // 不存在的素材路径可证明匹配入口没有偷偷走贴图或图像解码分支。
    sqlite3 *raw = nullptr;
    REQUIRE(sqlite3_open(request.dbPath.c_str(), &raw) == SQLITE_OK);
    REQUIRE(sqlite3_exec(raw, "UPDATE images SET file_path='missing-photo-' || id || '.png'", nullptr, nullptr, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_close(raw) == SQLITE_OK);
    const auto before = db.allRecords();
    MosaicEngine engine;
    MatchingAccess::configure(engine, MatchingLimits{}, true, 42);
    MatchingAccess::matchOnly(engine);
    std::vector<int> selected;
    MatchingAccess::captureSelections(engine, selected);
    RuntimeContext runtime(false);
    REQUIRE(engine.generate(request.inputPath, request.dbPath, request.outputPath, request.config, runtime));
    CHECK(selected.size() == 4);
    CHECK(std::all_of(selected.begin(), selected.end(), [](int index)
    {
        return index >= 0;
    }));
    CHECK_FALSE(fs::exists(workspace.mosaicPath()));
    CHECK(runtime.snapshot().format == "selection");
    CHECK(runtime.snapshot().artifacts.empty());
    for (int mode = 1; mode <= 4; ++mode)
    {
        SelectionOptions options;
        options.quality = mode != 2;
        options.spatial = mode != 1;
        options.expand = mode == 4;
        std::vector<int> reference;
        for (const size_t batch : {4, 1})
        {
            MatchingLimits limits;
            limits.maxTiles = batch;
            MatchingAccess::configure(engine, limits, true, 42);
            std::vector<SelectionDiagnostic> diagnostics;
            MatchingAccess::selectionPolicy(engine, options, &diagnostics);
            REQUIRE(engine.generate(request.inputPath, request.dbPath, request.outputPath, request.config, runtime));
            REQUIRE(diagnostics.size() == selected.size());
            for (const auto &diagnostic : diagnostics)
            {
                CHECK(diagnostic.selected >= 0);
                if (options.quality)
                {
                    CHECK(diagnostic.error <= diagnostic.limit);
                }
            }
            if (reference.empty())
            {
                reference = selected;
            }
            else
            {
                CHECK(selected == reference);
            }
        }
    }
    const auto after = db.allRecords();
    REQUIRE(after.size() == before.size());
    for (size_t i = 0; i < before.size(); ++i)
    {
        CHECK(after[i].id == before[i].id);
        CHECK(after[i].useCount == before[i].useCount);
    }
}

TEST_CASE("matching batches preserve seeded choices, padding and empty batches")
{
    const MatchingLimits limits;
    WorkerPool prefetch(1);
    std::atomic<bool> entered{false}, release{false};
    prefetch.start(1,
                   [&](size_t)
                   {
                       entered = true;
                       while (!release.load())
                       {
                           std::this_thread::yield();
                       }
                   });
    while (!entered.load())
    {
        std::this_thread::yield();
    }
    CHECK_THROWS_AS(prefetch.start(0,
                                   [](size_t)
                                   {
                                   }),
                    std::logic_error);
    release = true;
    prefetch.wait();
    prefetch.start(1,
                   [](size_t)
                   {
                       throw std::runtime_error("prefetch fault");
                   });
    CHECK_THROWS_AS(prefetch.wait(), std::runtime_error);
    prefetch.run(1,
                 [&](size_t)
                 {
                     entered = false;
                 });
    CHECK_FALSE(entered.load());
    CHECK(matchingBatchRows(limits, 180, 320, 150, 100, true) == 1024);
    MatchingBuffers gpuBuffers;
    gpuBuffers.resize(1024, 180 * 320 * 3, 150, true, true);
    CHECK(gpuBuffers.capacityBytes() <= gpuMatchingBufferBytes(1024, 180 * 320 * 3, 150, true));
    CHECK(2 * gpuMatchingBufferBytes(1024, 180 * 320 * 3, 150, true) < limits.hostBytes);
    CHECK(2 * gpuMatchingBufferBytes(256, 180 * 320 * 3, 150, true) > 64 * 1024 * 1024);
    CHECK(matchingBatchRows(MatchingLimits{1, 1, 1024}, 180, 320, 150, 100, false) == 1);
    CHECK(matchingBatchRows(limits, 180, 320, 10000, 1000000, false) < 1024);
    CHECK_THROWS_AS(checkedMatchProduct(std::numeric_limits<size_t>::max(), 2), std::overflow_error);
    FeatureMatrix<float, 192> matrix(10);
    auto *storage = matrix.data();
    matrix.resize(1);
    CHECK(matrix.data() == storage);
    CHECK_THROWS_AS(matrix.resize(std::numeric_limits<size_t>::max()), std::overflow_error);

    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    writeTargetImage(workspace.targetPath());
    auto build = makeBuildRequest(workspace);
    build.normalizeWidth = 180;
    build.normalizeHeight = 320;
    REQUIRE(BuildService().run(build).ok);
    auto request = makeMosaicRequest(workspace);
    request.config.outW = 41;
    request.config.outH = 73;
    request.config.topNRandom = 3;
    request.config.lRange = 255;
    request.config.adaptiveWeights = true;
    request.config.analyze = true;
    request.config.overlayStrength = 0.35;
    for (bool gpu : {false, true})
    {
        if (gpu && !cuda::isCudaAvailable())
        {
            continue;
        }
        request.config.useGpu = gpu;
        std::vector<int> reference;
        cv::Mat expected;
        std::string expectedBytes;
        const std::pair<size_t, bool> profiles[] = {{1, false}, {3, false}, {1, true}, {3, true}};
        for (const auto &profile : profiles)
        {
            const auto batch = profile.first;
            const bool pipeline = profile.second;
            if (!gpu && pipeline)
            {
                continue;
            }
            MosaicEngine engine;
            MatchingAccess::configure(engine, MatchingLimits{limits.hostBytes, limits.featureBytes, batch, pipeline},
                                       true, 123);
            std::vector<int> selected;
            MatchingAccess::captureSelections(engine, selected);
            RuntimeContext runtime(batch == 1);
            REQUIRE(engine.generate(request.inputPath, request.dbPath, request.outputPath, request.config, runtime));
            CHECK(runtime.snapshot().warnings.count("feature_missing") == 0);
            const auto pixels = imreadUnicode(request.outputPath);
            std::ifstream encoded(u8path(request.outputPath), std::ios::binary);
            const std::string bytes(std::istreambuf_iterator<char>(encoded), {});
            REQUIRE(selected.size() == 25);
            if (batch == 1 && !pipeline)
            {
                reference = selected;
                expected = pixels;
                expectedBytes = bytes;
            }
            else
            {
                CHECK(selected == reference);
                CHECK(cv::norm(pixels, expected, cv::NORM_INF) == 0);
                CHECK(bytes == expectedBytes);
            }
        }
    }
    // 首批亮度不匹配，后续批次仍须继续；全程无候选则明确失败。
    cv::Mat partial(64, 36, CV_8UC3, cv::Scalar(0, 0, 0));
    partial(cv::Rect(18, 0, 18, 64)).setTo(cv::Scalar(119, 119, 119));
    requireWriteImage(workspace.targetPath(), partial);
    cv::Mat lab;
    cv::cvtColor(partial(cv::Rect(18, 0, 18, 64)), lab, cv::COLOR_BGR2Lab);
    sqlite3 *connection = nullptr;
    REQUIRE(sqlite3_open(build.dbPath.c_str(), &connection) == SQLITE_OK);
    const auto sql = "UPDATE images SET avg_l=" + std::to_string(cv::mean(lab)[0]);
    const auto changed = sqlite3_exec(connection, sql.c_str(), nullptr, nullptr, nullptr);
    sqlite3_close(connection);
    REQUIRE(changed == SQLITE_OK);
    request.config.outW = 36;
    request.config.outH = 64;
    request.config.lRange = 1; // CUDA 与 OpenCV 的灰阶 LAB 量化有原有差异。
    request.config.analyze = false;
    request.config.topNRandom = 1;
    for (bool gpu : {false, true})
    {
        if (gpu && !cuda::isCudaAvailable())
        {
            continue;
        }
        request.config.useGpu = gpu;
        MosaicEngine engine;
        MatchingAccess::configure(engine, MatchingLimits{limits.hostBytes, limits.featureBytes, 1});
        std::vector<int> selected;
        MatchingAccess::captureSelections(engine, selected);
        REQUIRE(engine.generate(request.inputPath, request.dbPath, request.outputPath, request.config));
        CHECK(selected.front() == -1);
        CHECK(selected.back() >= 0);
        partial.setTo(cv::Scalar(0, 0, 0));
        requireWriteImage(workspace.targetPath(), partial);
        CHECK_FALSE(engine.generate(request.inputPath, request.dbPath, request.outputPath, request.config));
        partial(cv::Rect(18, 0, 18, 64)).setTo(cv::Scalar(119, 119, 119));
        requireWriteImage(workspace.targetPath(), partial);
    }
}
