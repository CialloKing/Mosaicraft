#include "BatchWork.h"
#include "core/features/FeatureUtils.h"
#include "core/runtime/RuntimeContext.h"
#include <cmath>
#include <random>

namespace mosaicraft
{
bool MosaicEngine::Generation::selectExperimental(BatchWork &work, int local, int ti)
{
    auto &neighborhood = *neighbors;

    auto &buffers = work.buffers;
    auto &allTL = buffers.l;
    auto &allTA = buffers.a;
    auto &allTB = buffers.b;
    auto &allEdge = buffers.edge;
    auto &allGrid = buffers.grid;
    auto &allTiny = buffers.tiny;
    auto &allLBP = buffers.lbp;
    auto &tileLabW = buffers.labW;
    auto &tileGridW = buffers.gridW;
    auto &tileTinyW = buffers.tinyW;
    auto &tileEdgeW = buffers.edgeW;
    auto &tileLbpW = buffers.lbpW;

    const auto initial = selection->inspect(ti);
    int queried = N, steps = 0;
    double expansionMs = 0;
    for (const int wanted : {300, 600})
    {
        if (!engine.m_selectionOptions.expand || wanted <= N || selection->inspect(ti).radius3Candidates >= 3)
        {
            continue;
        }
        const auto expansionStart = Clock::now();
        const auto queryStart = Clock::now();
        const auto ids = work.annIndex.query(buffers.queries.data() + local * FeatureIndex::kDimension, wanted);
        work.gpu.expandedIndices.assign(wanted, -1);
        size_t added = 0;
        for (const int id : ids)
        {
            const int index = work.annIndex.idToAllRecordsIndex(id);
            if (index >= 0 && std::abs(allRecords[index].avgL - allTL[local]) <= cfg.lRange &&
                !selection->contains(index))
            {
                work.gpu.expandedIndices[added++] = index;
            }
        }
        metrics.msANNQuery += Ms(Clock::now() - queryStart).count();
        if (added)
        {
            const auto scoreStart = Clock::now();
            work.gpu.expandedErrors.resize(wanted);
            if (templateCuda)
            {
                auto &extra = *work.gpu.expandedScores[wanted == 300 ? 0 : 1];
                const bool ok =
                    work.pipeline
                        ? cuda::scoreDeviceBatch(work.gpu.workspace->deviceView(local, 1), &allTL[local], &allTA[local],
                                                 &allTB[local], &allEdge[local], work.gpu.expandedIndices.data(),
                                                 wanted, gpuLib, &tileLabW[local], &tileGridW[local], &tileTinyW[local],
                                                 &tileEdgeW[local], &tileLbpW[local], 0, work.gpu.expandedErrors.data(),
                                                 extra)
                        : cuda::scoreBatch(1, &allTL[local], &allTA[local], &allTB[local], allGrid[local].data(),
                                           allTiny[local].data(), &allEdge[local], allLBP[local].data(),
                                           work.gpu.expandedIndices.data(), wanted, gpuLib, &tileLabW[local],
                                           &tileGridW[local], &tileTinyW[local], &tileEdgeW[local], &tileLbpW[local], 0,
                                           work.gpu.expandedErrors.data(), nullptr, 32 * 1024, &extra);
                if (!ok)
                {
                    return runtime.fail("cuda_execution_failed", "CUDA expansion scoring failed");
                }
                metrics.msGPUScore += Ms(Clock::now() - scoreStart).count();
            }
            else
            {
                work.featureReader->scoreBatches(work.gpu.expandedIndices.data(), added, false,
                                                 [&](size_t j, int index, const LibraryFeatureStore::Reader::Row &row)
                { work.gpu.expandedErrors[j] = cpuBaseScore(buffers, local, allRecords[index], row, 0); });
                metrics.msCPUScore += Ms(Clock::now() - scoreStart).count();
            }
            for (size_t j = 0; j < added; ++j)
            {
                selection->add(work.gpu.expandedIndices[j], work.gpu.expandedErrors[j]);
            }
        }
        queried = wanted;
        ++steps;
        expansionMs += Ms(Clock::now() - expansionStart).count();
    }
    SelectionDiagnostic diagnostic;
    thread_local std::mt19937 rng(std::random_device{}());
    if (!engine.m_selectionOptions.spatial)
    {
        neighborhood.prepareTile(bestLibIdx, ti);
    }
    const int chosen = selection->choose(ti, cfg.topNRandom, engine.m_fixedSeed ? seededRng : rng, diagnostic);
    diagnostic.initialCandidates = initial.candidates;
    diagnostic.initialMinimum = initial.minimum;
    diagnostic.initialRadius3Candidates = initial.radius3Candidates;
    diagnostic.queried = queried;
    diagnostic.expansionSteps = steps;
    diagnostic.expansionMs = expansionMs;
    if (engine.m_selectionObserver)
    {
        (*engine.m_selectionObserver)[ti] = diagnostic;
    }
    if (chosen < 0)
    {
        ++noCandidateCount;
        return true;
    }
    bestLibIdx[ti] = chosen;
    work.hasCandidates = true;
    if (!engine.m_selectionOptions.spatial)
    {
        neighborhood.recordSelection(chosen);
    }
    return true;
}
} // namespace mosaicraft
