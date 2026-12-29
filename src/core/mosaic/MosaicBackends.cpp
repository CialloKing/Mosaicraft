#include "MosaicGeneration.h"
#include "core/features/FeatureIndex.h"
#include "core/features/FeatureUtils.h"
#include "core/library/storage/LibraryFeatureStore.h"
#include "core/runtime/RuntimeContext.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "compute/cuda/TemplateFeatureSizes.h"

#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <numeric>
#include <sstream>
#include <string_view>

namespace mosaicraft
{
void MosaicEngine::Generation::identifyScorer(bool cpu) const
{
    const char *family = portableRequested ? "portable-v1" : cudaEnabled ? "cuda-v6" : "cpu-v6";
    runtime.computeIdentity(actualDevice, scoreModeName(cfg.scoreMode), std::string(family) +
        (cfg.scoreMode == ScoreMode::Fast ? scoreRevision(cfg.scoreMode, cpu) : ""));
}

bool MosaicEngine::Generation::selectDevice()
{
    // 预览缓存保留纯匹配分，自动选图时再叠加历史惩罚。
    scoreUsePenalty = engine.m_selectionOptions.enabled() || engine.m_preview ? 0.0 : cfg.usePenalty;
    previewUsePenalty = engine.m_preview ? cfg.usePenalty : 0.0;

    tStart = Clock::now();

    const bool useGpu = !vulkanFallback && cfg.useGpu && cfg.backend != BackendPolicy::Cpu && cfg.device != "cpu" && !engine.m_renderSelection;
    autoVulkan = useGpu && compute::automaticVulkan(cfg.backend, cfg.device);

    if (useGpu && (autoVulkan || cfg.backend == BackendPolicy::Vulkan || cfg.backend == BackendPolicy::Metal || cfg.device != "auto"))
    {
        try
        {
            portableDevice = compute::select(cfg.backend, cfg.device);
            portableRequested = portableDevice.backend == BackendPolicy::Vulkan || portableDevice.backend == BackendPolicy::Metal;
        }
        catch (const std::exception &error)
        {
            return runtime.fail("gpu_required", error.what(), "device");
        }
    }
    preflight = useGpu && !autoVulkan && !portableRequested ? cuda::queryCudaAvailability() : cuda::CudaAvailability{};
    cudaEnabled = useGpu && preflight.available;
    if (cfg.backend == BackendPolicy::Cuda && !cudaEnabled && !engine.m_renderSelection)
    {
        return runtime.fail("cuda_required", "CUDA was explicitly requested but is unavailable: " + preflight.reason,
                            "backend");
    }
    if (cudaEnabled)
    {
        runtime.gpuDevice(preflight.pciBus);
    }
    const double preflightMs = Ms(Clock::now() - tStart).count();
    // 跨阶段统计集中持有，算子线程继续使用原子计数。

    actualDevice = portableRequested ? portableDevice.id
        : cudaEnabled ? "cuda:" + std::to_string(preflight.device) : "cpu";

    identifyScorer(!cudaEnabled && !portableRequested);
    std::cout << "Compute device: " << actualDevice << "; score mode: " << scoreModeName(cfg.scoreMode) << std::endl;
    if (useGpu && !cudaEnabled && !portableRequested)
    {
        const auto &reason = autoVulkan ? portableDevice.reason : preflight.reason;
        runtime.emit("warning", autoVulkan ? "vulkan_unavailable" : "cuda_unavailable", reason);
        runtime.backends("cpu", "cpu", reason);
        std::cout << "  " << (autoVulkan ? "Vulkan" : "CUDA")
                  << " unavailable; using CPU before computation: " << reason << std::endl;
    }
    if (cfg.benchmark && useGpu)
    {
        std::cout << "  GPU preflight: " << preflightMs << " ms" << std::endl;
    }
    cfg.print();

    if (canceled())
    {
        return runtime.fail("preview_canceled", "preview canceled");
    }
    return true;
}

std::string MosaicEngine::Generation::scoreKey(const MatchingBackends &active) const
{
    return scoreKeyPrefix + ':' + backendName(active.features) + ':' + backendName(active.scoring) + ':' + actualDevice + ':' +
           scoreModeName(cfg.scoreMode) + scoreRevision(cfg.scoreMode, active.scoring == ScoreBackend::Cpu);
}

std::string MosaicEngine::Generation::tileFeatureKey(FeatureBackend backend) const
{
    return cacheLayout + preparedKey + ':' + std::to_string(cfg.tileW) + ':' + std::to_string(cfg.tileH) + ':' +
        std::to_string(featW) + ':' + std::to_string(featH) + ':' + backendName(backend) + ':' + actualDevice + ":kernel1";
}

void MosaicEngine::Generation::releaseGpuLib()
{
    if (gpuLib.count > 0) cuda::freeLibrary(gpuLib);
}

bool MosaicEngine::Generation::prepareBackends(Database &db)
{
    limits = engine.m_limits ? *engine.m_limits : hostMatchingLimits();

    if (cudaEnabled)
    {
        backends.features = cuda::hasTemplateFeatures(featW, featH)
            ? FeatureBackend::TemplateCuda : FeatureBackend::CompatibleCuda;
        backends.scoring = backends.features == FeatureBackend::TemplateCuda
            ? ScoreBackend::TemplateCuda : (limits.compatibleScoring ? ScoreBackend::CompatibleCuda : ScoreBackend::Cpu);
        if (backends.features == FeatureBackend::CompatibleCuda && !limits.compatibleFeatures)
        {
            backends.features = FeatureBackend::Cpu;
        }
    }
    if (portableRequested)
    {
        backends.features = portableDevice.backend == BackendPolicy::Vulkan ? FeatureBackend::Vulkan : FeatureBackend::Metal;
        backends.scoring = cfg.scoreMode == ScoreMode::Fast
            ? (portableDevice.backend == BackendPolicy::Vulkan ? ScoreBackend::Vulkan : ScoreBackend::Metal) : ScoreBackend::Cpu;
    }
    templateCuda = backends.scoring == ScoreBackend::TemplateCuda;
    compatibleFeatures = backends.features == FeatureBackend::CompatibleCuda;

#ifdef _WIN32
    const bool tunedPreview = engine.m_previewWorkspace && !cudaEnabled && !portableRequested &&
        cfg.scoreMode == ScoreMode::Fast && !cfg.analyze && !cfg.adaptiveWeights && featW == 180 && featH == 320;
#else
    const bool tunedPreview = false;
#endif
    // 缓存按实际对象大小占用空间，各后端共用进程级的驻留上限。
    previewCache = engine.m_previewWorkspace
        ? PreviewCachePolicy::forTask(limits.hostBytes + limits.featureBytes, true) : PreviewCachePolicy{};

    const auto *distanceTrial = std::getenv("MOSAICRAFT_BENCH_PREVIEW_DISTANCES");
    cacheDistances = tunedPreview && distanceTrial && std::string_view(distanceTrial) == "1" &&
                                !engine.m_selectionOptions.enabled() && previewCache.tier != PreviewCachePolicy::Tier::Disabled;

    if (engine.m_previewWorkspace)
    {
        {
            BenchmarkTimer timer(cfg.benchmark, featureVersionMs);
            sourceVersion = db.featureKey();
        }
        if (sourceVersion)
        {
            auto scoring = cfg;
            scoring.topNRandom = 0;
            scoring.neighborWindow = 0;
            scoring.neighborPenalty = 0;
            scoring.analyze = false;
            scoreKeyPrefix = cacheLayout + preparedKey + ':' + db.path() + ':' + std::to_string(libraryVersion) + ':' +
                *sourceVersion + ':' + matchingKey(scoring);
            if (cacheDistances)
            {
                scoring.labWeight = scoring.gridWeight = scoring.tinyWeight = scoring.edgeWeight = scoring.lbpWeight = 0;
                distanceKey = tileFeatureKey(backends.features) + ':' + db.path() + ':' + std::to_string(libraryVersion) +
                    ':' + *sourceVersion + ':' + matchingKey(scoring) + ':' + scoreRevision(cfg.scoreMode);
            }
            if (previewCache.tier != PreviewCachePolicy::Tier::Disabled && !cfg.analyze &&
                engine.m_previewWorkspace->scoreKey == scoreKey(backends))
            {
                reusedScores = engine.m_previewWorkspace->scores;
            }
        }
        if (!reusedScores)
        {
            workspaceDrops += bool(engine.m_previewWorkspace->scores);
            engine.m_previewWorkspace->scores.reset();
            engine.m_previewWorkspace->scoreKey.clear();
        }
        if (!sourceVersion)
        {
            scoreMiss = PreviewCacheMiss::SourceVersion;
            distanceMiss = scoreMiss;
        }
        if (distanceKey.empty() || engine.m_previewWorkspace->distanceKey != distanceKey)
        {
            workspaceDrops += bool(engine.m_previewWorkspace->distances);
            engine.m_previewWorkspace->distances.reset();
            engine.m_previewWorkspace->distanceKey.clear();
        }
        if (previewCache.tier == PreviewCachePolicy::Tier::Disabled)
        {
            workspaceDrops += bool(engine.m_previewWorkspace->tileFeatures) + bool(engine.m_previewWorkspace->candidates);
            engine.m_previewWorkspace->tileFeatures.reset();
            engine.m_previewWorkspace->tileFeatureKey.clear();
            engine.m_previewWorkspace->candidates.reset();
            engine.m_previewWorkspace->candidateKey.clear();
        }
    }
    if (templateCuda)
    {
        std::cout << "Feature backend: template CUDA; scoring: CUDA." << std::endl;
    }
    if (templateCuda && cudaEnabled && !reusedScores)
    {
        std::vector<double>  h_lab(dbCount * 3);
        std::vector<float>   h_grid(dbCount * 192);
        std::vector<uint8_t> h_tiny(dbCount * 256);
        std::vector<double>  h_edge(dbCount);
        std::vector<float>   h_lbp(dbCount * 256);
        std::vector<int>     h_use(dbCount);

        // 将 DB 记录的 lab/grid 数据拷贝到连续缓冲区，减少 GPU 上传时的 I/O 碎片
        for (int i = 0; i < dbCount; ++i)
        {
            const auto& rec = allRecords[i];
            h_lab[i*3+0] = rec.avgL; h_lab[i*3+1] = rec.avgA; h_lab[i*3+2] = rec.avgB;
            if (rec.gridLab.size() == 192)
                std::memcpy(&h_grid[i*192], rec.gridLab.data(), 192*sizeof(float));
            h_edge[i] = rec.edgeDensity;
            h_use[i] = rec.useCount;
        }

        std::vector<int> needed(dbCount);
        std::iota(needed.begin(), needed.end(), 0);
        std::vector<uint8_t> tinyValid, lbpValid;
        const auto packStart = Clock::now();
        const bool cacheLoaded = LibraryFeatureStore::load(db, allRecords, needed, h_tiny, h_lbp, tinyValid, lbpValid,
                                                   cfg.benchmark ? &metrics.libraryReadStats : nullptr);
        if (cfg.benchmark)
        {
            runtime.metric("libraryReadTextureMs", Ms(Clock::now() - packStart).count());
        }
        if (!cacheLoaded)
        {
            return runtime.fail("library_incompatible", db.error(), "dbPath", db.path());
        }
        if (cuda::uploadLibrary(gpuLib, h_lab.data(), h_grid.data(), h_tiny.data(), h_edge.data(), h_lbp.data(),
                                h_use.data(), dbCount, cfg.benchmark ? &metrics.libraryTimings : nullptr, tinyValid.data(),
                                lbpValid.data()))
        {
            std::cout << "GPU library: " << dbCount << " images ("
                      << (dbCount * (192*4+256+256*4) / 1024) << " KB)" << std::endl;
        }
        else
        {
            {
                std::ostringstream detail;
                detail << "GPU library upload failed.";
                runtime.fail("cuda_execution_failed", detail.str(), "");
            }
            releaseGpuLib();
            return false;
        }
    }
    return true;
}
} // namespace mosaicraft
