#pragma once

#include "MosaicEngine.h"
#include "MosaicService.h"
#include "core/library/storage/Database.h"
#include "MosaicSelection.h"
#include "core/mosaic/analysis/MosaicMetrics.h"
#include "core/preview/PreviewCandidates.h"
#include "core/preview/PreviewCache.h"
#include "MosaicPlanning.h"
#include "core/mosaic/matching/CpuTrial.h"
#include "core/mosaic/matching/MatchingScore.h"
#include "core/mosaic/matching/MatchInspection.h"
#include "core/mosaic/matching/NeighborhoodState.h"
#include "core/mosaic/matching/SelectionPolicy.h"
#include "compute/portable/PortableCompute.h"
#include "compute/cuda/CudaBackend.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace mosaicraft
{
static inline const char *scoreRevision(ScoreMode mode, bool cpu = true)
{
    return mode == ScoreMode::Compatible ? ":kernel1" : (cpu ? compute::fastScoreRevision() : ":fp32-v2");
}

// Lifetime is one generateAttempt, including a fresh state for a Vulkan fallback.
struct MosaicEngine::Generation
{
    using Clock = std::chrono::steady_clock;
    using Ms = std::chrono::duration<double, std::milli>;

    MosaicEngine &engine;
    const std::string &targetPath;
    const std::string &dbPath;
    const std::string &outputPath;
    const Config &config;
    RuntimeContext &runtime;
    const char *&vulkanFallback;
    const MosaicRequest &validated;
    Config &cfg;

    Generation(MosaicEngine &engine, const std::string &targetPath, const std::string &dbPath,
               const std::string &outputPath, const Config &config, RuntimeContext &runtime,
               const char *&vulkanFallback, const MosaicRequest &validated, Config &cfg)
        : engine(engine), targetPath(targetPath), dbPath(dbPath), outputPath(outputPath),
          config(config), runtime(runtime), vulkanFallback(vulkanFallback), validated(validated), cfg(cfg)
    {
    }

    bool run();

private:
    // Device selection and input preparation.
    bool selectDevice();
    bool prepareTarget();
    bool prepareBackends(Database &db);
    bool planOutput();
    void identifyScorer(bool cpu) const;
    void releaseGpuLib();
    bool canceled() const;
    std::string scoreKey(const MatchingBackends &active) const;
    std::string tileFeatureKey(FeatureBackend backend) const;

    // Selection and reuse share the same ranking policy, RNG and diagnostics.
    bool match(Database &db);
    bool matchBatches(Database &db);
    struct BatchIndex;
    struct BatchLimits;
    struct BatchWork;
    bool prepareBatchIndex(Database &db, BatchIndex &index);
    bool prepareBatchDevices(Database &db, const BatchIndex &index, const BatchLimits &budget, BatchWork &work);
    static void transposeGrid(const float *in, float *out);
    bool prepareBatch(BatchWork &work, int first, int count, MatchingBuffers &buffers);
    void startPrefetch(BatchWork &work, int next, int nextCount);
    bool selectExperimental(BatchWork &work, int local, int ti);
    bool scoreTemplateBatch(BatchWork &work, int first, int count, int nextCount, size_t scoreOffset);
    bool scoreGenericBatch(BatchWork &work, int first, int count, int nextCount, size_t scoreOffset);
    void reportMatching(int completed);
    bool publishPreview(Database &db);
    bool writeResult(Database &db);
    void runAnalysis(Database &db, const std::string &analysisOutputPath);

    // Keep the per-candidate operations visible to all scoring translation units.
    void rememberMatchScore(size_t offset, int index, double score)
    {
        if (newScores)
        {
            newScores->values[offset] = score;
        }
        else if (eagerRecommendations)
        {
            recommendationRow.push_back({allRecords[index].id, score});
        }
    }

    void saveRecommendations(int tile)
    {
        if (eagerRecommendations)
        {
            const auto start = Clock::now();
            detail::rankPreviewCandidates(recommendationRow, MosaicSelection::recommendationLimit);
            auto &row = engine.m_preview->recommendations[tile];
            for (size_t i = 0; i < recommendationRow.size(); ++i)
            {
                row[i] = recommendationRow[i].imageId;
            }
            recommendationRow.clear();
            recommendationSortMs += Ms(Clock::now() - start).count();
        }
    }

    double automaticScore(double score, int index, const std::optional<RowHistory> &history) const
    {
        if (history)
        {
            return history->combine(static_cast<float>(score), allRecords[index].useCount, cfg.usePenalty);
        }
        if (previewUsePenalty > 0)
        {
            return score + allRecords[index].useCount * previewUsePenalty;
        }
        return score;
    }

    void rememberDecision(int position, int index, int rank, int topN)
    {
        if (engine.m_preview && !engine.m_preview->decisions.empty())
        {
            double neighbor = 0;
            neighbors->applyPenalty(neighbor, index);
            engine.m_preview->decisions[position] = {static_cast<uint16_t>(rank + 1), static_cast<uint16_t>(topN),
                                                     static_cast<float>(neighbor)};
        }
    }

    template<class Backend>
    static const char *backendName(Backend value)
    {
        switch (static_cast<int>(value))
        {
        case 1: return "template_cuda";
        case 2: return "compatible_cuda";
        case 3: return "vulkan";
        case 4: return "metal";
        default: return "cpu";
        }
    }

    template<class Grid>
    static void downsampleGrid(const Grid &g8, std::vector<float> &g4)
    {
        g4.resize(48);
        for (int r = 0; r < 4; ++r)
        {
            for (int c = 0; c < 4; ++c)
            {
                for (int ch = 0; ch < 3; ++ch)
                {
                    float sum = 0;
                    for (int dr = 0; dr < 2; ++dr)
                    {
                        for (int dc = 0; dc < 2; ++dc)
                        {
                            sum += g8[((r * 2 + dr) * 8 + (c * 2 + dc)) * 3 + ch];
                        }
                    }
                    g4[(r * 4 + c) * 3 + ch] = sum / 4.0f;
                }
            }
        }
    }

    // Per-request device and target identity.
    double scoreUsePenalty = 0, previewUsePenalty = 0;
    Clock::time_point tStart{};
    bool autoVulkan = false, portableRequested = false, cudaEnabled = false;
    compute::Device portableDevice{};
    cuda::CudaAvailability preflight{};
    detail::MosaicMetrics metrics{};
    std::string actualDevice{};
    ImageRead task{};
    TargetImage target{};
    uint64_t targetVersion = 0, libraryVersion = 0;
    std::string preparedKey{}, targetHash{};
    int tilesX = 0, tilesY = 0, totalTiles = 0;
    bool includeUseCounts = false;
    std::vector<ImageRecord> allRecords{};
    int dbCount = 0, featW = 0, featH = 0, featPixels = 0, featBytes = 0;

    // Matching and encoding plans.
    cuda::GpuLibrary gpuLib{};
    MatchingLimits limits{};
    MatchingBackends backends{};
    bool templateCuda = false, compatibleFeatures = false;
    detail::OutputPlan outputPlan{};
    Config outputConfig{};
    int outTileW = 0, outTileH = 0;

    // Preview results are published only once the whole selection succeeds.
    static constexpr const char *cacheLayout = "preview1:";
    PreviewCachePolicy previewCache{};
    PreviewCacheMiss scoreMiss{}, featureMiss{}, candidateMiss{}, distanceMiss{};
    double featureVersionMs = 0, featureVerifyMs = 0;
    int workspaceDrops = 0;
    bool cacheDistances = false;
    std::optional<std::string> sourceVersion{};
    std::string scoreKeyPrefix{}, distanceKey{};
    std::shared_ptr<const PreviewScores> reusedScores{};
    std::shared_ptr<PreviewScores> newScores{};
    std::unique_ptr<PreviewCacheRows<PreviewTileFeatures>> newTileFeatures;
    std::unique_ptr<PreviewCacheRows<int>> newCandidates;
    std::unique_ptr<PreviewCacheRows<std::array<float, 5>>> newDistances;
    const PreviewCacheRows<std::array<float, 5>> *reusedDistances = nullptr;
    std::string featureKey, candidateKey;
    bool reuseTileFeatures = false, reuseCandidates = false, publishScores = false, publishDistances = false;
    double recommendationSortMs = 0;
    bool eagerRecommendations = false;
    std::vector<PreviewCandidate> recommendationRow{};

    // Selection state outlives individual score batches.
    SelectionAnalysis diagnostics{};
    int N = 0;
    std::atomic<int> matched{0};
    int loadFail = 0;
    int cntGrid = 0, cntMissGrid = 0;
    int cntTiny = 0, cntMissTiny = 0;
    int cntEdge = 0, cntMissEdge = 0;
    int cntLBP  = 0, cntMissLBP  = 0;
    detail::CpuTrial trialOptions{};
    NeighborCounters neighborCounters{};
    bool largeFastCpuImage = false;
    std::optional<detail::NeighborhoodState> neighbors;
    MatchWeights defaultWeights{};
    std::vector<int> bestLibIdx{};
    std::unique_ptr<detail::SelectionPolicy> selection;
    size_t selectionBytes = 0, planarLibraryBytes = 0, hostBudget = 0, batchRows = 0;
    int noCandidateCount = 0;
    int grid4Top1 = 0, grid8Top1 = 0, top1Differ = 0;
    int adaptiveSmoothCount = 0, adaptiveEdgeCount = 0, adaptiveTextureCount = 0, adaptiveNormalCount = 0;
    std::vector<double> edgeDistribution, entropyDistribution;
    std::mt19937 seededRng{};
    int rankLimit = 0;
    bool pruneGrid = false;
    std::optional<detail::RankBound> rank;
    detail::RankBound *bound = nullptr;
    Clock::time_point matchingStart{}, lastPreviewProgress{};
};
} // namespace mosaicraft
