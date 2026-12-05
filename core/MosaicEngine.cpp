#include "MosaicEngine.h"
#include "compute/PortableCompute.h"
#include "AnalysisReport.h"
#include "BenchmarkTimer.h"
#include "CpuTrial.h"
#include "BrightnessAdjustment.h"
#include "Database.h"
#include "FeatureExtractor.h"
#include "FeatureIndex.h"
#include "FeatureMatrix.h"
#include "LibraryFeatureStore.h"
#include "FeatureUtils.h"
#include "TileFeatures.h"
#include "IdenticalTiles.h"
#include "MatchInspection.h"
#include "MatchingScore.h"
#include "MosaicCudaTarget.h"
#include "MosaicMetrics.h"
#include "MosaicOutput.h"
#include "MosaicPlanning.h"
#include "MosaicSelection.h"
#include "NeighborhoodState.h"
#include "ProjectService.h"
#include "RequestValidation.h"
#include "RuntimeContext.h"
#include "UnicodeIO.h"
#include "compute/CompatibleFeatures.h"
#include "compute/CompatibleScoring.h"
#include "compute/CudaBackend.h"
#include "compute/TemplateFeatureSizes.h"
#include "third_party/picosha2/picosha2.h"
#include <locale>
#include <numeric>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <charconv>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <mutex>
#include <random>
#include <iostream>

#ifdef _WIN32
#include <windows.h>
#endif
#include <string>
#include <vector>
#include <sstream>
#include <string_view>
#include <thread>

