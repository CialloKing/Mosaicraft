#include "BatchWork.h"
#include "core/features/FeatureExtractor.h"
#include "core/features/FeatureUtils.h"
#include "core/mosaic/matching/IdenticalTiles.h"
#include "core/mosaic/matching/MosaicCudaTarget.h"
#include "core/preview/PreviewEvaluation.h"
#include "core/runtime/RuntimeContext.h"
#include "compute/cuda/TemplateFeatureSizes.h"
#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <sstream>

namespace mosaicraft
{
bool MosaicEngine::Generation::prepareBatch(BatchWork &work, int first, int count, MatchingBuffers &buffers)
{
    if (canceled())
    {
        return runtime.fail("preview_canceled", "preview canceled");
    }
    buffers.resize(count, featBytes, N, templateCuda, cfg.analyze, work.pipeline, work.fastScore);
    if (work.fastScore && (work.parallelBase || backends.scoring != ScoreBackend::Cpu))
    {
        buffers.fastScores.resize(size_t(count) * N);
    }
    else if (backends.scoring == ScoreBackend::CompatibleCuda || work.portableScoreReady || work.parallelBase)
    {
        buffers.scores.resize(size_t(count) * N);
    }
    auto &allTL = buffers.l;
    auto &allTA = buffers.a;
    auto &allTB = buffers.b;
    auto &allEdge = buffers.edge;
    auto &allGrid = buffers.grid;
    auto &allTiny = buffers.tiny;
    auto &allLBP = buffers.lbp;
    auto &allIndices = buffers.indices;
    auto &allScores = buffers.scores;
    auto &tileLabW = buffers.labW;
    auto &tileGridW = buffers.gridW;
    auto &tileTinyW = buffers.tinyW;
    auto &tileEdgeW = buffers.edgeW;
    auto &tileLbpW = buffers.lbpW;
    auto &tileGrid4x4 = buffers.grid4;
    const auto featureStart = Clock::now();
    std::vector<int> owners;
    if (trialOptions.reuseTiles && !target.resident().empty())
    {
        work.identicalHits +=
            detail::identicalTileOwners(target.resident(), {cfg.tileW, cfg.tileH}, tilesX, first, count, owners);
        if (cfg.benchmark)
        {
            work.identicalProbeMs += Ms(Clock::now() - featureStart).count();
        }
    }
    if (reuseTileFeatures)
    {
        for (int local = 0; local < count; ++local)
        {
            const auto &row = engine.m_previewWorkspace->tileFeatures->data[first + local];
            allTL[local] = row.l;
            allTA[local] = row.a;
            allTB[local] = row.b;
            allEdge[local] = row.edge;
            std::copy(row.grid.begin(), row.grid.end(), allGrid[local].begin());
            std::copy(row.tiny.begin(), row.tiny.end(), allTiny[local].begin());
            std::copy(row.lbp.begin(), row.lbp.end(), allLBP[local].begin());
        }
    }
    else if (templateCuda)
    {
        // CUDA 沿用原有 256 张提取粒度；外层较大批次仍统一查询、评分和顺序选图。
        // 复用输入暂存，避免放大 kernel/暂存容量导致吞吐回退。
        if (work.pipeline)
        {
            work.gpu.workspace->beginBatch(count, first);
        }
        for (int piece = 0; piece < count;)
        {
            if (canceled())
            {
                return runtime.fail("preview_canceled", "preview canceled");
            }
            const int limit = std::min(256, count - piece);
            const int pieceCount = work.pipeline ? work.gpu.workspace->pieceSize(first + piece, limit) : limit;
            auto *input = work.pipeline ? work.gpu.workspace->pipelineInput() : buffers.images.data();
            if (!work.pipeline || work.gpu.workspace->needsHostPixels())
            {
                work.featureWorkers.run(pieceCount, [&](size_t local)
                {
                    const int ti = first + piece + static_cast<int>(local);
                    cv::Mat roi = target.readTile(ti, {tilesX, tilesY}, task);
                    cv::Mat resized(featH, featW, CV_8UC3, input + local * featBytes);
                    cv::resize(roi, resized, cv::Size(featW, featH), 0, 0, cv::INTER_LINEAR);
                });
            }
            if (work.pipeline)
            {
                work.gpu.workspace->extract(piece, pieceCount, buffers.lab.data() + piece * 3, allGrid[piece].data(),
                                            allTiny[piece].data(), allEdge.data() + piece, allLBP[piece].data(),
                                            cfg.benchmark ? &metrics.featureTimings : nullptr);
            }
            else if (cuda::extractFeaturesRaw(input, pieceCount, featW, featH, buffers.lab.data() + piece * 3,
                                              allGrid[piece].data(), allTiny[piece].data(), allEdge.data() + piece,
                                              allLBP[piece].data(), work.gpu.workspace.get(),
                                              cfg.benchmark ? &metrics.featureTimings : nullptr) < 0)
            {
                {
                    std::ostringstream detail;
                    detail << "GPU feature extraction failed.";
                    runtime.fail("cuda_execution_failed", detail.str());
                }
                return false;
            }
            piece += pieceCount;
        }
        for (int local = 0; local < count; ++local)
        {
            allTL[local] = buffers.lab[local * 3];
            allTA[local] = buffers.lab[local * 3 + 1];
            allTB[local] = buffers.lab[local * 3 + 2];
        }
    }
    else if (compatibleFeatures || work.portableFeatureReady)
    {
        work.compatibleImages.resize(count);
        work.featureWorkers.run(count, [&](size_t local)
        {
            const int ti = first + static_cast<int>(local);
            const auto roi = target.readTile(ti, {tilesX, tilesY}, task);
            cv::resize(roi, work.compatibleImages[local], cv::Size(featW, featH), 0, 0, cv::INTER_LINEAR);
        });
        if (work.portableFeatureReady)
        {
            work.portableFeatures.extract(work.compatibleImages, work.compatibleValues, work.featureWorkers);
        }
        else
        {
            work.compatible.extract(work.compatibleImages, work.compatibleValues, work.featureWorkers, {},
                                    &work.compatibleTimings, first);
        }
        engine.m_compatibleFeatureImages += count;
        for (int local = 0; local < count; ++local)
        {
            const auto &feature = work.compatibleValues[local];
            allTL[local] = feature.lab[0];
            allTA[local] = feature.lab[1];
            allTB[local] = feature.lab[2];
            allEdge[local] = feature.edge;
            std::copy(feature.grid.begin(), feature.grid.end(), allGrid[local].data());
            std::copy(feature.tiny.begin(), feature.tiny.end(), allTiny[local].data());
            std::copy(feature.lbp.begin(), feature.lbp.end(), allLBP[local].data());
        }
    }
    else
    {
        work.featureWorkers.runChunks(count, trialOptions.featureGrain, [&](size_t local)
        {
            if (!owners.empty() && owners[local] != static_cast<int>(local))
            {
                return;
            }
            using Ns = std::chrono::nanoseconds;
            const int ti = first + static_cast<int>(local);
            cv::Mat roi = target.readTile(ti, {tilesX, tilesY}, task);
            const bool trial = MOSAICRAFT_TRIAL_CPU_TILES && work.fastScore;
            // 线程随本次任务收束；复用暂存但不缓存任何目标像素的计算结果。
            thread_local cv::Mat nativeScratch, labScratch, grayScratch, edgeScratch;
            cv::Mat nativeLocal, labLocal, grayLocal;
            auto &roiNative = trial ? nativeScratch : nativeLocal;
            auto t0 = cfg.benchmark ? Clock::now() : Clock::time_point{};
            cv::resize(roi, roiNative, cv::Size(featW, featH), 0, 0, cv::INTER_LINEAR);
            auto t1 = cfg.benchmark ? Clock::now() : Clock::time_point{};
            if (cfg.benchmark)
            {
                metrics.opResizeNs += std::chrono::duration_cast<Ns>(t1 - t0).count();
            }
            auto &lab = trial ? labScratch : labLocal;
            cv::cvtColor(roiNative, lab, cv::COLOR_BGR2Lab);
            // 快速路径把整图均值与 Grid 合算，因此应在颜色转换结束处切分计时。
            auto t2 = cfg.benchmark ? Clock::now() : Clock::time_point{};
            if (cfg.benchmark)
            {
                metrics.opLabNs += std::chrono::duration_cast<Ns>(t2 - t1).count();
            }
            cv::Scalar m = trial ? work.cpuGridAndMean(lab, allGrid[local].data()) : cv::mean(lab);
            allTL[local] = m[0];
            allTA[local] = m[1];
            allTB[local] = m[2];
            if (!trial)
            {
                allGrid[local] = computeGrid8x8FromLab(lab);
            }
            auto t3 = cfg.benchmark ? Clock::now() : Clock::time_point{};
            if (cfg.benchmark)
            {
                metrics.opGridNs += std::chrono::duration_cast<Ns>(t3 - t2).count();
            }
            auto &gray = trial ? grayScratch : grayLocal;
            cv::cvtColor(roiNative, gray, cv::COLOR_BGR2GRAY);
            if (trial)
            {
                cv::Mat tiny(16, 16, CV_8UC1, allTiny[local].data());
                cv::resize(gray, tiny, tiny.size(), 0, 0, cv::INTER_AREA);
            }
            else
            {
                allTiny[local] = computeTinyImageFromGray(gray);
            }
            auto t4 = cfg.benchmark ? Clock::now() : Clock::time_point{};
            if (cfg.benchmark)
            {
                metrics.opTinyNs += std::chrono::duration_cast<Ns>(t4 - t3).count();
            }
            if (trial)
            {
                cv::Canny(gray, edgeScratch, 60, 120);
                allEdge[local] = static_cast<double>(cv::countNonZero(edgeScratch)) / gray.total();
            }
            else
            {
                allEdge[local] = computeEdgeDensityFromGray(gray);
            }
            auto t5 = cfg.benchmark ? Clock::now() : Clock::time_point{};
            if (cfg.benchmark)
            {
                metrics.opEdgeNs += std::chrono::duration_cast<Ns>(t5 - t4).count();
            }
            if (trial)
            {
                detail::lbpInto(gray, allLBP[local].data(), MOSAICRAFT_TRIAL_LBP_SIMD);
            }
            else
            {
                allLBP[local] = computeLBPHistogramFromGray(gray);
            }
            auto t6 = cfg.benchmark ? Clock::now() : Clock::time_point{};
            if (cfg.benchmark)
            {
                metrics.opLbpNs += std::chrono::duration_cast<Ns>(t6 - t5).count();
            }
        });
    }
    for (size_t i = 0; i < owners.size(); ++i)
    {
        const size_t from = owners[i];
        if (from != i)
        {
            allTL[i] = allTL[from];
            allTA[i] = allTA[from];
            allTB[i] = allTB[from];
            allEdge[i] = allEdge[from];
            std::copy_n(allGrid[from].data(), 192, allGrid[i].data());
            std::copy_n(allTiny[from].data(), 256, allTiny[i].data());
            std::copy_n(allLBP[from].data(), 256, allLBP[i].data());
        }
    }
    if (trialOptions.planar)
    {
        buffers.planar.resize(count);
        for (int local = 0; local < count; ++local)
        {
            transposeGrid(allGrid[local].data(), buffers.planar[local].data());
        }
    }
    if (newTileFeatures)
    {
        for (int local = 0; local < count; ++local)
        {
            auto &row = newTileFeatures->data[first + local];
            row.l = allTL[local];
            row.a = allTA[local];
            row.b = allTB[local];
            row.edge = allEdge[local];
            std::copy(allGrid[local].begin(), allGrid[local].end(), row.grid.begin());
            std::copy(allTiny[local].begin(), allTiny[local].end(), row.tiny.begin());
            std::copy(allLBP[local].begin(), allLBP[local].end(), row.lbp.begin());
        }
    }
    metrics.msFeat += Ms(Clock::now() - featureStart).count();
    if (canceled())
    {
        return runtime.fail("preview_canceled", "preview canceled");
    }
    const auto queryStart = Clock::now();
    const size_t candidateOffset = static_cast<size_t>(first) * N;
    const size_t candidateCount = static_cast<size_t>(count) * N;
    if (reuseCandidates)
    {
        std::copy_n(engine.m_previewWorkspace->candidates->data.begin() + candidateOffset, candidateCount,
                    allIndices.begin());
    }
    else
    {
        for (int local = 0; local < count; ++local)
        {
            auto *row = buffers.queries.data() + static_cast<size_t>(local) * FeatureIndex::kDimension;
            if (MOSAICRAFT_TRIAL_ANN_ROWS)
            {
                writeTileVector(allTL[local], allTA[local], allTB[local], allGrid[local], allEdge[local], row);
            }
            else
            {
                buildTileVector(allTL[local], allTA[local], allTB[local], allGrid[local], allTiny[local],
                                allEdge[local], allLBP[local], work.tileVector);
                std::copy(work.tileVector.begin(), work.tileVector.end(), row);
            }
        }
        work.annIndex.queryBatch(buffers.queries, N, allIndices, work.queryWorkers, MOSAICRAFT_TRIAL_ANN_ROWS, owners);
        if (newCandidates)
        {
            // 亮度阈值会变，缓存必须在原地过滤之前保存。
            std::copy_n(allIndices.begin(), candidateCount, newCandidates->data.begin() + candidateOffset);
        }
    }
    for (int local = 0; local < count; ++local)
    {
        for (int j = 0; j < N; ++j)
        {
            auto &index = allIndices[static_cast<size_t>(local) * N + j];
            filterCandidateLightness(index, allRecords, allTL[local], cfg.lRange);
            work.hasCandidates = work.hasCandidates || index >= 0;
        }
    }
    metrics.msANNQuery += Ms(Clock::now() - queryStart).count();
    std::fill(tileLabW.begin(), tileLabW.end(), defaultWeights[0]);
    std::fill(tileGridW.begin(), tileGridW.end(), defaultWeights[1]);
    std::fill(tileTinyW.begin(), tileTinyW.end(), defaultWeights[2]);
    std::fill(tileEdgeW.begin(), tileEdgeW.end(), defaultWeights[3]);
    std::fill(tileLbpW.begin(), tileLbpW.end(), defaultWeights[4]);
    if (cfg.adaptiveWeights)
    {
        for (int ti = 0; ti < count; ++ti)
        {
            const auto category = classifyTile(allEdge[ti], allGrid[ti], allLBP[ti]);
            const auto weights = adaptiveTileWeights(category, defaultWeights);
            tileLabW[ti] = weights[0];
            tileGridW[ti] = weights[1];
            tileTinyW[ti] = weights[2];
            tileEdgeW[ti] = weights[3];
            tileLbpW[ti] = weights[4];
            adaptiveSmoothCount += category == TileClass::Smooth;
            adaptiveEdgeCount += category == TileClass::Edge;
            adaptiveTextureCount += category == TileClass::Texture;
            adaptiveNormalCount += category == TileClass::Normal;
        }
    }

    if (templateCuda && cfg.adaptiveWeights)
    {
        for (int local = 0; local < count; ++local)
        {
            edgeDistribution.push_back(allEdge[local]);
            double entropy = 0;
            for (int k = 0; k < 256; ++k)
            {
                float value = allLBP[local][k];
                if (value > 0.0f)
                {
                    entropy -= value * std::log2(value);
                }
            }
            entropyDistribution.push_back(entropy);
        }
    }
    return true;
}
} // namespace mosaicraft
