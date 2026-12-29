#pragma once

#include "../MosaicGeneration.h"
#include "core/features/FeatureIndex.h"
#include "core/features/FeatureMatrix.h"
#include "core/library/storage/LibraryFeatureStore.h"
#include "core/mosaic/matching/MatchingBatch.h"
#include "core/features/TileFeatures.h"
#include "core/runtime/WorkerPool.h"
#include "compute/cuda/features/CompatibleFeatures.h"
#include "compute/cuda/scoring/CompatibleScoring.h"

namespace mosaicraft
{
struct MosaicEngine::Generation::BatchIndex
{
    std::shared_ptr<FeatureIndex> ann;
    LibraryIndexSession *retained = nullptr;
    size_t readerBudget = 0;
};

struct MosaicEngine::Generation::BatchLimits
{
    size_t scratch;
    size_t scalarBytes;
    size_t expansionDeviceReserve;
    bool shareWorkers;
};

// One ordered matching run. The caller owns the ANN index, CPU pools and template CUDA resources.
struct MosaicEngine::Generation::BatchWork
{
    struct TemplateWorkspaces
    {
        std::unique_ptr<cuda::FeatureWorkspace> workspace;
        std::unique_ptr<cuda::ScoreWorkspace> scoreWorkspace;
        std::unique_ptr<cuda::ScoreWorkspace> expandedScores[2];
        std::vector<int> expandedIndices;
        std::vector<double> expandedErrors;
    };

    FeatureIndex &annIndex;
    WorkerPool &featureWorkers;
    WorkerPool &queryWorkers;
    TemplateWorkspaces &gpu;
    const bool fastScore;
    decltype(&detail::gridAndMean) cpuGridAndMean;

    compute::FeatureWorkspace portableFeatures;
    compute::ScoreWorkspace portableScores;
    bool portableFeatureReady = false, portableScoreReady = false;
    cuda::CompatibleFeatureWorkspace compatible;
    cuda::CompatibleScoreWorkspace compatibleScore;
    cuda::CompatibleTimings compatibleTimings;
    std::vector<cv::Mat> compatibleImages;
    std::vector<cuda::CompatibleFeature> compatibleValues;
    bool pipeline = false;
    size_t pinnedBytes = 0;
    std::unique_ptr<LibraryFeatureStore::Reader> featureReader;

    std::vector<std::vector<float>> libGrid4x4;
    MatchingBuffers buffers;
    std::vector<float> tileVector;
    std::vector<int> idxs;
    std::vector<std::pair<double, int>> scored;
    bool hasCandidates = false;
    MatchingBuffers ahead;
    std::vector<double> fastSelectionRow;
    size_t wideHistoryRows = 0;
    FeatureMatrix<float, 192> planarLibrary{0};
    bool parallelBase = false;
    size_t identicalHits = 0;
    double identicalProbeMs = 0;

    bool preparedNext = false;
    // Destroy the pool first, including on early return: queued preparation still uses the buffers above.
    std::unique_ptr<WorkerPool> prefetchWorkers;

    BatchWork(FeatureIndex &index, WorkerPool &features, WorkerPool &queries, TemplateWorkspaces &cudaWork,
              bool fast, decltype(cpuGridAndMean) grid, const compute::Device &device)
        : annIndex(index), featureWorkers(features), queryWorkers(queries), gpu(cudaWork), fastScore(fast),
          cpuGridAndMean(grid), portableFeatures(device), portableScores(device)
    {
    }
};
} // namespace mosaicraft
