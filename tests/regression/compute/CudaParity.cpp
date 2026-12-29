#include "doctest.h"
#include "compute/ComputeBackend.h"
#include "compute/cuda/CudaBackend.h"
#include "core/features/FeatureExtractor.h"
#include "core/features/FeatureUtils.h"
#include "core/mosaic/matching/MatchingAccess.h"
#include "core/mosaic/matching/MatchingBatch.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "tests/support/RegressionFixtures.h"

#include <cstddef>
#include <fstream>
#include <ios>
#include <iterator>
#include <sqlite3.h>
#include <stdexcept>
#include <unordered_map>
#include <vector>

using namespace mosaicraft;
using namespace mosaicraft::test;

TEST_CASE("dynamic CUDA keeps CPU library records selections analysis and encoded pixels")
{
    TempWorkspace workspace;
    writeLibraryImages(workspace.inputDir());
    writeTargetImage(workspace.targetPath());
    auto build = makeBuildRequest(workspace);
    build.normalizeWidth = 255;
    build.normalizeHeight = 257;
    build.threads = 3;
    // This fixture injects CUDA faults; a Vulkan-only build must use the CPU reference instead.
    const bool vulkanOnlyAuto = compute::automaticVulkan(BackendPolicy::Auto, "auto");
    if (vulkanOnlyAuto)
    {
        build.backend = BackendPolicy::Cpu;
    }
    REQUIRE(BuildService().run(build).ok);
    const auto bytes = [](const fs::path &path)
    {
        std::ifstream input(path, std::ios::binary);
        return std::vector<char>(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    };
    std::vector<ImageRecord> original;
    {
        Database db(build.dbPath);
        original = db.allRecords();
        REQUIRE(original.size() == 10);
        for (const auto &record : original)
        {
            ImageRecord expected;
            TextureFeatures texture;
            FeatureExtractor().compute(imreadUnicode(record.filePath), expected, &texture);
            std::unordered_map<int, TextureFeatures> payloads;
            REQUIRE(db.readTextures({record.id}, payloads));
            CHECK(payloads.at(record.id).tiny == texture.tiny);
            CHECK(payloads.at(record.id).lbp == texture.lbp);
            CHECK(record.avgL == expected.avgL);
            CHECK(record.avgA == expected.avgA);
            CHECK(record.avgB == expected.avgB);
            CHECK(record.gridLab == expected.gridLab);
            CHECK(record.edgeDensity == expected.edgeDensity);
        }
    }
    build.appendMode = true;
    REQUIRE(BuildService().run(build).ok);
    {
        Database db(build.dbPath);
        const auto repeated = db.allRecords();
        REQUIRE(repeated.size() == original.size());
        for (size_t i = 0; i < original.size(); ++i)
        {
            CHECK(repeated[i].id == original[i].id);
            CHECK(repeated[i].filePath == original[i].filePath);
            CHECK(repeated[i].fileHash == original[i].fileHash);
        }
    }
    auto request = makeMosaicRequest(workspace);
    if (vulkanOnlyAuto)
    {
        request.config.backend = BackendPolicy::Cpu;
    }
    request.config.outW = 41;
    request.config.outH = 73;
    request.config.lRange = 255;
    request.config.topNRandom = 3;
    request.config.adaptiveWeights = true;
    request.config.overlayStrength = 0.35;
    for (bool analyze : {false, true})
    {
        request.config.analyze = analyze;
        request.config.lRange = analyze ? 20 : 255;
        std::vector<int> reference;
        std::vector<int> referenceUsage;
        std::vector<char> encoded, report;
        // 四种后端组合、小/大批次、联合预算及两种能力的独立分配回退。
        for (int profile = 0; profile < 10; ++profile)
        {
            sqlite3 *connection = nullptr;
            REQUIRE(sqlite3_open(build.dbPath.c_str(), &connection) == SQLITE_OK);
            REQUIRE(sqlite3_exec(connection, "UPDATE images SET use_count=0", nullptr, nullptr, nullptr) == SQLITE_OK);
            sqlite3_close(connection);
            MosaicEngine engine;
            request.config.useGpu = profile != 0;
            MatchingLimits limits;
            limits.maxTiles = profile == 1 ? 3 : 256;
            if (profile == 3)
            {
                limits.hostBytes = 64 * 1024;
            }
            limits.compatibleFeatures = profile != 4;
            limits.compatibleScoring = profile != 5;
            if (profile == 6)
            {
                limits.featureFault = cuda::PipelineFault::DeviceAllocation;
            }
            if (profile == 7)
            {
                limits.scoreFault = cuda::CompatibleScoreFault::LibraryAllocation;
            }
            if (profile == 8)
            {
                limits.scoreFault = cuda::CompatibleScoreFault::PinnedAllocation;
            }
            if (profile == 9)
            {
                limits.deviceBytes = 1024 * 1024;
            }
            MatchingAccess::configure(engine, limits, true, 123);
            std::vector<int> selected;
            MatchingAccess::captureSelections(engine, selected);
            REQUIRE(engine.generate(request.inputPath, request.dbPath, request.outputPath, request.config));
            CHECK(MatchingAccess::compatibleFeatureImages(engine) ==
                  ((profile == 1 || profile == 2 || profile == 5 || profile == 7 || profile == 8 || profile == 9) &&
                    cuda::isCudaAvailable() ? selected.size() : 0));
            CHECK(MatchingAccess::compatibleScoreTiles(engine) ==
                  ((profile == 1 || profile == 2 || profile == 3 || profile == 4 || profile == 6 || profile == 9) &&
                    cuda::isCudaAvailable() ? selected.size() : 0));
            CHECK(MatchingAccess::compatibleTemporaryBytes(engine) <= limits.deviceBytes);
            const auto output = bytes(u8path(request.outputPath));
            std::vector<int> usage;
            for (const auto &record : Database(build.dbPath).allRecords())
            {
                usage.push_back(record.useCount);
            }
            const auto analysis = analyze ? bytes(workspace.outputDir() / "mosaic_analysis" / "worst_report.txt")
                                         : std::vector<char>();
            if (profile == 0)
            {
                reference = selected;
                referenceUsage = usage;
                encoded = output;
                report = analysis;
            }
            else
            {
                CHECK(selected == reference);
                CHECK(usage == referenceUsage);
                CHECK(output == encoded);
                CHECK(analysis == report);
            }
        }
    }
    if (cuda::isCudaAvailable())
    {
        request.config.useGpu = true;
        for (auto fault : {cuda::CompatibleScoreFault::LibraryUpload, cuda::CompatibleScoreFault::ScoreUpload,
                           cuda::CompatibleScoreFault::Kernel, cuda::CompatibleScoreFault::Synchronize})
        {
            const auto before = Database(build.dbPath).allRecords();
            const auto output = bytes(u8path(request.outputPath));
            MosaicEngine engine;
            MatchingLimits limits;
            limits.maxTiles = 3;
            limits.scoreFault = fault;
            MatchingAccess::configure(engine, limits, true, 123);
            CHECK_THROWS_AS(engine.generate(request.inputPath, request.dbPath, request.outputPath, request.config),
                            std::runtime_error);
            const auto after = Database(build.dbPath).allRecords();
            REQUIRE(after.size() == before.size());
            for (size_t i = 0; i < before.size(); ++i)
            {
                CHECK(after[i].useCount == before[i].useCount);
            }
            CHECK(bytes(u8path(request.outputPath)) == output);
        }
    }

}