namespace mosaicraft
{

// ============================================================
// 在选图后的输出阶段微调 LAB L 通道，减少重复图片的视觉重复感。
// ============================================================
static void adjustColor(cv::Mat& img, double strength)
{
    // 输出线程各自持有生成器，避免共享随机数状态产生数据竞争。
    thread_local std::mt19937 rng(std::random_device{}());
    detail::adjustBrightness(img, strength, rng);
}

namespace
{
std::string targetUsageHash(const cv::Mat &image)
{
    picosha2::hash256_one_by_one hash;
    const auto dimensions = std::to_string(image.cols) + 'x' + std::to_string(image.rows) + '\n';
    hash.process(dimensions.begin(), dimensions.end());
    const auto rowBytes = static_cast<size_t>(image.cols) * image.elemSize();
    for (int y = 0; y < image.rows; ++y)
    {
        const auto *row = image.ptr<uint8_t>(y);
        hash.process(row, row + rowBytes);
    }
    hash.finish();
    return "pixels-v2:" + picosha2::get_hash_hex_string(hash);
}

SelectionAnalysis analyzeEditedTiles(const cv::Mat &target, const MosaicEngine::Config &cfg,
                                     cv::Size featureSize, int columns, Database &db,
                                     const std::vector<ImageRecord> &records, const std::vector<int> &indices,
                                     RuntimeContext &runtime)
{
    SelectionAnalysis result;
    LibraryFeatureStore::Reader reader(db, records, 64ULL * 1024 * 1024, &runtime);
    WorkerPool workers(cfg.threads > 0 ? static_cast<unsigned>(cfg.threads) : 0);
    const auto sum = cfg.labWeight + cfg.gridWeight + cfg.tinyWeight + cfg.edgeWeight + cfg.lbpWeight;
    const MatchWeights defaults{cfg.labWeight / sum, cfg.gridWeight / sum, cfg.tinyWeight / sum,
                                cfg.edgeWeight / sum, cfg.lbpWeight / sum};
    struct Sample
    {
        cv::Scalar lab;
        std::vector<float> grid, lbp;
        std::vector<uint8_t> tiny;
        double edge = 0;
    };
    // 报告评估实际输出的选图。特征按批提取，手动选择没有自动候选名次。
    std::array<Sample, 64> samples;
    for (size_t first = 0; first < indices.size(); first += samples.size())
    {
        const size_t count = std::min(samples.size(), indices.size() - first);
        workers.run(count, [&](size_t local)
        {
            const int position = static_cast<int>(first + local);
            if (indices[position] < 0)
            {
                return;
            }
            const cv::Rect rect((position % columns) * cfg.tileW, (position / columns) * cfg.tileH,
                                cfg.tileW, cfg.tileH);
            cv::Mat tile, lab, gray;
            cv::resize(target(rect), tile, featureSize, 0, 0, cv::INTER_LINEAR);
            cv::cvtColor(tile, lab, cv::COLOR_BGR2Lab);
            cv::cvtColor(tile, gray, cv::COLOR_BGR2GRAY);
            auto &sample = samples[local];
            sample.lab = cv::mean(lab);
            sample.grid = computeGrid8x8FromLab(lab);
            sample.tiny = computeTinyImageFromGray(gray);
            sample.edge = computeEdgeDensityFromGray(gray);
            sample.lbp = computeLBPHistogramFromGray(gray);
        });
        for (size_t local = 0; local < count; ++local)
        {
            const int position = static_cast<int>(first + local);
            const int index = indices[position];
            if (index < 0)
            {
                continue;
            }
            const auto &record = records[index];
            const auto &sample = samples[local];
            const auto &features = reader.get(index);
            const auto category = classifyTile(sample.edge, sample.grid, sample.lbp);
            const auto weights = cfg.adaptiveWeights ? adaptiveTileWeights(category, defaults) : defaults;
            const double lab = labDistance(sample.lab[0], sample.lab[1], sample.lab[2],
                                           record.avgL, record.avgA, record.avgB);
            const double grid = gridDistance8x8(sample.grid, record.gridLab, true);
            const double edge = std::abs(sample.edge - record.edgeDensity);
            const double tiny = features.tinyValid ? tinyMSE(sample.tiny, features.tiny) : 1.0;
            const double lbp = features.lbpValid ? lbpDistance(sample.lbp, features.lbp) : 1.0;
            const double score = weights[0] * lab + weights[1] * grid + weights[2] * tiny +
                                 weights[3] * edge + weights[4] * lbp;
            result.worstTiles.remember(score, static_cast<int>(result.scores.size()), position,
                                       sample.lab[0], sample.lab[1], sample.lab[2], sample.edge, sample.grid);
            result.scores.push_back(score);
            result.imageIds.push_back(record.id);
            result.lab.push_back(lab);
            result.grid.push_back(grid);
            result.edge.push_back(edge);
            result.categories.push_back(static_cast<int>(category));
        }
    }
    return result;
}
} // namespace

// ============================================================
// 主马赛克生成流程
// ============================================================
// Construct nested defaults after the enclosing class is complete (GCC/Clang).
bool MosaicEngine::generate(const std::string& targetPath,
                            const std::string& dbPath,
                            const std::string& outputPath)
{
    return generate(targetPath, dbPath, outputPath, Config{});
}

bool MosaicEngine::generate(const std::string& targetPath,
                             const std::string& dbPath,
                             const std::string& outputPath,
                             const Config& config)
{
    RuntimeContext runtime;
    return generate(targetPath, dbPath, outputPath, config, runtime);
}

static const char *scoreRevision(ScoreMode mode, bool cpu = true)
{
    return mode == ScoreMode::Compatible ? ":kernel1" : (cpu ? compute::fastScoreRevision() : ":fp32-v2");
}

std::string MosaicEngine::matchingKey(const Config &cfg)
{
    std::ostringstream key;
    key.imbue(std::locale::classic());
    key << std::setprecision(std::numeric_limits<double>::max_digits10)
        << cfg.tileW << ':' << cfg.tileH << ':' << cfg.outW << ':' << cfg.outH << ':' << cfg.targetPercentMilli
        << ':' << cfg.candidates << ':' << cfg.lRange << ':' << cfg.usePenalty << ':' << cfg.labWeight
        << ':' << cfg.gridWeight << ':' << cfg.tinyWeight << ':' << cfg.edgeWeight << ':' << cfg.lbpWeight
        << ':' << cfg.neighborWindow << ':' << cfg.neighborPenalty << ':' << cfg.topNRandom
        << ':' << cfg.useGpu << ':' << cfg.adaptiveWeights << ':' << cfg.analyze
        << ':' << backendName(cfg.backend) << ':' << cfg.device << ':' << scoreModeName(cfg.scoreMode) << scoreRevision(cfg.scoreMode);
    return key.str();
}

bool MosaicEngine::selectionCurrent(const std::string &targetPath, const std::string &dbPath, const Config &config,
                                    const MosaicSelection &selection)
{
    if (matchingKey(config) != selection.matchingKey)
    {
        return false;
    }
    const auto bytes = readBytesUnicode(targetPath);
    if (bytes.empty() || previewFileVersion(bytes) != selection.targetVersion)
    {
        return false;
    }
    const bool includeUseCounts = config.usePenalty > 0;
    Database db(dbPath, Database::OpenMode::ReadOnly);
    return db.isOpen() && db.path() == selection.dbPath &&
           db.getMeta("feature_w") == std::to_string(selection.featureWidth) &&
           db.getMeta("feature_h") == std::to_string(selection.featureHeight) &&
           previewLibraryVersion(db.assetKey(), includeUseCounts ? db.metadataRecords() : std::vector<ImageRecord>{}, selection.featureWidth, selection.featureHeight,
                                 includeUseCounts) ==
               selection.libraryVersion && previewAssetsCurrent(selection);
}

bool MosaicEngine::preview(const std::string &targetPath, const std::string &dbPath, const Config &config,
                           uint32_t seed, PreviewWorkspace &workspace, const std::atomic_bool &canceled,
                           MosaicSelection &result, RuntimeContext &runtime)
{
    MosaicEngine engine(m_indexSession);
    engine.m_preview = &result;
    engine.m_previewWorkspace = &workspace;
    engine.m_cancelPreview = &canceled;
    engine.m_fixedSeed = true;
    engine.m_seed = seed;
    Config matching = config;
    matching.generatePreview = false;
    matching.outputMode = OutputMode::Image;
    matching.formatExplicit = false;
    matching.outputFormat = "png";
    return engine.generate(targetPath, dbPath, "preview.png", matching, runtime);
}

bool MosaicEngine::renderSelection(const std::string &targetPath, const std::string &dbPath,
                                   const std::string &outputPath, const Config &config,
                                   const MosaicSelection &selection, RuntimeContext &runtime)
{
    MosaicEngine engine;
    engine.m_renderSelection = &selection;
    return engine.generate(targetPath, dbPath, outputPath, config, runtime);
}

bool MosaicEngine::generate(const std::string &targetPath, const std::string &dbPath, const std::string &outputPath,
                            const Config &config, RuntimeContext &runtime)
{
    const char *vulkanFallback = nullptr;
    const bool ok = generateAttempt(targetPath, dbPath, outputPath, config, runtime, vulkanFallback);
    if (!vulkanFallback)
    {
        return ok;
    }
    // 第一次尝试已释放工作区。只在计算开始前重试，保留请求和预览的原始参数键。
    runtime.emit("warning", "vulkan_resource_fallback", vulkanFallback);
    runtime.backends("cpu", "cpu", vulkanFallback);
    return generateAttempt(targetPath, dbPath, outputPath, config, runtime, vulkanFallback);
}

bool MosaicEngine::generateAttempt(const std::string &targetPath, const std::string &dbPath, const std::string &outputPath,
                                   const Config &config, RuntimeContext &runtime, const char *&vulkanFallback)
{
    runtime.stage("validating");
    m_compatibleFeatureImages = 0;
    m_compatibleScoreTiles = 0;
    m_compatibleTemporaryBytes = 0;
    MosaicRequest validated{targetPath, dbPath, outputPath, config};
    std::string validationError, validationField;
    if (!validateMosaicRequest(validated, validationError, &validationField))
    {
        {
            std::ostringstream detail;
            detail << "" << validationError;
            runtime.fail("invalid_argument", detail.str(), validationField);
        }
        return false;
    }
    Config cfg = validated.config;
    if (cfg.seed)
    {
        m_fixedSeed = true;
        m_seed = *cfg.seed;
    }
    else if (!m_fixedSeed)
    {
        m_fixedSeed = true;
        m_seed = std::random_device{}();
    }
    cfg.seed = m_seed;
    runtime.metric("seed", m_seed);
    if (m_selectionOptions.enabled() &&
        (!std::isfinite(m_selectionOptions.relative) || m_selectionOptions.relative < 0 ||
         !std::isfinite(m_selectionOptions.absolute) || m_selectionOptions.absolute < 0 || cfg.analyze))
    {
        return runtime.fail("invalid_argument", "invalid experimental selection options or analyze enabled");
    }
    if (m_selectionOptions.expand && (!m_selectionOptions.quality || !m_selectionOptions.spatial || cfg.candidates > 600))
    {
        return runtime.fail("invalid_argument", "expansion requires quality and spatial selection, candidates <= 600");
    }
    if (m_selectionObserver)
    {
        m_selectionObserver->clear();
    }
    const double scoreUsePenalty = m_selectionOptions.enabled() ? 0.0 : cfg.usePenalty;

    // Benchmark 计时变量
    using Clock = std::chrono::steady_clock;
    using Ms = std::chrono::duration<double, std::milli>;
    auto tStart = Clock::now();
    const auto canceled = [&]()
    {
        return runtime.cancellationRequested() || (m_cancelPreview && m_cancelPreview->load(std::memory_order_relaxed));
    };
    const bool useGpu = !vulkanFallback && cfg.useGpu && cfg.backend != BackendPolicy::Cpu && cfg.device != "cpu" && !m_renderSelection;
    const bool autoVulkan = useGpu && compute::automaticVulkan(cfg.backend, cfg.device);
    compute::Device portableDevice;
    bool portableRequested = false;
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
    const auto preflight = useGpu && !autoVulkan && !portableRequested ? cuda::queryCudaAvailability() : cuda::CudaAvailability{};
    const bool cudaEnabled = useGpu && preflight.available;
    if (cfg.backend == BackendPolicy::Cuda && !cudaEnabled && !m_renderSelection)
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
    detail::MosaicMetrics metrics;

    const std::string actualDevice = portableRequested ? portableDevice.id
        : cudaEnabled ? "cuda:" + std::to_string(preflight.device) : "cpu";
    const auto identifyScorer = [&](bool cpu)
    {
        const char *family = portableRequested ? "portable-v1" : cudaEnabled ? "cuda-v6" : "cpu-v6";
        runtime.computeIdentity(actualDevice, scoreModeName(cfg.scoreMode), std::string(family) +
            (cfg.scoreMode == ScoreMode::Fast ? scoreRevision(cfg.scoreMode, cpu) : ""));
    };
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

    cv::Mat target;
    uint64_t targetVersion = 0;
    std::string preparedKey;
    bool reusedTarget = false;
    if (m_preview || m_renderSelection)
    {
        if (m_preview)
        {
            std::cout << "[Preview] Reading target image and preparing the matching grid..." << std::endl;
        }
        const auto bytes = readBytesUnicode(targetPath);
        targetVersion = previewFileVersion(bytes);
        preparedKey = std::to_string(targetVersion) + ":" + std::to_string(cfg.outW) + ":" +
                      std::to_string(cfg.outH) + ":" + std::to_string(cfg.targetPercentMilli);
        reusedTarget = m_previewWorkspace && m_previewWorkspace->targetKey == preparedKey &&
                       !m_previewWorkspace->target.empty();
        if (m_renderSelection && (bytes.empty() || targetVersion != m_renderSelection->targetVersion ||
                                 matchingKey(cfg) != m_renderSelection->matchingKey))
        {
            return runtime.fail("preview_stale", "target or matching parameters changed; refresh the preview", "previewId");
        }
        if (reusedTarget)
        {
            target = m_previewWorkspace->target;
        }
        else if (!bytes.empty())
        {
            try
            {
                target = cv::imdecode(bytes, cv::IMREAD_COLOR);
            }
            catch (const cv::Exception &)
            {
                return runtime.fail("input_unreadable", "cannot decode target image", "inputPath", targetPath);
            }
        }
    }
    else
    {
        target = imreadUnicode(targetPath, cv::IMREAD_COLOR);
    }
    if (target.empty())
    {
        {
            std::ostringstream detail;
            detail << "Cannot read target image: " << targetPath;
            runtime.fail("input_unreadable", detail.str(), "inputPath", targetPath);
        }
        return false;
    }
    if (!validImageSize(target.cols, target.rows))
    {
        {
            std::ostringstream detail;
            detail << "Target exceeds 100 million pixels.";
            runtime.fail("invalid_argument", detail.str(), "config");
        }
        return false;
    }

    // 统计按原图像素去重；缩放、补边及输出方式不应改变目标身份。
    const auto targetHash = m_preview || m_matchOnly ? std::string{} : targetUsageHash(target);

    TargetGeometry geometry;
    if (!reusedTarget)
    {
        std::string error;
        if (!resolveTargetGeometry(target.cols, target.rows, cfg, geometry, error))
        {
            return runtime.fail("invalid_argument", error, "config");
        }
        resizeTarget(target, geometry);
    }
    const int tilesX = (target.cols + cfg.tileW - 1) / cfg.tileW;
    const int tilesY = (target.rows + cfg.tileH - 1) / cfg.tileH;
    const auto totalTiles64 = static_cast<int64_t>(tilesX) * tilesY;
    if (totalTiles64 > INT_MAX)
    {
        return runtime.fail("invalid_argument", "too many tiles", "config");
    }
    const int totalTiles = static_cast<int>(totalTiles64);
    if (m_previewWorkspace && !reusedTarget)
    {
        // 缓存补边前的目标，改变匹配块大小时可以沿用缩放结果。
        m_previewWorkspace->target.release();
        m_previewWorkspace->targetKey = preparedKey;
        if (target.total() * target.elemSize() <= 32ULL * 1024 * 1024)
        {
            m_previewWorkspace->target = target;
        }
    }
    if (canceled())
    {
        return runtime.fail("preview_canceled", "preview canceled");
    }

    if (m_preview)
    {
        std::cout << "[Preview] Target " << target.cols << 'x' << target.rows << ", grid " << tilesX << 'x' << tilesY
                  << " (" << totalTiles << " tiles). Reading the library..." << std::endl;
    }
    runtime.stage("reading_library");
    const auto dbOpenStart = Clock::now();
    // 只有小图 CPU fast 单图的配对墙钟通过准入；不向 CUDA、预览或其他输出外推。
    const bool readOnce = MOSAICRAFT_TRIAL_MATCH_READ && !cudaEnabled && !portableRequested &&
                          cfg.scoreMode == ScoreMode::Fast && totalTiles <= 3600 && !m_preview &&
                          !m_renderSelection && cfg.outputMode == OutputMode::Image;
    const bool includeUseCounts = cfg.usePenalty > 0;
    std::vector<ImageRecord> allRecords;
    double snapshotReadMs = 0;
    Database db(dbPath, m_preview ? Database::OpenMode::ReadOnly : Database::OpenMode::Existing,
                readOnce ? &allRecords : nullptr, cfg.benchmark ? &snapshotReadMs : nullptr, includeUseCounts);
    if (!db.isOpen())
    {
        return runtime.fail(db.errorCode(), db.error(), "dbPath", dbPath);
    }

    if (cfg.benchmark)
    {
        runtime.metric("matchingSnapshotRead", readOnce ? 1 : 0);
        runtime.metric("databaseOpenValidateMs", Ms(Clock::now() - dbOpenStart).count() - snapshotReadMs);
    }
    if (m_indexSession && (m_indexSession->database != db.path() || m_indexSession->device != actualDevice))
    {
        // 切换库或设备时先释放旧资源，再开始本次任务的图库准备。
        *m_indexSession = {};
    }
    int dbCount = readOnce ? static_cast<int>(allRecords.size()) : db.totalCount();
    if (dbCount == 0)
    {
        {
            std::ostringstream detail;
            detail << "Database is empty.";
            runtime.fail(db.errorCode(), detail.str(), "dbPath", dbPath);
        }
        return false;
    }
    std::cout << "Database: " << dbCount << " images" << std::endl;

    int featW = 0, featH = 0;
    if (!readLibraryDimensions(db, featW, featH))
    {
        return runtime.fail("library_incompatible", "Invalid DB feature dimensions. Rebuild the library.",
                            "dbPath", dbPath);
    }
    int featPixels = featW * featH;
    int featBytes = featPixels * 3;
    std::cout << "  (feature space: " << featW << "x" << featH << ")" << std::endl;
    if (orientOutputTile(cfg, featW, featH))
    {
        std::cout << "  (auto output tile: 320x180, DB is landscape)" << std::endl;
    }

    if (m_preview)
    {
        std::cout << "[Preview] Preparing library features and scoring backend..." << std::endl;
    }
    const auto recordsStart = Clock::now();
    if (!readOnce)
    {
        if (m_preview)
        {
            const auto reportRead = [&](std::size_t completed)
            {
                runtime.advance("reading_library", completed, dbCount, "images", true);
            };
            reportRead(0);
            allRecords = db.allRecords(includeUseCounts, reportRead);
            // 后续的特征校验及准备仍需耗时，读完记录后显示对应阶段。
            runtime.stage("preparing_library");
        }
        else
        {
            allRecords = db.allRecords(includeUseCounts);  // 全量记录，GPU 路径需连续索引
        }
        if (allRecords.size() != static_cast<size_t>(dbCount))
        {
            return runtime.fail("library_incompatible", db.error().empty()
                ? "Cannot read every Grid row; rebuild the library in a new directory" : db.error(), "dbPath", dbPath);
        }
    }
    if (cfg.benchmark)
    {
        runtime.metric("databaseReadRecordsMs", readOnce ? snapshotReadMs : Ms(Clock::now() - recordsStart).count());
    }
    const uint64_t libraryVersion = m_preview || m_renderSelection
        ? previewLibraryVersion(db.assetKey(), allRecords, featW, featH, includeUseCounts) : 0;
    if (m_renderSelection &&
        (m_renderSelection->dbPath != db.path() || m_renderSelection->libraryVersion != libraryVersion ||
         m_renderSelection->columns != tilesX || m_renderSelection->rows != tilesY ||
         m_renderSelection->indices.size() != static_cast<size_t>(totalTiles) || !previewAssetsCurrent(*m_renderSelection)))
    {
        return runtime.fail("preview_stale", "library or selected images changed; refresh the preview", "previewId");
    }

    // 为 GPU 路径准备连续内存缓冲区，存放 tiny/LBP 特征数据
    cuda::GpuLibrary gpuLib;
    struct LibraryGuard
    {
        cuda::GpuLibrary& library;
        ~LibraryGuard()
        {
            cuda::freeLibrary(library);
        }
    } libraryGuard{gpuLib};
    auto releaseGpuLib = [&]() {
        if (gpuLib.count > 0) cuda::freeLibrary(gpuLib);
    };
    MatchingBackends backends;
    if (cudaEnabled)
    {
        backends.features = cuda::hasTemplateFeatures(featW, featH)
            ? FeatureBackend::TemplateCuda : FeatureBackend::CompatibleCuda;
        backends.scoring = backends.features == FeatureBackend::TemplateCuda
            ? ScoreBackend::TemplateCuda : (m_limits.compatibleScoring ? ScoreBackend::CompatibleCuda : ScoreBackend::Cpu);
        if (backends.features == FeatureBackend::CompatibleCuda && !m_limits.compatibleFeatures)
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
    const bool templateCuda = backends.scoring == ScoreBackend::TemplateCuda;
    bool compatibleFeatures = backends.features == FeatureBackend::CompatibleCuda;
    const auto backendName = [](auto value)
    {
        switch (static_cast<int>(value))
        {
        case 1: return "template_cuda";
        case 2: return "compatible_cuda";
        case 3: return "vulkan";
        case 4: return "metal";
        default: return "cpu";
        }
    };
    // 只为配对覆盖的 Windows CPU 快速预览开启扩容；其余后端继续用标准上限。
#ifdef _WIN32
    const bool tunedPreview = m_previewWorkspace && !cudaEnabled && !portableRequested &&
        cfg.scoreMode == ScoreMode::Fast && !cfg.analyze && !cfg.adaptiveWeights && featW == 180 && featH == 320;
#else
    const bool tunedPreview = false;
#endif
    // 大网格和高候选数正是扩容受益的场景，交给各项缓存按实际大小约束。
    const bool allowLargeCache = tunedPreview && totalTiles >= 14400 && cfg.tileW == 9 && cfg.tileH == 16 &&
        cfg.candidates <= 600;
    const auto previewCache = m_previewWorkspace
        ? PreviewCachePolicy::forTask(m_limits.hostBytes, allowLargeCache) : PreviewCachePolicy{};
    PreviewCacheMiss scoreMiss{}, featureMiss{}, candidateMiss{}, distanceMiss{};
    double featureVersionMs = 0, featureVerifyMs = 0, referenceEncodeMs = 0;
    int workspaceDrops = 0;
    constexpr const char *cacheLayout = "preview1:";
    std::optional<std::string> sourceVersion;
    std::string scoreKeyPrefix, distanceKey;
    const auto *distanceTrial = std::getenv("MOSAICRAFT_BENCH_PREVIEW_DISTANCES");
    const bool cacheDistances = tunedPreview && distanceTrial && std::string_view(distanceTrial) == "1" &&
                                !m_selectionOptions.enabled() && previewCache.tier != PreviewCachePolicy::Tier::Disabled;
    const auto scoreKey = [&](const MatchingBackends &active)
    {
        return scoreKeyPrefix + ':' + backendName(active.features) + ':' + backendName(active.scoring) + ':' + actualDevice + ':' +
               scoreModeName(cfg.scoreMode) + scoreRevision(cfg.scoreMode, active.scoring == ScoreBackend::Cpu);
    };
    const auto tileFeatureKey = [&](FeatureBackend backend)
    {
        return cacheLayout + preparedKey + ':' + std::to_string(cfg.tileW) + ':' + std::to_string(cfg.tileH) + ':' +
            std::to_string(featW) + ':' + std::to_string(featH) + ':' + backendName(backend) + ':' + actualDevice + ":kernel1";
    };
    std::shared_ptr<const PreviewScores> reusedScores;
    if (m_previewWorkspace)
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
                m_previewWorkspace->scoreKey == scoreKey(backends))
            {
                reusedScores = m_previewWorkspace->scores;
            }
        }
        if (!reusedScores)
        {
            workspaceDrops += bool(m_previewWorkspace->scores);
            m_previewWorkspace->scores.reset();
            m_previewWorkspace->scoreKey.clear();
        }
        if (!sourceVersion)
        {
            scoreMiss = PreviewCacheMiss::SourceVersion;
            distanceMiss = scoreMiss;
        }
        if (distanceKey.empty() || m_previewWorkspace->distanceKey != distanceKey)
        {
            workspaceDrops += bool(m_previewWorkspace->distances);
            m_previewWorkspace->distances.reset();
            m_previewWorkspace->distanceKey.clear();
        }
        if (previewCache.tier == PreviewCachePolicy::Tier::Disabled)
        {
            workspaceDrops += bool(m_previewWorkspace->tileFeatures) + bool(m_previewWorkspace->candidates);
            m_previewWorkspace->tileFeatures.reset();
            m_previewWorkspace->tileFeatureKey.clear();
            m_previewWorkspace->candidates.reset();
            m_previewWorkspace->candidateKey.clear();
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

    detail::OutputFormat outputFormat;
    detail::OutputPlan outputPlan;
    std::string outputError;
    const bool singleImage = cfg.outputMode == OutputMode::Image;
    if (m_preview)
    {
        // 预览的网格与编码器的输出尺寸上限无关。
        outputPlan.tileWidth = cfg.nativeTileW;
        outputPlan.tileHeight = cfg.nativeTileH;
        outputPlan.width = tilesX;
        outputPlan.height = tilesY;
    }
    else if (cfg.outputMode == OutputMode::Html)
    {
        if (!detail::makeOutputPlan({"png", "html"}, outputPath, tilesX, tilesY, cfg.nativeTileW, cfg.nativeTileH,
                                    false, outputPlan, outputError))
        {
            return runtime.fail("invalid_argument", outputError, "outputMode");
        }
    }
    else if (!detail::resolveOutputFormat(targetPath, outputPath, cfg.outputFormat, cfg.formatExplicit,
                                     singleImage, outputFormat, outputError) ||
        !detail::makeOutputPlan(outputFormat, outputPath, tilesX, tilesY, cfg.nativeTileW, cfg.nativeTileH,
                                singleImage, outputPlan, outputError))
    {
        return runtime.fail("invalid_argument", outputError, "format");
    }
    const int outTileW = outputPlan.tileWidth, outTileH = outputPlan.tileHeight;
    const int outW = outputPlan.width, outH = outputPlan.height;
    // 实际编码格式不回写请求和匹配配置；报告、编码及产物使用同一份结果。
    Config outputConfig = cfg;
    outputConfig.outputFormat = outputPlan.format;
    if (singleImage && !m_preview)
    {
        runtime.planOutput(outputPlan, outputPath);
    }

    // 宽高比校验：DB 特征空间 vs 输出 tile，featW/featH 从meta解析而来
    if (featH <= 0 || featW <= 0) {
        {
            std::ostringstream detail;
            detail << "Invalid DB feature dimensions (" << featW << "x" << featH << ")";
            runtime.fail("library_incompatible", detail.str(), "dbPath", dbPath);
        }
        releaseGpuLib();
        return false;
    }
    float dbAspect = static_cast<float>(featW) / featH;
    float outAspect = static_cast<float>(outTileW) / outTileH;
    if (std::abs(dbAspect - outAspect) > 0.02f)
    {
        std::cout << "  Warning: DB aspect ratio (" << featW << "x" << featH
                  << ") differs from output tile (" << outTileW << "x" << outTileH
                  << "). Output may be distorted." << std::endl;
    }

    const int padRight = tilesX * cfg.tileW - target.cols;
    const int padBottom = tilesY * cfg.tileH - target.rows;
    padTarget(target, cfg, tilesX, tilesY);

    if (tilesX == 0 || tilesY == 0)
    {
        {
            std::ostringstream detail;
            detail << "Image too small for tile size.";
            runtime.fail("invalid_argument", detail.str(), "config");
        }
        releaseGpuLib();
        return false;
    }

    std::cout << "Tiles: " << tilesX << " x " << tilesY
              << " = " << (static_cast<int64_t>(tilesX) * tilesY)
              << "  (output " << outW << "x" << outH
              << ", tile " << outTileW << "x" << outTileH;
    if (padRight > 0 || padBottom > 0)
    {
        std::cout << ", padded +" << padRight << "x" << padBottom;
    }
    std::cout << ")" << std::endl;
    // 打印宽高比信息
    double srcRatio = static_cast<double>(target.cols) / target.rows;
    double outRatio = static_cast<double>(outW) / outH;
    std::cout << "  Aspect: src=" << std::fixed << std::setprecision(3) << srcRatio
              << " out=" << outRatio << " (diff=" << std::abs(srcRatio - outRatio) << ")"
              << std::endl;

    // 进度期间隐藏光标，消除 \r 回行首时光标闪烁导致的"跳动"视觉
#ifdef _WIN32
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_CURSOR_INFO ci;
    bool cursorWasVisible = GetConsoleCursorInfo(hOut, &ci) && ci.bVisible;
    struct CursorRestoreGuard
    {
        HANDLE hOut = nullptr;
        bool restore = false;
        CONSOLE_CURSOR_INFO original{};
        ~CursorRestoreGuard()
        {
            if (restore) SetConsoleCursorInfo(hOut, &original);
        }
    };
    CursorRestoreGuard cursorRestore{hOut, cursorWasVisible, ci};
    if (cursorWasVisible) {
        CONSOLE_CURSOR_INFO hidden = ci;
        hidden.bVisible = FALSE;
        SetConsoleCursorInfo(hOut, &hidden);
    }
#endif

    SelectionAnalysis diagnostics;
    auto &analyzeScores = diagnostics.scores;
    auto &analyzeImageIds = diagnostics.imageIds;
    auto &analyzeLabD = diagnostics.lab;
    auto &analyzeGridD = diagnostics.grid;
    auto &analyzeEdgeD = diagnostics.edge;
    auto &analyzeGaps = diagnostics.gaps;
    auto &analyzeRanks = diagnostics.ranks;
    auto &analyzeAnnRanks = diagnostics.annRanks;
    auto &analyzeCat = diagnostics.categories;
    auto &analyzeGridCellSum = diagnostics.gridCells;
    auto &worstTiles = diagnostics.worstTiles;

    int N = cfg.candidates;  // 候选数量，GPU 路径需提前确定，用于 benchmark

    std::atomic<int> matched{0};
    int loadFail = 0;
    int cntGrid = 0, cntMissGrid = 0;
    int cntTiny = 0, cntMissTiny = 0;
    int cntEdge = 0, cntMissEdge = 0;
    int cntLBP  = 0, cntMissLBP  = 0;

    cfg.neighborWindow = detail::resolveNeighborWindow(cfg.neighborWindow, tilesX, allRecords.size());

    auto limits = m_limits;
    detail::CpuTrial trialOptions;
    if (cfg.backend == BackendPolicy::Cpu && cfg.scoreMode == ScoreMode::Fast && cfg.outputMode == OutputMode::Image && !m_preview && !m_renderSelection)
    {
        trialOptions.read(limits, runtime);
    }
    NeighborCounters neighborCounters;
    // CUDA 已能与下一批准备重叠，缩短邻域检查未能缩短整次生成，因此仅在 CPU 大单图启用。
    const bool largeFastCpuImage = !cudaEnabled && !portableRequested && !m_preview && !m_renderSelection &&
                                   cfg.scoreMode == ScoreMode::Fast && cfg.outputMode == OutputMode::Image &&
                                   totalTiles >= 14400;
    detail::NeighborhoodState neighborhood(allRecords, tilesX, cfg.neighborWindow, cfg.neighborPenalty,
                                           cfg.benchmark ? &neighborCounters : nullptr, trialOptions.slots,
                                           trialOptions.ways, largeFastCpuImage);

    const auto defaultWeights = normalizedMatchWeights(cfg);
    N = cfg.candidates;

    // 每个 tile 的最终选择结果：GPU 路径预分配，CPU 路径后续填充
    std::vector<int> bestLibIdx(totalTiles, -1);
    auto newScores = m_preview && sourceVersion && !reusedScores
        ? PreviewScores::create(totalTiles, N, allRecords, previewCache, scoreMiss) : nullptr;
    std::unique_ptr<PreviewCacheRows<PreviewTileFeatures>> newTileFeatures;
    std::unique_ptr<PreviewCacheRows<int>> newCandidates;
    std::unique_ptr<PreviewCacheRows<std::array<float, 5>>> newDistances;
    const PreviewCacheRows<std::array<float, 5>> *reusedDistances = nullptr;
    std::string featureKey, candidateKey;
    bool reuseTileFeatures = false, reuseCandidates = false, publishScores = false, publishDistances = false;
    double recommendationSortMs = 0;
    if (m_preview && !reusedScores && !newScores)
    {
        m_preview->recommendations.resize(totalTiles);
    }
    std::unique_ptr<detail::SelectionPolicy> selection;
    // 超出原有固定缓存的部分先从匹配预算扣除，再决定可用批次大小。
    size_t selectionBytes = GridDuplicateCache::extraBytes(trialOptions.slots) + neighborhood.filterBytes();
    if (trialOptions.reuseTiles)
    {
        selectionBytes += (256 + std::min<size_t>(totalTiles, limits.maxTiles)) * sizeof(int);
    }
    if (m_preview && static_cast<size_t>(totalTiles) <= (16ULL * 1024 * 1024) / sizeof(MosaicSelection::PreviewDecision))
    {
        m_preview->decisions.resize(totalTiles);
        selectionBytes = m_preview->decisions.capacity() * sizeof(MosaicSelection::PreviewDecision);
    }
    const auto rememberDecision = [&](int position, int index, int rank, int topN)
    {
        if (m_preview && !m_preview->decisions.empty())
        {
            double neighbor = 0;
            neighborhood.applyPenalty(neighbor, index);
            m_preview->decisions[position] = {static_cast<uint16_t>(rank + 1), static_cast<uint16_t>(topN),
                                              static_cast<float>(neighbor)};
        }
    };
    if (m_selectionOptions.enabled())
    {
        selection = std::make_unique<detail::SelectionPolicy>(allRecords, neighborhood, m_selectionOptions,
                                                              cfg.usePenalty, N + (m_selectionOptions.expand ? 900 : 0),
                                                              &bestLibIdx, tilesX);
        selectionBytes += selection->capacityBytes();
        // 两个单块 CUDA 评分暂存和最多 600 个查询/分数的上界；不随总图块数增长。
        selectionBytes += m_selectionOptions.expand ? 32 * 1024 : 0;
        if (m_selectionObserver)
        {
            if (selectionBytes >= limits.hostBytes ||
                checkedMatchProduct(totalTiles, sizeof(SelectionDiagnostic)) >= limits.hostBytes - selectionBytes)
            {
                return runtime.fail("invalid_argument", "selection diagnostics exceed matching host budget");
            }
            m_selectionObserver->resize(totalTiles);
            selectionBytes += m_selectionObserver->capacity() * sizeof(SelectionDiagnostic);
        }
    }
    if (selectionBytes >= limits.hostBytes)
    {
        return runtime.fail("invalid_argument", "selection diagnostics exceed matching host budget");
    }
    // 原布局仍供 ANN 和邻域使用；可选平面副本及两个可能重叠的目标批次都先占预算。
    const size_t planarLibraryBytes = trialOptions.planar ? checkedMatchProduct(dbCount, 192 * sizeof(float)) : 0;
    const size_t planarTileBytes = trialOptions.planar
        ? checkedMatchProduct(std::min<size_t>(totalTiles, limits.maxTiles), 2 * 192 * sizeof(float)) : 0;
    if (planarLibraryBytes > limits.hostBytes - selectionBytes ||
        planarTileBytes >= limits.hostBytes - selectionBytes - planarLibraryBytes)
    {
        return runtime.fail("invalid_argument", "planar score layout exceeds matching host budget");
    }
    const size_t hostBudget = limits.hostBytes - selectionBytes - planarLibraryBytes - planarTileBytes;
    MatchingLimits batchLimits = limits;
    batchLimits.hostBytes = hostBudget;

    // 输出 Mat：批量模式时直接拼接，流式模式时仅作占位

    auto runAnalysis = [&](const std::string &analysisOutputPath)
    {
        if (cfg.analyze)
        {
            runtime.stage("analyzing");
            if (m_renderSelection && m_renderSelection->manualEdits)
            {
                diagnostics = analyzeEditedTiles(target, cfg, {featW, featH}, tilesX, db,
                                                 allRecords, bestLibIdx, runtime);
            }
        }
        const auto &report = m_renderSelection && !m_renderSelection->manualEdits
            ? m_renderSelection->analysis : diagnostics;
        detail::writeAnalysisReport(
            detail::AnalysisReportContext{
                outputConfig, analysisOutputPath, target,        totalTiles,      tilesX,
                tilesY,       outTileW,           outTileH,      featW,           featH,
                dbCount,      matched.load(),     report.scores, report.imageIds, report.lab,
                report.grid,  report.edge,       report.gaps,   report.ranks,    report.annRanks,
                report.categories, report.gridCells, report.worstTiles, allRecords, bestLibIdx},
            &runtime);
        // 使用记录来自最终排列，不依赖可选的分析报告是否生成。
        std::unordered_map<int, int> usage;
        for (int index : bestLibIdx)
        {
            if (index >= 0)
            {
                ++usage[allRecords.at(index).id];
            }
        }
        if (cfg.deferUsage)
        {
            runtime.queueUsage(dbPath, std::move(usage), targetHash, targetPath);
        }
        else if (db.isOpen() && !usage.empty() && !db.recordRunUsage(usage, targetHash, targetPath))
        {
            runtime.fail("usage_commit_failed", "mosaic output saved, but usage statistics could not be committed",
                         "dbPath", dbPath);
            throw std::runtime_error("mosaic output saved, but usage statistics could not be committed");
        }
    };

    // 可控匹配缓冲按预算分批；图库记录和精简选择结果仍独立持有。
    size_t batchRows =
        std::min<size_t>(totalTiles, matchingBatchRows(batchLimits, featW, featH, N, dbCount, templateCuda));
    metrics.maximumBatchTiles = batchRows;
    int noCandidateCount = 0;
    int grid4Top1 = 0, grid8Top1 = 0, top1Differ = 0;
    int adaptiveSmoothCount = 0, adaptiveEdgeCount = 0, adaptiveTextureCount = 0, adaptiveNormalCount = 0;
    std::vector<double> edgeDistribution, entropyDistribution;
    std::mt19937 seededRng(m_seed);
    // Cached scores serve recommendations on demand, so CPU fast replay only needs its selection prefix.
    const bool cachedCpuFast = reusedScores && backends.features == FeatureBackend::Cpu &&
        backends.scoring == ScoreBackend::Cpu && cfg.scoreMode == ScoreMode::Fast;
    const int rankLimit = std::min(N, std::max(cfg.topNRandom, m_preview && !newScores && !cachedCpuFast
        ? MosaicSelection::recommendationLimit : 0));
    // 诊断和实验需要所有候选的真实分数；普通路径只需要能进入有序前缀的候选。
    const bool pruneGrid = !cfg.analyze && !selection && rankLimit < N &&
                           size_t(rankLimit) <= hostBudget / sizeof(double) / 16;
    detail::RankBound rankBound(pruneGrid ? rankLimit : 0);
    auto *bound = pruneGrid ? &rankBound : nullptr;
    const auto matchingStart = Clock::now();
    auto lastPreviewProgress = matchingStart;
    const auto reportMatching = [&](int completed)
    {
        const bool boundary = completed == 0 || completed == totalTiles;
        runtime.advance("matching", completed, totalTiles, "tiles", boundary);
        if (!m_preview)
        {
            std::cout << "\r  matching " << completed << "/" << totalTiles << std::flush;
            return;
        }
        const auto now = Clock::now();
        if (boundary || now - lastPreviewProgress >= std::chrono::seconds(1))
        {
            // 换行保留进度记录，按时间节流避免大图每批都刷屏。
            const auto tenths = static_cast<int64_t>(completed) * 1000 / totalTiles;
            std::ostringstream line;
            line << "[Preview] matching " << completed << '/' << totalTiles << " (" << tenths / 10
                 << '.' << tenths % 10 << "%)\n";
            std::cout << line.str() << std::flush;
            lastPreviewProgress = now;
        }
    };
    auto downsampleGrid = [](const auto &g8, std::vector<float> &g4)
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
    };
    if (m_renderSelection)
    {
        bestLibIdx = m_renderSelection->indices;
        noCandidateCount = static_cast<int>(std::count(bestLibIdx.begin(), bestLibIdx.end(), -1));
        if (noCandidateCount == totalTiles)
        {
            return runtime.fail("no_candidates", "no candidates within --l-range; increase the brightness range",
                                "lRange");
        }
        runtime.backends(m_renderSelection->featureBackend, m_renderSelection->scoreBackend);
        runtime.metric("reusedPreviewSelection", 1);
        runtime.metric("manualPreviewEdits", static_cast<double>(m_renderSelection->manualEdits));
    }
    else if (reusedScores)
    {
        metrics.msPrep = Ms(matchingStart - tStart).count();
        identifyScorer(backends.scoring == ScoreBackend::Cpu);
        runtime.backends(backendName(backends.features), backendName(backends.scoring));
        runtime.metric("previewIndexReused", m_previewWorkspace->index ? 1 : 0);
        runtime.metric("previewCandidatesReused", 1);
        runtime.stage("matching");
        std::cout << "[Preview] Reusing cached candidate scores..." << std::endl;
        std::vector<double> values(N);
        std::vector<int> order(N);
        std::vector<std::pair<double, int>> ranked;
        ranked.reserve(N);
        for (int tile = 0; tile < totalTiles; ++tile)
        {
            if (tile % 256 == 0)
            {
                if (canceled())
                {
                    return runtime.fail("preview_canceled", "preview canceled");
                }
                reportMatching(tile);
            }
            const size_t offset = static_cast<size_t>(tile) * N;
            const int *indices = reusedScores->indices.data() + offset;
            const double *scores = reusedScores->values.data() + offset;
            rankBound.reset();
            ranked.clear();
            neighborhood.prepareTile(bestLibIdx, tile);
            int valid = 0;
            for (int j = 0; j < N; ++j)
            {
                values[j] = scores[j];
                if (indices[j] >= 0)
                {
                    neighborhood.applyPenalty(values[j], indices[j], bound);
                    ++valid;
                    if (!templateCuda)
                    {
                        ranked.emplace_back(values[j], indices[j]);
                    }
                }
            }
            if (valid == 0)
            {
                ++noCandidateCount;
                continue;
            }
            const int topN = std::min(cfg.topNRandom, valid);
            const int rank = std::uniform_int_distribution<int>(0, topN - 1)(seededRng);
            int chosen;
            if (templateCuda)
            {
                // 模板 CUDA 的自动选图按分数排序，保留原候选位置的平分行为。
                std::iota(order.begin(), order.end(), 0);
                std::partial_sort(order.begin(), order.begin() + topN, order.end(), [&](int a, int b)
                {
                    return values[a] < values[b];
                });
                chosen = indices[order[rank]];
            }
            else
            {
                std::partial_sort(ranked.begin(), ranked.begin() + topN, ranked.end());
                chosen = ranked[rank].second;
            }
            bestLibIdx[tile] = chosen;
            rememberDecision(tile, chosen, rank, topN);
            neighborhood.recordSelection(chosen);
        }
        metrics.msSelect = Ms(Clock::now() - matchingStart).count();
        reportMatching(totalTiles);
    }
    else
    {
        const auto preparationEnd = Clock::now();
        metrics.msPrep = Ms(preparationEnd - tStart).count();
        runtime.stage("building_index");
        if (canceled())
        {
            return runtime.fail("preview_canceled", "preview canceled");
        }
        if (m_preview)
        {
            std::cout << "[Preview] Preparing the ANN index..." << std::endl;
        }
        const bool reuseIndex = m_previewWorkspace && m_previewWorkspace->index &&
            m_previewWorkspace->libraryFeatureKey == db.featureKey() && !includeUseCounts;
        auto annIndex = reuseIndex ? m_previewWorkspace->index : std::make_shared<FeatureIndex>();
        const auto annDirectory = u8path(db.path()).parent_path() / "index";
        const auto annPath = pathToUtf8(annDirectory / "lib.ann196");
        // Only CPU and CUDA sessions were qualified; portable backends keep their original preview behavior.
        auto *indexSession = portableRequested ? nullptr : m_indexSession;
        bool retainIndex = false, hotIndex = false;
        size_t readerBudget = limits.featureBytes;
        if (indexSession)
        {
            std::error_code ec;
            const auto disk = std::filesystem::file_size(u8path(annPath), ec);
            // 保守限制单个闲置图（序列化数据外还有锁、访问表与标签表），不在新任务旁保留第二份。
            retainIndex = !ec && disk <= limits.featureBytes / 6 && dbCount <= 100000;
            if (retainIndex)
            {
                // 图、访问表和标签映射的保守预留；剩余预算才能用作只读行缓存。
                readerBudget -= std::min<uint64_t>(readerBudget, disk * 2 + 8 * 1024 * 1024);
            }
            if (!retainIndex || indexSession->database != db.path() || indexSession->device != actualDevice)
            {
                *indexSession = {};
            }
            if (retainIndex && !reuseIndex && indexSession->index)
            {
                annIndex = std::move(indexSession->index);
            }
        }
        FeatureIndex::LoadTimings indexTimes;
        const auto indexStart = Clock::now();
        bool loaded = (reuseIndex && !indexSession) || annIndex->load(annPath, FeatureIndex::kDimension, allRecords,
                                                   retainIndex ? &hotIndex : nullptr, cfg.benchmark ? &indexTimes : nullptr);
        metrics.msANNLoad = Ms(Clock::now() - indexStart).count();
        if (cfg.benchmark)
        {
            runtime.metric("annFingerprintMs", indexTimes.fingerprintMs);
            runtime.metric("annFileDigestMs", indexTimes.fileDigestMs);
            runtime.metric("annDeserializeMs", indexTimes.deserializeMs);
        }
        if (!loaded)
        {
            const auto buildStart = Clock::now();
            std::cout << "  building ANN index (196 dimensions)..." << (m_preview ? "\n" : "") << std::flush;
            if (!annIndex->build(allRecords))
            {
                releaseGpuLib();
                return runtime.fail("library_unavailable", "ANN index could not be built", "dbPath", dbPath);
            }
            std::error_code indexError;
            if (!m_preview && (std::filesystem::create_directories(annDirectory, indexError),
                               indexError || !annIndex->save(annPath)))
            {
                {
                    std::ostringstream detail;
                    detail << "ANN cache could not be saved.";
                    runtime.emit("warning", "feature_cache_failed", detail.str(), "dbPath", annPath);
                }
            }
            metrics.msANNBuild = Ms(Clock::now() - buildStart).count();
        }

        if (retainIndex)
        {
            indexSession->database = db.path();
            indexSession->device = actualDevice;
            indexSession->index = annIndex;
            runtime.metric("libraryIndexReused", hotIndex ? 1 : 0);
        }
        if (m_previewWorkspace)
        {
            // 196 维索引按图库代际复用；超大图库仍沿用单次匹配的内存模型。
            if (!m_previewWorkspace->catalog || m_previewWorkspace->libraryPath != db.path() ||
                m_previewWorkspace->libraryVersion != libraryVersion)
            {
                m_previewWorkspace->catalog = makePreviewCatalog(allRecords);
            }
            m_previewWorkspace->index = dbCount <= 100000 ? annIndex : nullptr;
            m_previewWorkspace->libraryPath = db.path();
            m_previewWorkspace->libraryVersion = libraryVersion;
            m_previewWorkspace->libraryFeatureKey = db.featureKey();
            runtime.metric("previewIndexReused", indexSession ? hotIndex : reuseIndex);
        }
        runtime.stage("matching");
        if (m_preview)
        {
            reportMatching(0);
        }
        // 单线程时特征、Canny、ANN 与评分依次运行，不为闲置阶段另开线程池。
        const bool sharedSchedule = trialOptions.share < 0 ? bool(MOSAICRAFT_TRIAL_SCHEDULE) : trialOptions.share != 0;
        const bool wantPrefetch = trialOptions.prefetch < 0 ? bool(MOSAICRAFT_TRIAL_SCHEDULE) : trialOptions.prefetch != 0;
        bool shareWorkers = cfg.threads == 1 || ((sharedSchedule || wantPrefetch) && cfg.threads > 0 && !portableRequested);
        // 顺序选图和预取协调各占一个执行位。少于四个执行位时不启动预取。
        const bool overlap = wantPrefetch && shareWorkers && cfg.threads >= 4 && !selection && !m_preview && !cfg.analyze &&
                             !m_previewWorkspace && (templateCuda ? preflight.device == 0 : !cudaEnabled);
        const unsigned hardwareThreads = std::max(1u, std::thread::hardware_concurrency());
        const unsigned defaultQueryThreads = std::min(8u, hardwareThreads);
        unsigned queryThreads = cfg.threads > 0 ? static_cast<unsigned>(cfg.threads) : defaultQueryThreads;
        unsigned featureThreads = templateCuda ? defaultQueryThreads : std::max(2u, hardwareThreads);
        if (cfg.threads > 0)
        {
            featureThreads = std::min(featureThreads, static_cast<unsigned>(cfg.threads - (overlap ? 2 : 0)));
        }
        if (!templateCuda && static_cast<size_t>(dbCount) > readerBudget / LibraryFeatureStore::Reader::rowBytes)
        {
            // ANN 保留量会压缩读缓存，批次必须随实际预算下降才能在评分前固定所有候选。
            batchRows = std::min(batchRows, std::max<size_t>(1, readerBudget / LibraryFeatureStore::Reader::rowBytes / N));
        }
        const auto featureSlots = static_cast<unsigned>(std::min<size_t>(batchRows, featureThreads));
        if (cfg.threads == 0 && largeFastCpuImage && !selection && !cfg.analyze && !m_previewWorkspace)
        {
            constexpr size_t rowsPerWorker = 16;
            const size_t tableBytes = annIndex->visitedTableBytes();
            if (tableBytes > 0)
            {
                // 只扩有足够独立行的批次，额外访问表从特征预算中预留，避免大图库放大每线程开销。
                const size_t extraBudget = std::min<size_t>(readerBudget / 16, 16 * 1024 * 1024);
                const size_t wide = std::min<size_t>(
                    {hardwareThreads, 256, batchRows / rowsPerWorker, defaultQueryThreads + extraBudget / tableBytes});
                if (wide > defaultQueryThreads)
                {
                    queryThreads = static_cast<unsigned>(wide);
                    readerBudget -= (queryThreads - defaultQueryThreads) * tableBytes;
                    // CPU 特征、ANN 和基础评分是串行阶段，同尺寸时不留两套常驻池。
                    shareWorkers = queryThreads == featureSlots;
                }
            }
        }
        WorkerPool featureWorkers(featureSlots);
        std::unique_ptr<WorkerPool> separateQueries;
        if (!shareWorkers)
        {
            separateQueries = std::make_unique<WorkerPool>(queryThreads);
        }
        WorkerPool &queryWorkers = separateQueries ? *separateQueries : featureWorkers;
        std::unique_ptr<cuda::FeatureWorkspace> workspace;
        std::unique_ptr<cuda::ScoreWorkspace> scoreWorkspace;
        std::unique_ptr<cuda::ScoreWorkspace> expandedScores[2];
        std::vector<int> expandedIndices;
        std::vector<double> expandedErrors;
        const size_t expansionDeviceReserve = m_selectionOptions.expand ? 64 * 1024 : 0;
        if (m_selectionOptions.expand)
        {
            expandedIndices.reserve(600);
            expandedErrors.reserve(600);
            for (auto &scores : expandedScores)
            {
                scores = std::make_unique<cuda::ScoreWorkspace>();
            }
        }
        const bool fastScore = cfg.scoreMode == ScoreMode::Fast && !selection;
        // 高候选的 14,400 格未通过单项墙钟门槛；只在已验证的较大任务及原生特征尺寸启用。
        const bool columnGrid = MOSAICRAFT_TRIAL_CPU_TILES && largeFastCpuImage && fastScore &&
                                totalTiles >= 57600 && featW == 180 && featH == 320;
        const auto cpuGridAndMean = columnGrid ? detail::gridAndMeanByColumns : detail::gridAndMean;
        const size_t scalarBytes = fastScore ? sizeof(float) : sizeof(double);
        const size_t rankBytes = pruneGrid ? size_t(rankLimit) * sizeof(double) : 0;
        const size_t selectionRowBytes = templateCuda && fastScore ? size_t(N) * sizeof(double) : 0;
        const size_t scratch = rankBytes + selectionRowBytes + checkedMatchProduct(N, sizeof(int) + sizeof(std::pair<double, int>)) +
                               FeatureIndex::kDimension * sizeof(float);
        compute::FeatureWorkspace portableFeatures(portableDevice);
        compute::ScoreWorkspace portableScores(portableDevice);
        bool portableFeatureReady = false, portableScoreReady = false;
        cuda::CompatibleFeatureWorkspace compatible;
        cuda::CompatibleScoreWorkspace compatibleScore;
        const size_t deviceBudget = std::min(limits.deviceBytes, size_t(256ULL * 1024 * 1024));
        cuda::CompatibleTimings compatibleTimings;
        std::vector<cv::Mat> compatibleImages;
        std::vector<cuda::CompatibleFeature> compatibleValues;
        if (compatibleFeatures)
        {
            const size_t requestedRows = std::min<size_t>(batchRows, 256);
            const size_t hostRows = cpuMatchingBufferBytes(requestedRows, N);
            compatibleFeatures = hostRows < hostBudget && scratch < hostBudget - hostRows &&
                compatible.prepare(featW, featH, static_cast<int>(requestedRows),
                                   hostBudget - hostRows - scratch, false, deviceBudget, limits.featureFault);
            backends.features = compatibleFeatures ? FeatureBackend::CompatibleCuda : FeatureBackend::Cpu;
            if (compatibleFeatures)
            {
                batchRows = static_cast<size_t>(compatible.capacity());
                metrics.maximumBatchTiles = batchRows;
            }
            if (!compatibleFeatures)
            {
                if (cfg.backend == BackendPolicy::Cuda)
                {
                    return runtime.fail("cuda_required", "required CUDA feature resources unavailable");
                }
                runtime.emit("warning", "cuda_resource_fallback",
                             "Generic CUDA resources unavailable; using CPU before extraction.");
                std::cout << "  Generic CUDA resources unavailable; using CPU before extraction." << std::endl;
            }
        }
        bool pipeline = false;
        size_t pinnedBytes = 0;
        const auto prepareTileCache = [&]()
        {
            featureKey = tileFeatureKey(backends.features);
            reuseTileFeatures = m_previewWorkspace->tileFeatures && m_previewWorkspace->tileFeatureKey == featureKey;
            if (!reuseTileFeatures)
            {
                workspaceDrops += bool(m_previewWorkspace->tileFeatures);
                m_previewWorkspace->tileFeatures.reset();
                m_previewWorkspace->tileFeatureKey.clear();
                newTileFeatures = PreviewCacheRows<PreviewTileFeatures>::create(totalTiles, PreviewCacheKind::Features,
                                                                                 previewCache, featureMiss);
            }
        };
        if (m_previewWorkspace && templateCuda)
        {
            // 先预约完整特征，再决定 GPU 流水线是否额外下载 Tiny/LBP。
            prepareTileCache();
        }
        const bool templateFeatureHit = templateCuda && reuseTileFeatures;
        if (templateCuda)
        {
            workspace = std::make_unique<cuda::FeatureWorkspace>(cfg.threads ? &featureWorkers : nullptr);
            scoreWorkspace = std::make_unique<cuda::ScoreWorkspace>();
            // 先预算并准备全部可选资源；计算开始后不能用同步重算掩盖异步错误。
            const size_t scoreRowBytes = 9 * sizeof(double) + checkedMatchProduct(N, sizeof(int) + scalarBytes);
            while (batchRows > 1 &&
                   gpuMatchingBufferBytes(batchRows, featBytes, N, cfg.analyze) +
                           std::min<size_t>(batchRows, 256) * 2072 + batchRows * scoreRowBytes + scratch >
                       hostBudget)
            {
                batchRows /= 2;
            }
            metrics.maximumBatchTiles = batchRows;
            if (gpuMatchingBufferBytes(batchRows, featBytes, N, cfg.analyze) + scratch > hostBudget)
            {
                {
                    std::ostringstream detail;
                    detail << "Matching host budget cannot hold one CUDA tile.";
                    runtime.fail("cuda_execution_failed", detail.str(), "");
                }
                return false;
            }
            const size_t hostRows = gpuMatchingBufferBytes(batchRows, featBytes, N, cfg.analyze, true);
            const size_t scoreHost = batchRows * scoreRowBytes;
            if (!templateFeatureHit && limits.cudaPipeline && hostRows + scratch + scoreHost < hostBudget &&
                scoreRowBytes + expansionDeviceReserve < deviceBudget)
            {
                cuda::FeaturePipelineConfig options;
                options.maxTiles = static_cast<int>(batchRows);
                options.width = featW;
                options.workers = cfg.threads;
                options.orderedGrid = MOSAICRAFT_TRIAL_CUDA_ORDERED_GRID && fastScore && !m_previewWorkspace;
                options.sharedWorkers = shareWorkers ? &featureWorkers : nullptr;
                const auto targetTrial = detail::cudaTargetTrial();
                const bool largeTarget = detail::useDeviceTargetCanny(cfg, featW, featH, totalTiles, targetTrial);
                if (((MOSAICRAFT_TRIAL_CUDA_TARGET && targetTrial != "legacy") || largeTarget) &&
                    fastScore && !m_previewWorkspace && !m_preview &&
                    !m_selectionOptions.expand &&
                    cfg.tileW <= featW && cfg.tileH <= featH)
                {
                    options.deviceCanny = largeTarget || MOSAICRAFT_TRIAL_CUDA_CANNY;
                    options.target = target.data;
                    options.targetStep = target.step;
                    options.cols = target.cols;
                    options.rows = target.rows;
                    options.tileW = cfg.tileW;
                    options.tileH = cfg.tileH;
                }
                options.height = featH;
                // 调整权重时，主机缓存需要完整特征以复用同步评分。
                options.downloadTiny = cfg.analyze || bool(newTileFeatures);
                options.downloadLbp = cfg.analyze || cfg.adaptiveWeights || bool(newTileFeatures);
                options.hostBudget = hostBudget - hostRows - scratch - scoreHost;
                options.deviceBudget = deviceBudget - scoreRowBytes - expansionDeviceReserve;
                pipeline = detail::prepareCudaTargetPipeline(*workspace, *scoreWorkspace, options, largeTarget, N,
                    scoreHost, deviceBudget - expansionDeviceReserve, fastScore, metrics.featureTimings,
                    metrics.scoreTimings, cfg.benchmark);
                pinnedBytes = workspace->pinnedBytes() + scoreWorkspace->pinnedBytes();
            }
            if (pipeline && m_selectionOptions.expand)
            {
                for (int i = 0; i < 2; ++i)
                {
                    if (!expandedScores[i]->preparePipeline(1, i == 0 ? 300 : 600, 16 * 1024,
                                                           workspace->residentBytes() + scoreWorkspace->pinnedBytes()))
                    {
                        return runtime.fail("cuda_execution_failed", "cannot prepare expansion scoring workspace");
                    }
                }
                // 这部分 pinned 暂存已包含在 selectionBytes 的额外预算中。
            }
        }
        std::unique_ptr<LibraryFeatureStore::Reader> featureReader;
        if (!templateCuda || cfg.analyze)
        {
            const auto readStart = Clock::now();
            featureReader = std::make_unique<LibraryFeatureStore::Reader>(db, allRecords,
                readerBudget, templateCuda ? nullptr : &runtime,
                retainIndex && !templateCuda ? &indexSession->features : nullptr);
            if (cfg.benchmark)
            {
                runtime.metric("featureReaderPrepareMs", Ms(Clock::now() - readStart).count());
            }
            if (retainIndex)
            {
                runtime.metric("libraryFeatureRowsReused", featureReader->retainedRows());
            }
            if (!templateCuda)
            {
                metrics.msCPUFeatures += Ms(Clock::now() - readStart).count();
            }
        }
        if (backends.scoring == ScoreBackend::CompatibleCuda)
        {
            const auto allocationStart = Clock::now();
            // 先保留提取工作区；仅在连一行评分都放不下时缩小提取批次。
            const size_t scoreMinimum = 2048 + 9 * sizeof(double) +
                size_t(N) * (sizeof(int) + scalarBytes) + 8 + 3 * sizeof(int);
            size_t rows = std::min<size_t>(batchRows, 256);
            bool ready = false;
            for (;;)
            {
                const size_t hostRows = cpuMatchingBufferBytes(rows, N) +
                    rows * N * (scalarBytes + 2 * sizeof(int)) + scratch;
                const size_t hostUsed = hostRows + compatible.hostBytes();
                const size_t remainingHost = hostUsed < hostBudget ? hostBudget - hostUsed : 0;
                const size_t remainingDevice = compatible.deviceBytes() < deviceBudget
                    ? deviceBudget - compatible.deviceBytes() : 0;
                if (remainingHost >= scoreMinimum && remainingDevice >= scoreMinimum)
                {
                    ready = compatibleScore.prepare(static_cast<int>(rows), N, dbCount, remainingHost,
                                                     remainingDevice, limits.scoreFault, &preflight, fastScore);
                    break;
                }
                if (rows == 1)
                {
                    break;
                }
                rows = std::max<size_t>(1, rows / 2);
                if (compatibleFeatures)
                {
                    const size_t reserved = cpuMatchingBufferBytes(rows, N) + scratch;
                    compatibleFeatures = reserved < hostBudget &&
                        compatible.prepare(featW, featH, static_cast<int>(rows), hostBudget - reserved,
                                           false, deviceBudget, limits.featureFault);
                    backends.features = compatibleFeatures ? FeatureBackend::CompatibleCuda : FeatureBackend::Cpu;
                    if (compatibleFeatures)
                    {
                        rows = std::min(rows, size_t(compatible.capacity()));
                    }
                }
            }
            metrics.scoreTimings.allocationMs += Ms(Clock::now() - allocationStart).count();
            if (ready)
            {
                batchRows = static_cast<size_t>(compatibleScore.capacity());
                pinnedBytes += compatibleScore.hostBytes();
                if ((MOSAICRAFT_TRIAL_GENERIC_TARGET || detail::cudaTargetTrial() == "generic") &&
                    fastScore && compatibleFeatures && !m_previewWorkspace &&
                    !m_preview && cfg.tileW <= featW && cfg.tileH <= featH)
                {
                    const size_t usedHost = cpuMatchingBufferBytes(batchRows, N) + batchRows * N *
                        (scalarBytes + 2 * sizeof(int)) + scratch + compatible.hostBytes() + compatibleScore.hostBytes();
                    const size_t usedDevice = compatible.deviceBytes() + compatibleScore.deviceBytes();
                    if (usedHost < hostBudget && usedDevice < deviceBudget)
                    {
                        compatible.prepareTarget(target, cfg.tileW, cfg.tileH, hostBudget - usedHost,
                                                 deviceBudget - usedDevice, &compatibleTimings);
                    }
                }
                m_compatibleTemporaryBytes = compatible.deviceBytes() + compatibleScore.deviceBytes();
                // Reader 保留原来源校验及缺失标志，上传暂存按块复用，不复制整库到另一份主机数组。
                compatibleScore.uploadLibrary(allRecords, *featureReader, &metrics.libraryTimings);
                metrics.libraryReadStats = featureReader->stats();
            }
            else
            {
                if (cfg.backend == BackendPolicy::Cuda)
                {
                    return runtime.fail("cuda_required", "required CUDA scoring resources unavailable");
                }
                backends.scoring = ScoreBackend::Cpu;
                runtime.emit("warning", "cuda_resource_fallback", compatibleScore.preparationFailure());
                // 评分准备失败不牺牲已经可用的提取能力。
                batchRows = compatibleFeatures ? size_t(compatible.capacity()) : batchRows;
                std::cout << "  Compatible CUDA scoring unavailable: "
                          << (rows == 1 && compatibleScore.capacity() == 0 &&
                              std::string(compatibleScore.preparationFailure()) == "not prepared"
                              ? "combined host/device budget cannot hold one row"
                              : compatibleScore.preparationFailure()) << "; using CPU scoring." << std::endl;
            }
            metrics.maximumBatchTiles = batchRows;
        }
        if (portableRequested)
        {
            const size_t reserved = cpuMatchingBufferBytes(std::min<size_t>(batchRows, 256), N) + scratch;
            portableFeatureReady = reserved < hostBudget && portableFeatures.prepare(featW, featH,
                static_cast<int>(std::min<size_t>(batchRows, 256)), hostBudget - reserved, deviceBudget);
            if (!portableFeatureReady)
            {
                if (autoVulkan)
                {
                    vulkanFallback = "Vulkan feature resources unavailable; using CPU before computation";
                    return false;
                }
                return runtime.fail("gpu_required", "required GPU feature resources unavailable", "backend");
            }
            batchRows = std::min(batchRows, size_t(portableFeatures.capacity()));
            if (cfg.scoreMode == ScoreMode::Fast)
            {
                const size_t remaining = portableFeatures.deviceBytes() < deviceBudget
                    ? deviceBudget - portableFeatures.deviceBytes() : 0;
                portableScoreReady = portableScores.prepare(static_cast<int>(batchRows), N, dbCount,
                    hostBudget > portableFeatures.hostBytes() + reserved ? hostBudget - portableFeatures.hostBytes() - reserved : 0,
                    remaining, !selection);
                if (!portableScoreReady)
                {
                    if (autoVulkan)
                    {
                        vulkanFallback = "Vulkan scoring resources unavailable; using CPU before computation";
                        return false;
                    }
                    return runtime.fail("gpu_required", "required GPU scoring resources unavailable", "backend");
                }
                batchRows = std::min(batchRows, size_t(portableScores.capacity()));
                portableScores.uploadLibrary(allRecords, *featureReader);
            }
            metrics.maximumBatchTiles = batchRows;
            runtime.metric("scoreModeFast", cfg.scoreMode == ScoreMode::Fast ? 1 : 0);
        }
        if (!templateCuda)
        {
            std::cout << "Feature backend: " << backendName(backends.features)
                      << "; scoring: " << backendName(backends.scoring) << "." << std::endl;
        }
        identifyScorer(backends.scoring == ScoreBackend::Cpu);
        runtime.backends(backendName(backends.features), backendName(backends.scoring));
        if (m_previewWorkspace)
        {
            if (!templateCuda)
            {
                prepareTileCache();
            }
            runtime.metric("previewTileFeaturesReused", reuseTileFeatures ? 1 : 0);
        }
        if (m_selectionOptions.expand && backends.scoring == ScoreBackend::CompatibleCuda)
        {
            return runtime.fail("invalid_argument", "experimental expansion supports CPU and template CUDA scoring");
        }
        std::vector<std::vector<float>> libGrid4x4;
        if (templateCuda && cfg.analyze)
        {
            libGrid4x4.resize(dbCount);
            for (int i = 0; i < dbCount; ++i)
            {
                downsampleGrid(allRecords[i].gridLab, libGrid4x4[i]);
            }
        }
        MatchingBuffers buffers;
        std::vector<float> tileVector;
        std::vector<int> idxs(N);
        std::vector<std::pair<double, int>> scored;
        scored.reserve(N);
        bool hasCandidates = false;
        MatchingBuffers ahead;
        if (m_previewWorkspace)
        {
            candidateKey = featureKey + ":" + db.path() + ":" + std::to_string(libraryVersion) + ":" + std::to_string(N);
            reuseCandidates = m_previewWorkspace->candidates && m_previewWorkspace->candidateKey == candidateKey;
            if (!reuseCandidates)
            {
                workspaceDrops += bool(m_previewWorkspace->candidates);
                m_previewWorkspace->candidates.reset();
                m_previewWorkspace->candidateKey.clear();
                workspaceDrops += bool(m_previewWorkspace->distances);
                m_previewWorkspace->distances.reset();
                m_previewWorkspace->distanceKey.clear();
                const auto entries = static_cast<uint64_t>(totalTiles) * N;
                if (entries > SIZE_MAX)
                {
                    candidateMiss = PreviewCacheMiss::Size;
                }
                else
                {
                    newCandidates = PreviewCacheRows<int>::create(static_cast<size_t>(entries),
                                                                  PreviewCacheKind::Candidates, previewCache, candidateMiss);
                }
            }
            runtime.metric("previewCandidatesReused", reuseCandidates ? 1 : 0);
            if (!distanceKey.empty() && (reuseCandidates || newCandidates))
            {
                if (reuseCandidates)
                {
                    reusedDistances = m_previewWorkspace->distances.get();
                }
                if (!reusedDistances)
                {
                    const auto entries = static_cast<uint64_t>(totalTiles) * N;
                    if (entries <= SIZE_MAX)
                    {
                        // 距离表与旧预览持有的加权评分共同计入评分预算。
                        newDistances = PreviewCacheRows<std::array<float, 5>>::create(static_cast<size_t>(entries),
                            PreviewCacheKind::Scores, previewCache, distanceMiss);
                    }
                    else
                    {
                        distanceMiss = PreviewCacheMiss::Size;
                    }
                }
            }
        }
        std::vector<double> fastSelectionRow(templateCuda && fastScore ? N : 0);
        size_t wideHistoryRows = 0;
        const auto transposeGrid = [](const float *in, float *out)
        {
            for (int i = 0; i < 64; ++i)
            {
                for (int c = 0; c < 3; ++c)
                {
                    out[64 * c + i] = in[3 * i + c];
                }
            }
        };
        FeatureMatrix<float, 192> planarLibrary(trialOptions.planar ? dbCount : 0);
        if (trialOptions.planar)
        {
            for (int i = 0; i < dbCount; ++i)
            {
                transposeGrid(allRecords[i].gridLab.data(), planarLibrary[i].data());
            }
        }
        const auto fastDistance = [&](const MatchingBuffers &batch, size_t tile, int index, size_t position,
                                      const LibraryFeatureStore::Reader::Row &features)
        {
            const auto d = compute::fp32Distances(batch, tile, allRecords[index], features,
                trialOptions.planar ? batch.planar[tile].data() : nullptr,
                trialOptions.planar ? planarLibrary[index].data() : nullptr);
            if (newDistances)
            {
                newDistances->data[position] = d;
            }
            return weightedFastScore(batch, tile, d);
        };
        const size_t cpuWorkspace = scratch + compatible.hostBytes() + portableFeatures.hostBytes();
        const auto fitsCpuScores = [&](size_t rows)
        {
            return cpuWorkspace <= hostBudget && cpuMatchingBufferBytes(rows, N) +
                   checkedMatchProduct(checkedMatchProduct(rows, N), scalarBytes + 2 * sizeof(int)) <= hostBudget - cpuWorkspace;
        };
        if (backends.scoring == ScoreBackend::Cpu && !selection && cfg.threads != 1)
        {
            while (batchRows > 1 && !fitsCpuScores(batchRows))
            {
                batchRows /= 2;
            }
            metrics.maximumBatchTiles = batchRows;
        }
        const bool parallelBase = backends.scoring == ScoreBackend::Cpu && !selection && cfg.threads != 1 &&
                                  batchRows > 1 && fitsCpuScores(batchRows);
        size_t identicalHits = 0;
        double identicalProbeMs = 0;
        auto prepare = [&](int first, int count, MatchingBuffers &buffers)
        {
            if (canceled())
            {
                return runtime.fail("preview_canceled", "preview canceled");
            }
            buffers.resize(count, featBytes, N, templateCuda, cfg.analyze, pipeline, fastScore);
            if (fastScore && (parallelBase || backends.scoring != ScoreBackend::Cpu))
            {
                buffers.fastScores.resize(size_t(count) * N);
            }
            else if (backends.scoring == ScoreBackend::CompatibleCuda || portableScoreReady || parallelBase)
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
            if (trialOptions.reuseTiles)
            {
                identicalHits += detail::identicalTileOwners(target, {cfg.tileW, cfg.tileH}, tilesX, first, count, owners);
                if (cfg.benchmark)
                {
                    identicalProbeMs += Ms(Clock::now() - featureStart).count();
                }
            }
            if (reuseTileFeatures)
            {
                for (int local = 0; local < count; ++local)
                {
                    const auto &row = m_previewWorkspace->tileFeatures->data[first + local];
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
                if (pipeline)
                {
                    workspace->beginBatch(count, first);
                }
                for (int piece = 0; piece < count;)
                {
                    if (canceled())
                    {
                        return runtime.fail("preview_canceled", "preview canceled");
                    }
                    const int limit = std::min(256, count - piece);
                    const int pieceCount = pipeline ? workspace->pieceSize(first + piece, limit) : limit;
                    auto *input = pipeline ? workspace->pipelineInput() : buffers.images.data();
                    if (!pipeline || workspace->needsHostPixels())
                    {
                        featureWorkers.run(
                            pieceCount,
                            [&](size_t local)
                            {
                                const int ti = first + piece + static_cast<int>(local);
                                cv::Mat roi = target(
                                    cv::Rect((ti % tilesX) * cfg.tileW, (ti / tilesX) * cfg.tileH, cfg.tileW, cfg.tileH));
                                cv::Mat resized(featH, featW, CV_8UC3, input + local * featBytes);
                                cv::resize(roi, resized, cv::Size(featW, featH), 0, 0, cv::INTER_LINEAR);
                            });
                    }
                    if (pipeline)
                    {
                        workspace->extract(piece, pieceCount, buffers.lab.data() + piece * 3, allGrid[piece].data(),
                                           allTiny[piece].data(), allEdge.data() + piece, allLBP[piece].data(),
                                           cfg.benchmark ? &metrics.featureTimings : nullptr);
                    }
                    else if (cuda::extractFeaturesRaw(input, pieceCount, featW, featH,
                                                 buffers.lab.data() + piece * 3, allGrid[piece].data(),
                                                 allTiny[piece].data(), allEdge.data() + piece, allLBP[piece].data(),
                                                 workspace.get(), cfg.benchmark ? &metrics.featureTimings : nullptr) < 0)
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
            else if (compatibleFeatures || portableFeatureReady)
            {
                compatibleImages.resize(count);
                featureWorkers.run(count, [&](size_t local)
                {
                    const int ti = first + static_cast<int>(local);
                    const auto roi = target(cv::Rect((ti % tilesX) * cfg.tileW, (ti / tilesX) * cfg.tileH,
                                                    cfg.tileW, cfg.tileH));
                    cv::resize(roi, compatibleImages[local], cv::Size(featW, featH), 0, 0, cv::INTER_LINEAR);
                });
                if (portableFeatureReady)
                {
                    portableFeatures.extract(compatibleImages, compatibleValues, featureWorkers);
                }
                else
                {
                    compatible.extract(compatibleImages, compatibleValues, featureWorkers, {}, &compatibleTimings, first);
                }
                m_compatibleFeatureImages += count;
                for (int local = 0; local < count; ++local)
                {
                    const auto &feature = compatibleValues[local];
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
                featureWorkers.runChunks(count, trialOptions.featureGrain,
                                   [&](size_t local)
                                   {
                                       if (!owners.empty() && owners[local] != static_cast<int>(local))
                                       {
                                           return;
                                       }
                                       using Ns = std::chrono::nanoseconds;
                                       const int ti = first + static_cast<int>(local);
                                       int ty = ti / tilesX, tx = ti % tilesX;
                                       cv::Mat roi =
                                           target(cv::Rect(tx * cfg.tileW, ty * cfg.tileH, cfg.tileW, cfg.tileH));
                                       const bool trial = MOSAICRAFT_TRIAL_CPU_TILES && fastScore;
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
                                       cv::Scalar m = trial ? cpuGridAndMean(lab, allGrid[local].data()) : cv::mean(lab);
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
                std::copy_n(m_previewWorkspace->candidates->data.begin() + candidateOffset, candidateCount,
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
                                        allEdge[local], allLBP[local], tileVector);
                        std::copy(tileVector.begin(), tileVector.end(), row);
                    }
                }
                annIndex->queryBatch(buffers.queries, N, allIndices, queryWorkers, MOSAICRAFT_TRIAL_ANN_ROWS, owners);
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
                    hasCandidates = hasCandidates || index >= 0;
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
        };
        // 扩搜会再次读取当前设备特征；下一批预取不能提前覆盖同一个工作区。
        const bool cpuOverlap = overlap && !cudaEnabled && parallelBase && fitsCpuScores(batchRows * 2);
        const bool gpuOverlap = templateCuda && (cfg.threads == 0 || overlap) && !m_selectionOptions.expand &&
                                hostBudget >= scratch + pinnedBytes &&
                                gpuMatchingBufferBytes(batchRows, featBytes, N, cfg.analyze, pipeline) <=
                                    (hostBudget - scratch - pinnedBytes) / 2;
        const bool prefetch = totalTiles > batchRows && (cpuOverlap || gpuOverlap);
        metrics.matchingPrefetch = prefetch;
        if (cfg.benchmark)
        {
            runtime.metric("featureWorkerSlots", featureWorkers.size());
            runtime.metric("annWorkerSlots", queryWorkers.size());
            runtime.metric("cpuBaseScoreWorkerSlots", parallelBase ? queryWorkers.size() : 0);
            runtime.metric("matchingBatchTiles", batchRows);
            runtime.metric("matchingPrefetch", prefetch);
            runtime.metric("matchingHostBudgetBytes", hostBudget);
            runtime.metric("featureReaderBudgetBytes", readerBudget);
            runtime.metric("neighborCacheSlots", trialOptions.slots);
            runtime.metric("neighborGridFilterBytes", neighborhood.filterBytes());
            runtime.metric("cpuColumnGrid", columnGrid);
        }
        bool preparedNext = false;
        // 池必须在缓冲/prepare 之后创建，错误退出也会先等待预取线程，再销毁它引用的数据。
        std::unique_ptr<WorkerPool> prefetchWorkers;
        if (prefetch)
        {
            prefetchWorkers = std::make_unique<WorkerPool>(1);
            if (cfg.benchmark)
            {
                runtime.metric("matchingPrefetchWorkerSlots", prefetchWorkers->size());
            }
        }
        if (canceled())
        {
            return runtime.fail("preview_canceled", "preview canceled");
        }
        const auto rowsAt = [&](int first)
        {
            const int limit = static_cast<int>(std::min<size_t>(batchRows, totalTiles - first));
            return compatible.targetBatchRows(first, limit);
        };
        if (!prepare(0, rowsAt(0), buffers))
        {
            return false;
        }
        std::cout << "Matching: ordered batches, max " << batchRows << " tiles"
                  << (prefetch ? " (one batch ahead)" : "") << std::endl;
        for (int first = 0; first < totalTiles;)
        {
            const int count = rowsAt(first);
            const int next = first + count;
            const int nextCount = rowsAt(next);
            ++metrics.matchingBatches;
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
            const size_t scoreOffset = static_cast<size_t>(first) * N;
            if (newScores)
            {
                std::copy(allIndices.begin(), allIndices.end(), newScores->indices.begin() + scoreOffset);
            }
            auto selectExperimental = [&](int local, int ti) -> bool
            {
                const auto initial = selection->inspect(ti);
                int queried = N, steps = 0;
                double expansionMs = 0;
                for (const int wanted : {300, 600})
                {
                    if (!m_selectionOptions.expand || wanted <= N || selection->inspect(ti).radius3Candidates >= 3)
                    {
                        continue;
                    }
                    const auto expansionStart = Clock::now();
                    const auto queryStart = Clock::now();
                    const auto ids = annIndex->query(buffers.queries.data() + local * FeatureIndex::kDimension, wanted);
                    expandedIndices.assign(wanted, -1);
                    size_t added = 0;
                    for (const int id : ids)
                    {
                        const int index = annIndex->idToAllRecordsIndex(id);
                        if (index >= 0 && std::abs(allRecords[index].avgL - allTL[local]) <= cfg.lRange &&
                            !selection->contains(index))
                        {
                            expandedIndices[added++] = index;
                        }
                    }
                    metrics.msANNQuery += Ms(Clock::now() - queryStart).count();
                    if (added)
                    {
                        const auto scoreStart = Clock::now();
                        expandedErrors.resize(wanted);
                        if (templateCuda)
                        {
                            auto &extra = *expandedScores[wanted == 300 ? 0 : 1];
                            const bool ok = pipeline
                                ? cuda::scoreDeviceBatch(workspace->deviceView(local, 1), &allTL[local], &allTA[local],
                                    &allTB[local], &allEdge[local], expandedIndices.data(), wanted, gpuLib,
                                    &tileLabW[local], &tileGridW[local], &tileTinyW[local], &tileEdgeW[local],
                                    &tileLbpW[local], 0, expandedErrors.data(), extra)
                                : cuda::scoreBatch(1, &allTL[local], &allTA[local], &allTB[local], allGrid[local].data(),
                                    allTiny[local].data(), &allEdge[local], allLBP[local].data(), expandedIndices.data(),
                                    wanted, gpuLib, &tileLabW[local], &tileGridW[local], &tileTinyW[local],
                                    &tileEdgeW[local], &tileLbpW[local], 0, expandedErrors.data(), nullptr, 32 * 1024, &extra);
                            if (!ok)
                            {
                                return runtime.fail("cuda_execution_failed", "CUDA expansion scoring failed");
                            }
                            metrics.msGPUScore += Ms(Clock::now() - scoreStart).count();
                        }
                        else
                        {
                            featureReader->scoreBatches(expandedIndices.data(), added, false,
                                [&](size_t j, int index, const LibraryFeatureStore::Reader::Row &row)
                            {
                                expandedErrors[j] = cpuBaseScore(buffers, local, allRecords[index], row, 0);
                            });
                            metrics.msCPUScore += Ms(Clock::now() - scoreStart).count();
                        }
                        for (size_t j = 0; j < added; ++j)
                        {
                            selection->add(expandedIndices[j], expandedErrors[j]);
                        }
                    }
                    queried = wanted;
                    ++steps;
                    expansionMs += Ms(Clock::now() - expansionStart).count();
                }
                SelectionDiagnostic diagnostic;
                thread_local std::mt19937 rng(std::random_device{}());
                if (!m_selectionOptions.spatial)
                {
                    neighborhood.prepareTile(bestLibIdx, ti);
                }
                const int chosen = selection->choose(ti, cfg.topNRandom, m_fixedSeed ? seededRng : rng, diagnostic);
                diagnostic.initialCandidates = initial.candidates;
                diagnostic.initialMinimum = initial.minimum;
                diagnostic.initialRadius3Candidates = initial.radius3Candidates;
                diagnostic.queried = queried;
                diagnostic.expansionSteps = steps;
                diagnostic.expansionMs = expansionMs;
                if (m_selectionObserver)
                {
                    (*m_selectionObserver)[ti] = diagnostic;
                }
                if (chosen < 0)
                {
                    ++noCandidateCount;
                    return true;
                }
                bestLibIdx[ti] = chosen;
                hasCandidates = true;
                if (!m_selectionOptions.spatial)
                {
                    neighborhood.recordSelection(chosen);
                }
                return true;
            };
            const auto startPrefetch = [&]()
            {
                if (prefetch && nextCount > 0)
                {
                    preparedNext = false;
                    // 只准备独立批次；候选筛选不读邻域、使用历史或 RNG。
                    prefetchWorkers->start(1, [&, next, nextCount](size_t)
                    {
                        preparedNext = prepare(next, nextCount, ahead);
                    });
                }
            };
            if (templateCuda)
            {
                const auto scoreStart = Clock::now();
                cuda::GpuTimings batchTimings;
                const bool scoredOnGpu = pipeline
                    ? cuda::scoreDeviceBatch(workspace->deviceView(0, count), allTL.data(), allTA.data(), allTB.data(),
                                             allEdge.data(), allIndices.data(), N, gpuLib, tileLabW.data(),
                                             tileGridW.data(), tileTinyW.data(), tileEdgeW.data(), tileLbpW.data(),
                                             scoreUsePenalty, allScores.data(), *scoreWorkspace,
                                             cfg.benchmark ? &batchTimings : nullptr, 256ULL * 1024 * 1024,
                                             fastScore ? buffers.fastScores.data() : nullptr)
                    : cuda::scoreBatch(count, allTL.data(), allTA.data(), allTB.data(), allGrid.data(), allTiny.data(),
                                      allEdge.data(), allLBP.data(), allIndices.data(), N, gpuLib, tileLabW.data(),
                                      tileGridW.data(), tileTinyW.data(), tileEdgeW.data(), tileLbpW.data(),
                                      scoreUsePenalty, allScores.data(), cfg.benchmark ? &batchTimings : nullptr,
                                      256ULL * 1024 * 1024, scoreWorkspace.get(),
                                      fastScore ? buffers.fastScores.data() : nullptr);
                if (!scoredOnGpu)
                {
                    {
                        std::ostringstream detail;
                        detail << "GPU scoring failed; mosaic was not generated.";
                        runtime.fail("cuda_execution_failed", detail.str(), "");
                    }
                    return false;
                }
                metrics.scoreTimings.allocationMs += batchTimings.allocationMs;
                metrics.scoreTimings.uploadMs += batchTimings.uploadMs;
                metrics.scoreTimings.computeMs += batchTimings.computeMs;
                metrics.scoreTimings.downloadMs += batchTimings.downloadMs;
                metrics.scoreTimings.waitMs += batchTimings.waitMs;
                metrics.scoreTimings.eventUploadMs += batchTimings.eventUploadMs;
                metrics.scoreTimings.eventComputeMs += batchTimings.eventComputeMs;
                metrics.scoreTimings.eventDownloadMs += batchTimings.eventDownloadMs;
                metrics.scoreTimings.uploadBytes += batchTimings.uploadBytes;
                metrics.scoreTimings.candidateUploadBytes += batchTimings.candidateUploadBytes;
                metrics.scoreTimings.downloadBytes += batchTimings.downloadBytes;
                metrics.scoreTimings.pinnedBytes = std::max(metrics.scoreTimings.pinnedBytes, batchTimings.pinnedBytes);
                metrics.scoreTimings.peakTemporaryBytes =
                    std::max(metrics.scoreTimings.peakTemporaryBytes, batchTimings.peakTemporaryBytes);
                metrics.msGPUScore += Ms(Clock::now() - scoreStart).count();
                if (newScores && !fastScore)
                {
                    std::copy(allScores.begin(), allScores.end(), newScores->values.begin() + scoreOffset);
                }
                startPrefetch();
                const auto selectionStart = Clock::now();
                if (cfg.analyze)
                {
                    for (int local = 0; local < count; ++local)
                    {
                        downsampleGrid(allGrid[local], tileGrid4x4[local]);
                    }
                }
                for (int local = 0; local < count; ++local)
                {
                    const int ti = first + local;
                    const size_t rowOffset = static_cast<size_t>(local) * static_cast<size_t>(N);
                    const int *indices = &allIndices[rowOffset];
                    double *scores = fastScore ? fastSelectionRow.data() : &allScores[rowOffset];
                    if (fastScore)
                    {
                        const RowHistory history(indices, N, allRecords, scoreUsePenalty);
                        wideHistoryRows += history.wide;
                        for (int j = 0; j < N; ++j)
                        {
                            scores[j] = indices[j] < 0 ? std::numeric_limits<double>::max()
                                : history.combine(buffers.fastScores[rowOffset + j], allRecords[indices[j]].useCount, scoreUsePenalty);
                        }
                        if (newScores)
                        {
                            std::copy_n(scores, N, newScores->values.begin() + scoreOffset + rowOffset);
                        }
                    }
                    if (selection)
                    {
                        selection->clear();
                        for (int j = 0; j < N; ++j)
                        {
                            selection->add(indices[j], scores[j]);
                        }
                        if (!selectExperimental(local, ti))
                        {
                            return false;
                        }
                        continue;
                    }
                    // 统计有效候选数，跳过全为 -1 的 tile
                    rankBound.reset();
                    int validCount = 0;
                    for (int j = 0; j < N; ++j)
                    {
                        if (indices[j] >= 0)
                        {
                            validCount++;
                        }
                    }
                    if (validCount == 0)
                    {
                        noCandidateCount++;
                        continue;
                    }
                    // 频次分级惩罚：1次轻微、2次中等、3+次重度（上限封顶）
                    const auto neighborStart = cfg.benchmark ? Clock::now() : Clock::time_point{};
                    neighborhood.prepareTile(bestLibIdx, ti);
                    for (int j = 0; j < N; ++j)
                    {
                        int libIdx = indices[j];
                        if (libIdx < 0 || libIdx >= static_cast<int>(allRecords.size()))
                        {
                            continue;
                        }
                        neighborhood.applyPenalty(scores[j], libIdx, bound);
                    }
                    // Top-N 随机选取：从前 topN 个最佳候选中随机选择
                    // 8, 8 vs 4, 4 Grid 对比实验（--analyze 模式）
                    if (cfg.benchmark)
                    {
                        metrics.msNeighbor += Ms(Clock::now() - neighborStart).count();
                    }
                    if (cfg.analyze && validCount > 0)
                    {
                        BenchmarkTimer analysisTimer(cfg.benchmark, metrics.msAnalysis);
                        double best4 = 1e30, best8 = 1e30;
                        int best4idx = -1, best8idx = -1;
                        for (int j = 0; j < N; ++j)
                        {
                            if (indices[j] < 0)
                            {
                                continue;
                            }
                            // GPU scores 基于 8x8 grid，4x4 分数 = 原分数 - 8x8 grid项 + 4x4 grid项
                            double grid8d = gridDistance8x8(allGrid[local], allRecords[indices[j]].gridLab, true);
                            double grid4d = gridDistance(tileGrid4x4[local], libGrid4x4[indices[j]]);
                            double score4 = scores[j] - defaultWeights[1] * grid8d + defaultWeights[1] * grid4d;
                            double score8 = scores[j]; // GPU , ,  8, 8
                            if (score4 < best4)
                            {
                                best4 = score4;
                                best4idx = indices[j];
                            }
                            if (score8 < best8)
                            {
                                best8 = score8;
                                best8idx = indices[j];
                            }
                        }
                        if (best4idx >= 0)
                        {
                            grid4Top1++;
                        }
                        if (best8idx >= 0)
                        {
                            grid8Top1++;
                        }
                        if (best4idx != best8idx)
                        {
                            top1Differ++;
                        }
                    }

                    const auto sortStart = cfg.benchmark ? Clock::now() : Clock::time_point{};
                    std::iota(idxs.begin(), idxs.end(), 0);
                    int topN = std::min(cfg.topNRandom, std::min(N, validCount));
                    std::partial_sort(idxs.begin(), idxs.begin() + topN, idxs.end(),
                                      [&](int a, int b)
                                      {
                                          return scores[a] < scores[b];
                                      });
                    if (cfg.benchmark)
                    {
                        metrics.msSort += Ms(Clock::now() - sortStart).count();
                    }
                    thread_local std::mt19937 rng(std::random_device{}());
                    int rankPos = std::uniform_int_distribution<int>(0, topN - 1)(
                        m_fixedSeed ? seededRng : rng); // 随机选取 0-based 索引，存储时转为 rank-1
                    int pick = idxs[rankPos];
                    int chosenLibIdx = indices[pick];
                    bestLibIdx[ti] = chosenLibIdx;
                    rememberDecision(ti, chosenLibIdx, rankPos, topN);
                    // --analyze: 记录每个 tile 的详细匹配数据，用于后续分析报告
                    if (cfg.analyze)
                    {
                        BenchmarkTimer analysisTimer(cfg.benchmark, metrics.msAnalysis);
                        const auto &rec = allRecords[chosenLibIdx];
                        double labD =
                            labDistance(allTL[local], allTA[local], allTB[local], rec.avgL, rec.avgA, rec.avgB);
                        double gridD = gridDistance8x8(allGrid[local], rec.gridLab, true);
                        const auto &features = featureReader->get(chosenLibIdx);
                        const auto *recTiny = features.tinyValid ? &features.tiny : nullptr;
                        const auto *recLBP = features.lbpValid ? &features.lbp : nullptr;
                        double tinyD = recTiny ? tinyMSE(allTiny[local], *recTiny) : 1.0;
                        double edgeD = std::abs(allEdge[local] - rec.edgeDensity);
                        double lbpD = recLBP ? lbpDistance(allLBP[local], *recLBP) : 1.0;
                        double totalW =
                            cfg.labWeight + cfg.gridWeight + cfg.tinyWeight + cfg.edgeWeight + cfg.lbpWeight;
                        double featScore = (cfg.labWeight * labD + cfg.gridWeight * gridD + cfg.tinyWeight * tinyD +
                                            cfg.edgeWeight * edgeD + cfg.lbpWeight * lbpD) /
                                           totalW;
                        analyzeScores.push_back(featScore);
                        worstTiles.remember(featScore, static_cast<int>(analyzeScores.size()) - 1, ti, allTL[local],
                                            allTA[local], allTB[local], allEdge[local], allGrid[local]);
                        analyzeImageIds.push_back(rec.id);
                        analyzeLabD.push_back(labD);
                        analyzeGridD.push_back(gridD);
                        analyzeEdgeD.push_back(edgeD);

                        // Top-K Gap: winner vs true best 的分数差距，衡量随机选取代价
                        double winnerScore = scores[pick];
                        double gap = 0.0;
                        if (validCount >= 2)
                        {
                            if (rankPos == 0) // winner , , ,
                            {
                                gap = scores[idxs[1]] - winnerScore;
                            }
                            else // 未选第一名时，gap 为正
                            {
                                gap = winnerScore - scores[idxs[0]];
                            }
                        }
                        analyzeGaps.push_back(gap);
                        analyzeRanks.push_back(rankPos + 1); // 1-based rank in sorted Top-N

                        // ANN rank: winner 在 ANN 返回列表中的位置 (-1=未找到, 0=Top1)
                        int annRank = -1;
                        for (int j = 0; j < N; ++j)
                        {
                            if (allIndices[static_cast<size_t>(local) * static_cast<size_t>(N) +
                                           static_cast<size_t>(j)] == chosenLibIdx)
                            {
                                annRank = j;
                                break;
                            }
                        }
                        analyzeAnnRanks.push_back(annRank);

                        // 记录 tile 分类（用于自适应权重分析）
                        int cat = 3; // Normal
                        if (allEdge[local] < 0.005)
                        {
                            double lSum = 0, lSq = 0;
                            for (int k = 0; k < 64; ++k)
                            {
                                double lv = allGrid[local][k * 3];
                                lSum += lv;
                                lSq += lv * lv;
                            }
                            double lVar = lSq / 64.0 - (lSum / 64.0) * (lSum / 64.0);
                            if (lVar < 100.0)
                            {
                                cat = 0; // Smooth
                            }
                        }
                        else if (allEdge[local] > 0.01)
                        {
                            cat = 1;
                        } // Edge
                        else
                        {
                            double lbpEnt = 0.0;
                            for (int k = 0; k < 256; ++k)
                            {
                                float v = allLBP[local][k];
                                if (v > 0.0f)
                                {
                                    lbpEnt -= v * std::log2(v);
                                }
                            }
                            if (lbpEnt > 3.0)
                            {
                                cat = 2; // Texture
                            }
                        }
                        analyzeCat.push_back(cat);

                        // Grid 8x8 每个 cell 的 LAB 误差累计，用于分析网格匹配质量
                        for (int ci = 0; ci < 64; ++ci)
                        {
                            int off = ci * 3;
                            double dl = allGrid[local][off] / 255.0 - rec.gridLab[off] / 255.0;
                            double da = allGrid[local][off + 1] / 255.0 - rec.gridLab[off + 1] / 255.0;
                            double db = allGrid[local][off + 2] / 255.0 - rec.gridLab[off + 2] / 255.0;
                            analyzeGridCellSum[ci] += std::sqrt(dl * dl + da * da + db * db);
                        }
                    }
                    if (m_preview && !newScores)
                    {
                        const auto recommendStart = Clock::now();
                        const int limit = std::min(MosaicSelection::recommendationLimit, validCount);
                        // 自动选图已结束。独立排序推荐项，避免改变 Top-N 平分顺序。
                        std::partial_sort(idxs.begin(), idxs.begin() + limit, idxs.end(), [&](int left, int right)
                        {
                            if (indices[left] < 0 || indices[right] < 0)
                            {
                                return indices[left] >= 0;
                            }
                            return std::tie(scores[left], indices[left]) < std::tie(scores[right], indices[right]);
                        });
                        for (int rank = 0; rank < limit; ++rank)
                        {
                            m_preview->recommendations[ti][rank] = allRecords[indices[idxs[rank]]].id;
                        }
                        recommendationSortMs += Ms(Clock::now() - recommendStart).count();
                    }
                    neighborhood.recordSelection(chosenLibIdx);
                }

                metrics.msSelect += Ms(Clock::now() - selectionStart).count();
            }
            else
            {
                const bool gpuScoring = backends.scoring == ScoreBackend::CompatibleCuda || portableScoreReady;
                if (gpuScoring)
                {
                    const auto scoreStart = Clock::now();
                    if (portableScoreReady)
                    {
                        portableScores.score(buffers, count, scoreUsePenalty, allScores.data(),
                                             fastScore ? buffers.fastScores.data() : nullptr);
                    }
                    else
                    {
                        compatibleScore.score(buffers, count, scoreUsePenalty, allScores.data(), &metrics.scoreTimings,
                                              fastScore ? buffers.fastScores.data() : nullptr);
                    }
                    metrics.msGPUScore += Ms(Clock::now() - scoreStart).count();
                    m_compatibleScoreTiles += count;
                }
                const bool preparedFeatures = !gpuScoring && !selection && !reusedDistances && featureReader->capacity() >=
                    std::min(allRecords.size(), allIndices.size());
                if (preparedFeatures)
                {
                    const auto readStart = Clock::now();
                    featureReader->prepare(allIndices);
                    const double readMs = Ms(Clock::now() - readStart).count();
                    metrics.msCPUFeatures += readMs;
                    metrics.msSelect += readMs;
                }
                bool preparedScores = gpuScoring;
                if (parallelBase && (preparedFeatures || reusedDistances))
                {
                    const auto start = Clock::now();
                    queryWorkers.runChunks(count, trialOptions.scoreGrain, [&](size_t local)
                    {
                        const size_t begin = local * N;
                        for (size_t pos = begin; pos < begin + N; ++pos)
                        {
                            const int index = allIndices[pos];
                            if (index < 0)
                            {
                                continue;
                            }
                            if (reusedDistances)
                            {
                                buffers.fastScores[pos] = weightedFastScore(buffers, local, reusedDistances->data[scoreOffset + pos]);
                            }
                            else if (fastScore)
                            {
                                buffers.fastScores[pos] = fastDistance(buffers, local, index, scoreOffset + pos,
                                                                      *featureReader->preparedRow(index));
                            }
                            else
                            {
                                allScores[pos] = cpuBaseScore(buffers, local, allRecords[index],
                                                              *featureReader->preparedRow(index), cfg.usePenalty);
                            }
                        }
                    });
                    preparedScores = true;
                    metrics.msBaseScore += Ms(Clock::now() - start).count();
                }
                startPrefetch();
                const auto selectionStart = Clock::now();
                for (int local = 0; local < count; ++local)
                {
                    const int ti = first + local;
                    const size_t begin = static_cast<size_t>(local) * N;
                    const int *indices = allIndices.data() + begin;
                    if (selection)
                    {
                        selection->clear();
                        if (gpuScoring)
                        {
                            for (int j = 0; j < N; ++j)
                            {
                                if (indices[j] >= 0)
                                {
                                    selection->add(indices[j], allScores[begin + j]);
                                }
                            }
                        }
                        else
                        {
                            featureReader->scoreBatches(indices, N, false,
                                [&](size_t, int index, const LibraryFeatureStore::Reader::Row &row)
                            {
                                selection->add(index, cpuBaseScore(buffers, local, allRecords[index], row, 0));
                            });
                        }
                        if (!selectExperimental(local, ti))
                        {
                            return false;
                        }
                        continue;
                    }
                    rankBound.reset();
                    scored.clear();
                    {
                        BenchmarkTimer neighborTimer(cfg.benchmark, metrics.msNeighbor);
                        neighborhood.prepareTile(bestLibIdx, ti);
                    }
                    std::optional<RowHistory> history;
                    if (fastScore)
                    {
                        history.emplace(indices, N, allRecords, cfg.usePenalty);
                        wideHistoryRows += history->wide;
                    }
                    const auto scoreStart = cfg.benchmark ? Clock::now() : Clock::time_point{};
                    const auto rankCandidate = [&](size_t j, int index, double value)
                    {
                        if (newScores)
                        {
                            newScores->values[scoreOffset + begin + j] = value;
                        }
                        BenchmarkTimer neighborTimer(cfg.benchmark, metrics.msNeighbor);
                        neighborhood.applyPenalty(value, index, bound);
                        scored.push_back({value, index});
                    };
                    if (preparedScores || reusedDistances)
                    {
                        for (int j = 0; j < N; ++j)
                        {
                            const int index = indices[j];
                            if (index >= 0)
                            {
                                rankCandidate(j, index, fastScore
                                    ? history->combine(preparedScores ? buffers.fastScores[begin + j]
                                        : weightedFastScore(buffers, local, reusedDistances->data[scoreOffset + begin + j]),
                                        allRecords[index].useCount, cfg.usePenalty)
                                    : allScores[begin + j]);
                            }
                        }
                    }
                    else
                    {
                        // 扩展候选可能已淘汰本批特征行；实验分支独立处理，不会走到这里。
                        featureReader->scoreBatches(indices, N, preparedFeatures,
                            [&](size_t j, int index, const LibraryFeatureStore::Reader::Row &row)
                        {
                            const auto &record = allRecords[index];
                            rankCandidate(j, index, fastScore
                                ? history->combine(fastDistance(buffers, local, index, scoreOffset + begin + j, row),
                                                   record.useCount, cfg.usePenalty)
                                : cpuBaseScore(buffers, local, record, row, cfg.usePenalty));
                        });
                    }
                    if (cfg.benchmark)
                    {
                        // 候选评分包含原有邻域惩罚；排序和最终选图另计。
                        metrics.msCPUScore += Ms(Clock::now() - scoreStart).count();
                    }
                    if (scored.empty())
                    {
                        noCandidateCount++;
                        continue;
                    }
                    const int scoredCount = static_cast<int>(scored.size());
                    const int topN = std::min(cfg.topNRandom, scoredCount);
                    const int recommended = m_preview && !newScores
                        ? std::min(MosaicSelection::recommendationLimit, scoredCount) : 0;
                    const auto sortStart = cfg.benchmark || recommended > 0 ? Clock::now() : Clock::time_point{};
                    // 分数相同按图库下标排序。共用一个有序前缀，Top-N 和推荐次序保持一致。
                    std::partial_sort(scored.begin(), scored.begin() + std::max(topN, recommended), scored.end());
                    if (cfg.benchmark)
                    {
                        metrics.msSort += Ms(Clock::now() - sortStart).count();
                    }
                    if (recommended > 0)
                    {
                        recommendationSortMs += Ms(Clock::now() - sortStart).count();
                    }
                    thread_local std::mt19937 rng2(std::random_device{}());
                    const int rankPos = std::uniform_int_distribution<int>(0, topN - 1)(m_fixedSeed ? seededRng : rng2);
                    const int pickIdx = scored[rankPos].second;
                    bestLibIdx[ti] = pickIdx;
                    rememberDecision(ti, pickIdx, rankPos, topN);
                    if (cfg.analyze)
                    {
                        BenchmarkTimer analysisTimer(cfg.benchmark, metrics.msAnalysis);
                        const auto &w = allRecords[pickIdx];
                        const auto &winnerFeatures = featureReader->get(pickIdx);

                        // --analyze: 仅记录胜出者的匹配数据，每个 tile 一条记录

                        double wLabD = tileLabW[local] *
                                       labDistance(allTL[local], allTA[local], allTB[local], w.avgL, w.avgA, w.avgB);
                        double wGridD = tileGridW[local] * gridDistance8x8(allGrid[local], w.gridLab, true);
                        double wEdgeD = tileEdgeW[local] * std::abs(allEdge[local] - w.edgeDensity);
                        double wS =
                            wLabD + wGridD + wEdgeD +
                            tileTinyW[local] *
                                (winnerFeatures.tinyValid ? tinyMSE(allTiny[local], winnerFeatures.tiny) : 1.0) +
                            tileLbpW[local] *
                                (winnerFeatures.lbpValid ? lbpDistance(allLBP[local], winnerFeatures.lbp) : 1.0);
                        analyzeScores.push_back(wS);
                        worstTiles.remember(wS, static_cast<int>(analyzeScores.size()) - 1, ti, allTL[local],
                                            allTA[local], allTB[local], allEdge[local], allGrid[local]);
                        analyzeImageIds.push_back(w.id);
                        analyzeLabD.push_back(wLabD);
                        analyzeGridD.push_back(wGridD);
                        analyzeEdgeD.push_back(wEdgeD);
                    }
                    for (int rank = 0; rank < recommended; ++rank)
                    {
                        m_preview->recommendations[ti][rank] = allRecords[scored[rank].second].id;
                    }
                    neighborhood.recordSelection(pickIdx);
                }

                metrics.msSelect += Ms(Clock::now() - selectionStart).count();
            }
            if (prefetch && nextCount > 0)
            {
                prefetchWorkers->wait();
                if (!preparedNext)
                {
                    return false;
                }
            }
            const size_t temporary = featureReader ? featureReader->stats().temporaryPeakBytes : 0;
            metrics.matchingPeakBytes = std::max(metrics.matchingPeakBytes, selectionBytes + planarLibraryBytes + buffers.capacityBytes() + ahead.capacityBytes() +
                                                                temporary + pinnedBytes + compatible.hostBytes() + rankBytes +
                                                                fastSelectionRow.capacity() * sizeof(double) +
                                                                idxs.capacity() * sizeof(int) +
                                                                scored.capacity() * sizeof(std::pair<double, int>) +
                                                                tileVector.capacity() * sizeof(float));
            if (canceled())
            {
                return runtime.fail("preview_canceled", "preview canceled");
            }
            first += count;
            reportMatching(first);
            if (nextCount > 0)
            {
                if (prefetch)
                {
                    std::swap(buffers, ahead);
                }
                else if (!prepare(first, nextCount, buffers))
                {
                    return false;
                }
            }
        }
        if (portableRequested)
        {
            const auto features = portableFeatures.timings(), scoring = portableScores.timings();
            runtime.metric("gpuAllocationMs", features.allocationMs + scoring.allocationMs);
            runtime.metric("gpuUploadMs", features.uploadMs + scoring.uploadMs);
            runtime.metric("gpuComputeWaitMs", features.computeMs + scoring.computeMs);
            runtime.metric("gpuDownloadMs", features.downloadMs + scoring.downloadMs);
            runtime.metric("gpuResidentBytes", double(features.residentBytes + scoring.residentBytes));
            runtime.metric("gpuPeakBufferBytes", double(features.peakResidentBytes + scoring.peakResidentBytes));
            runtime.metric("gpuLibraryResidentBytes", double(portableScores.libraryBytes()));
            runtime.metric("gpuSharedMemoryBytes", portableDevice.integrated
                ? double(features.residentBytes + scoring.residentBytes) : 0);
            runtime.metric("gpuUploadBytes", double(features.uploadBytes + scoring.uploadBytes));
            runtime.metric("gpuDownloadBytes", double(features.downloadBytes + scoring.downloadBytes));
        }
        runtime.metric("wideHistoryRows", static_cast<double>(wideHistoryRows));
        if (cfg.benchmark && trialOptions.reuseTiles)
        {
            runtime.metric("identicalTileHits", identicalHits);
            runtime.metric("identicalTileProbeMs", identicalProbeMs);
        }
        if (templateCuda && cfg.benchmark)
        {
            // 已处理的格数，而非请求的开关：预算不足仍可能使用主机 Canny。
            runtime.metric("deviceCannyTiles", double(metrics.featureTimings.deviceCannyTiles));
        }
        if (featureReader)
        {
            metrics.featureReadStats = featureReader->stats();
        }
        if (compatibleFeatures)
        {
            if (cfg.benchmark)
            {
                runtime.metric("genericFeatureUploadBytes", double(compatibleTimings.gpu.uploadBytes));
                runtime.metric("genericFeatureDownloadBytes", double(compatibleTimings.gpu.downloadBytes));
            }
            std::cout << "\n  Generic CUDA: " << compatibleTimings.images << " images, "
                      << compatibleTimings.batches << " batches; host/device buffers "
                      << compatible.hostBytes() << "/" << compatible.deviceBytes() << " bytes; preprocess "
                      << compatibleTimings.prepareMs << " ms, CPU completion " << compatibleTimings.cpuMs
                      << " ms, device upload/compute/download " << compatibleTimings.gpu.eventUploadMs << "/"
                      << compatibleTimings.gpu.eventComputeMs << "/" << compatibleTimings.gpu.eventDownloadMs
                      << " ms" << std::endl;
        }
        if (backends.scoring == ScoreBackend::CompatibleCuda)
        {
            std::cout << "\n  Compatible CUDA scoring: " << m_compatibleScoreTiles << " tiles; library "
                      << compatibleScore.libraryBytes() << " bytes, combined device temporary "
                      << m_compatibleTemporaryBytes << " bytes; library upload " << metrics.libraryTimings.uploadMs
                      << " ms, score packing/copy " << metrics.scoreTimings.uploadMs + metrics.scoreTimings.downloadMs
                      << " ms, device upload/kernel/download " << metrics.scoreTimings.eventUploadMs << "/"
                      << metrics.scoreTimings.eventComputeMs << "/" << metrics.scoreTimings.eventDownloadMs << " ms"
                      << std::endl;
        }
        if (newScores || newDistances)
        {
            BenchmarkTimer timer(cfg.benchmark, featureVerifyMs);
            const bool verified = sourceVersion == db.featureKey();
            publishScores = newScores && verified;
            publishDistances = newDistances && verified;
            if (!verified)
            {
                scoreMiss = PreviewCacheMiss::SourceVersion;
                distanceMiss = scoreMiss;
            }
        }
        if (!hasCandidates && !m_preview)
        {
            {
                std::ostringstream detail;
                detail << "No candidates within --l-range; increase the brightness range.";
                runtime.fail("no_candidates", detail.str(), "lRange");
            }
            return false;
        }
    } // 索引、缓存、线程池及大批次缓冲在贴图/编码之前释放。
    metrics.matchingWallMs = Ms(Clock::now() - matchingStart).count();
    runtime.metric("matchingMs", metrics.matchingWallMs);
    if (selection || m_matchOnly)
    {
        runtime.metric("selectionBufferBytes", selectionBytes);
    }
    if (m_selectedObserver)
    {
        *m_selectedObserver = bestLibIdx;
    }
    if (selection && noCandidateCount)
    {
        releaseGpuLib();
        return runtime.fail("no_candidates", "experimental selection has tiles without eligible candidates");
    }
    if (m_preview)
    {
        runtime.stage("finalizing");
        std::cout << "[Preview] Preparing the selection grid and reference image..." << std::endl;
        releaseGpuLib();
        m_preview->matchingKey = matchingKey(config);
        m_preview->targetVersion = targetVersion;
        m_preview->libraryVersion = libraryVersion;
        m_preview->dbPath = db.path();
        m_preview->catalog = m_previewWorkspace->catalog;
        const auto editIdentity = preparedKey + ":" + std::to_string(cfg.tileW) + ":" +
                                  std::to_string(cfg.tileH) + ":" + std::to_string(libraryVersion) + ":" + db.path();
        m_preview->editKey = std::to_string(previewFileVersion({editIdentity.begin(), editIdentity.end()}));
        m_preview->columns = tilesX;
        m_preview->rows = tilesY;
        m_preview->featureWidth = featW;
        m_preview->featureHeight = featH;
        const auto state = runtime.snapshot();
        m_preview->featureBackend = state.featureBackend;
        m_preview->scoreBackend = state.scoreBackend;
        m_preview->imageIds.reserve(totalTiles);
        for (int index : bestLibIdx)
        {
            if (index < 0)
            {
                m_preview->imageIds.push_back(-1);
                continue;
            }
            const auto &record = allRecords[index];
            m_preview->imageIds.push_back(record.id);
            if (m_preview->assets.find(record.id) == m_preview->assets.end())
            {
                m_preview->assets.emplace(record.id, previewAsset(record));
            }
        }
        m_preview->indices = std::move(bestLibIdx);
        m_preview->analysis = std::move(diagnostics);
        {
            BenchmarkTimer timer(cfg.benchmark, referenceEncodeMs);
            const double scale = std::min(1.0, 1400.0 / std::max(target.cols, target.rows));
            cv::Mat reference;
            cv::resize(target, reference, {std::max(1, static_cast<int>(target.cols * scale)),
                                          std::max(1, static_cast<int>(target.rows * scale))},
                       0, 0, cv::INTER_AREA);
            cv::imencode(".jpg", reference, m_preview->referenceJpeg, {cv::IMWRITE_JPEG_QUALITY, 85});
        }
        if (canceled())
        {
            return runtime.fail("preview_canceled", "preview canceled");
        }
        if (reusedScores || newScores)
        {
            m_preview->deferRecommendations(reusedScores ? reusedScores : newScores, cfg.neighborWindow, cfg.neighborPenalty);
        }
        if (publishScores)
        {
            m_previewWorkspace->scoreKey = scoreKey(backends);
            m_previewWorkspace->scores = newScores;
        }
        if (newCandidates)
        {
            m_previewWorkspace->candidateKey = std::move(candidateKey);
            m_previewWorkspace->candidates = std::move(newCandidates);
        }
        if (newTileFeatures)
        {
            m_previewWorkspace->tileFeatureKey = std::move(featureKey);
            m_previewWorkspace->tileFeatures = std::move(newTileFeatures);
        }
        if (publishDistances)
        {
            m_previewWorkspace->distanceKey = std::move(distanceKey);
            m_previewWorkspace->distances = std::move(newDistances);
        }
        if (cfg.benchmark)
        {
            const auto &space = *m_previewWorkspace;
            const auto activeScores = reusedScores ? reusedScores : newScores;
            const auto miss = [](PreviewCacheMiss reason, bool hit)
            {
                return static_cast<double>(reason == PreviewCacheMiss::None && !hit ? PreviewCacheMiss::Key : reason);
            };
            runtime.metric("previewCacheTier", static_cast<double>(previewCache.tier));
            runtime.metric("previewCacheBudgetBytes", static_cast<double>(previewCache.totalLimit));
            runtime.metric("previewCacheReservedBytes", static_cast<double>(PreviewCacheReservation::totalBytes()));
            runtime.metric("previewScoresBytes", activeScores ? static_cast<double>(activeScores->bytes()) : 0);
            runtime.metric("previewTileFeaturesBytes", space.tileFeatures ? static_cast<double>(space.tileFeatures->storage.bytes()) : 0);
            runtime.metric("previewCandidatesBytes", space.candidates ? static_cast<double>(space.candidates->storage.bytes()) : 0);
            if (cacheDistances)
            {
                runtime.metric("previewDistancesReused", reusedDistances ? 1 : 0);
                runtime.metric("previewDistancesBytes", space.distances ? static_cast<double>(space.distances->storage.bytes()) : 0);
                if (!reusedScores)
                {
                    runtime.metric("previewDistancesMissReason", miss(distanceMiss, reusedDistances != nullptr));
                }
            }
            runtime.metric("previewScoresMissReason", miss(scoreMiss, bool(reusedScores)));
            if (!reusedScores)
            {
                runtime.metric("previewTileFeaturesMissReason", miss(featureMiss, reuseTileFeatures));
                runtime.metric("previewCandidatesMissReason", miss(candidateMiss, reuseCandidates));
            }
            runtime.metric("previewCacheEvicted", workspaceDrops);
            runtime.metric("previewFeatureSourceVersionMs", featureVersionMs);
            if (newScores)
            {
                runtime.metric("previewFeatureSourceVerifyMs", featureVerifyMs);
            }
            runtime.metric("previewReferenceEncodeMs", referenceEncodeMs);
        }
        runtime.output(tilesX, tilesY, "selection", totalTiles - noCandidateCount, noCandidateCount);
        runtime.metric("totalMs", Ms(Clock::now() - tStart).count());
        runtime.metric("prepareMs", metrics.msPrep);
        runtime.metric("matchingMs", metrics.matchingWallMs);
        runtime.metric("featureMs", metrics.msFeat);
        if (metrics.opResizeNs > 0)
        {
            runtime.metric("cpuLabConvertWorkerMs", metrics.opLabNs / 1e6);
            runtime.metric("cpuGridMeanWorkerMs", metrics.opGridNs / 1e6);
        }
        runtime.metric("annQueryMs", metrics.msANNQuery);
        runtime.metric("selectionMs", metrics.msSelect);
        runtime.metric("matchingPrefetch", metrics.matchingPrefetch ? 1 : 0);
        runtime.metric("previewScoresReused", reusedScores ? 1 : 0);
        runtime.metric("recommendationSortMs", recommendationSortMs);
        return true;
    }
    if (m_matchOnly)
    {
        // 特征研究止于选图；不读取素材像素、不生成输出，也不累计图库使用次数。
        releaseGpuLib();
        const int selected = static_cast<int>(std::count_if(bestLibIdx.begin(), bestLibIdx.end(), [](int index)
        {
            return index >= 0;
        }));
        runtime.output(tilesX, tilesY, "selection", selected, totalTiles - selected);
        runtime.metric("totalMs", Ms(Clock::now() - tStart).count());
        runtime.metric("matchingMs", metrics.matchingWallMs);
        runtime.metric("featureMs", metrics.msFeat);
        if (metrics.opResizeNs > 0)
        {
            runtime.metric("cpuLabConvertWorkerMs", metrics.opLabNs / 1e6);
            runtime.metric("cpuGridMeanWorkerMs", metrics.opGridNs / 1e6);
        }
        runtime.metric("annQueryMs", metrics.msANNQuery);
        runtime.metric("selectionMs", metrics.msSelect);
        runtime.metric("matchingBufferPeakBytes", metrics.matchingPeakBytes);
        runtime.metric("featureCachePeakBytes", metrics.featureReadStats.peakBytes);
        runtime.metric("featureCacheEvictions", metrics.featureReadStats.evictions);
        runtime.metric("featureSqlRows", metrics.featureReadStats.sourceReads + metrics.libraryReadStats.sourceReads);
        runtime.metric("featureSqlMs", metrics.featureReadStats.sqliteMs + metrics.libraryReadStats.sqliteMs);
        runtime.metric("deviceTemporaryBytes", m_compatibleTemporaryBytes);
        runtime.stage("finalizing");
        return selected == totalTiles || runtime.fail("no_candidates", "some tiles have no eligible candidates");
    }
    std::cout << " done" << std::endl;
    if (templateCuda && cfg.adaptiveWeights)
    {
        std::sort(edgeDistribution.begin(), edgeDistribution.end());
        std::sort(entropyDistribution.begin(), entropyDistribution.end());
        auto pct = [](const auto &values, double p)
        {
            return values[std::min(values.size() - 1, static_cast<size_t>(p * values.size()))];
        };
        std::cout << "  Edge: P50=" << std::fixed << std::setprecision(3) << pct(edgeDistribution, 0.50)
                  << " P90=" << pct(edgeDistribution, 0.90) << " P95=" << pct(edgeDistribution, 0.95)
                  << " P99=" << pct(edgeDistribution, 0.99) << "\n"
                  << "  LBP: P50=" << std::setprecision(2) << pct(entropyDistribution, 0.50)
                  << " P90=" << pct(entropyDistribution, 0.90) << " P95=" << pct(entropyDistribution, 0.95)
                  << " P99=" << pct(entropyDistribution, 0.99) << "\n"
                  << "  Class: S=" << adaptiveSmoothCount << " E=" << adaptiveEdgeCount << " T=" << adaptiveTextureCount
                  << " N=" << adaptiveNormalCount << "\n";
    }
    std::vector<double>().swap(edgeDistribution);
    std::vector<double>().swap(entropyDistribution);
    if (templateCuda && cfg.analyze && totalTiles > noCandidateCount)
    {
        std::cout << "  Grid 8x8 experiment: Top1 differ=" << top1Differ << "/" << totalTiles - noCandidateCount
                  << "\n";
    }
    cntGrid = cntTiny = cntEdge = cntLBP = totalTiles;
    if (noCandidateCount)
    {
        std::cout << "  " << noCandidateCount << " tiles had no candidates\n";
        runtime.emit("warning", "no_candidates", "some tiles had no candidates and retained the existing background",
                     "lRange", {}, noCandidateCount);
    }
    if (!cfg.analyze && cfg.overlayStrength == 0 && cfg.outputMode != OutputMode::Html)
    {
        target.release();
    }

    releaseGpuLib();
    const bool outputOk = cfg.outputMode == OutputMode::Html
                              ? writeHtmlProject(cfg, outputPath, targetPath, tilesX, tilesY, allRecords, bestLibIdx,
                                                 metrics.outputStats, runtime)
                              : writeIndexedMosaicOutput(outputConfig, outputPlan, allRecords, bestLibIdx, adjustColor,
                                                         metrics.outputStats, target, &runtime);
    if (!outputOk)
    {
        return false;
    }
    matched = metrics.outputStats.matched;
    loadFail = metrics.outputStats.failed;
    metrics.msPlace = metrics.outputStats.placementMs;
    metrics.msEncode = metrics.outputStats.encodingMs;
    std::cout << "Mosaic saved: " << metrics.outputStats.path << " (" << matched << " / " << totalTiles
              << " tiles, loadFail=" << loadFail << ")" << std::endl;
    if (!metrics.outputStats.previewPath.empty())
    {
        std::cout << "Preview saved: " << metrics.outputStats.previewPath << std::endl;
    }
    if (metrics.outputStats.failed > 0)
    {
        runtime.emit("warning", "output_tile_missing",
                     "Some output tiles could not be loaded; background was retained.", {}, {},
                     metrics.outputStats.failed);
    }
    // 修正特征计数器：各路径可能在 return 前未完整设置
    if (cntEdge + cntMissEdge == 0)
    {
        cntEdge = totalTiles;
        cntMissEdge = 0;
    }
    if (cntGrid + cntMissGrid == 0)
    {
        cntGrid = totalTiles;
        cntMissGrid = 0;
    }
    if (cntTiny + cntMissTiny == 0)
    {
        cntTiny = totalTiles;
        cntMissTiny = 0;
    }
    if (cntLBP + cntMissLBP == 0)
    {
        cntLBP = totalTiles;
        cntMissLBP = 0;
    }
    std::cout << "  Features used:"
              << " grid=" << cntGrid << "/" << (cntGrid + cntMissGrid) << " tiny=" << cntTiny << "/"
              << (cntTiny + cntMissTiny) << " edge=" << cntEdge << "/" << (cntEdge + cntMissEdge) << " lbp=" << cntLBP
              << "/" << (cntLBP + cntMissLBP) << std::endl;

    // 根据扩展名与 --format 自动切换或保持原路径格式一致
    {
        BenchmarkTimer analysisTimer(cfg.benchmark, metrics.msAnalysis);
        runAnalysis(metrics.outputStats.path);
        if (cfg.outputMode == OutputMode::Html)
        {
            finalizeHtmlProject(outputPath, runtime);
        }
    }

    releaseGpuLib();

#ifdef _WIN32
#endif

    // 运行分析报告（如有 --analyze）
    const double totalMs = Ms(Clock::now() - tStart).count();
    runtime.metric("totalMs", totalMs);
    if (cfg.benchmark)
    {
        runtime.metric("threadsRequested", cfg.threads);
        detail::reportMosaicBenchmark(metrics, {outputConfig, totalTiles, N, m_compatibleTemporaryBytes, totalMs},
                                      runtime);
        runtime.metric("annLoadMs", metrics.msANNLoad);
        runtime.metric("annBuildMs", metrics.msANNBuild);
        runtime.metric("cpuScoreMs", metrics.msCPUScore);
        runtime.metric("batchBaseScoreMs", metrics.msBaseScore);
        runtime.metric("gpuScoreMs", metrics.msGPUScore);
        runtime.metric("neighborMs", metrics.msNeighbor);
        runtime.metric("prepareMs", metrics.msPrep);
        runtime.metric("neighborCandidates", static_cast<double>(neighborCounters.candidates));
        runtime.metric("neighborGridCacheHits", static_cast<double>(neighborCounters.hits));
        runtime.metric("neighborCacheReplacements", static_cast<double>(neighborCounters.replacements));
        runtime.metric("neighborGridDistances", static_cast<double>(neighborCounters.distances));
        runtime.metric("neighborGridEarlyExits", static_cast<double>(neighborCounters.earlyExits));
        runtime.metric("neighborPruned", static_cast<double>(neighborCounters.pruned));
        runtime.metric("sortMs", metrics.msSort);
        runtime.metric("matchingMs", metrics.matchingWallMs);
        runtime.metric("featureMs", metrics.msFeat);
        runtime.metric("annQueryMs", metrics.msANNQuery);
        runtime.metric("selectionMs", metrics.msSelect);
        if (cfg.outputMode != OutputMode::Image)
        {
            runtime.metric("encodingMs", metrics.msEncode); // Preserve the legacy key outside image mode.
        }
        if (cfg.outputMode == OutputMode::Html)
        {
            runtime.metric("placementMs", metrics.msPlace);
        }
        runtime.metric("analysisMs", metrics.msAnalysis);
        runtime.metric("matchingBufferPeakBytes", metrics.matchingPeakBytes);
        runtime.metric("featureCachePeakBytes", metrics.featureReadStats.peakBytes);
        runtime.metric("featureCacheEvictions", metrics.featureReadStats.evictions);
        runtime.metric("featureSqlRows", metrics.featureReadStats.sourceReads + metrics.libraryReadStats.sourceReads);
        runtime.metric("featureSqlMs", metrics.featureReadStats.sqliteMs + metrics.libraryReadStats.sqliteMs);
        runtime.metric("deviceTemporaryBytes", m_compatibleTemporaryBytes);
    }
    runtime.stage("finalizing");
    return true;
}

} // namespace mosaicraft
