#include "MosaicEngine.h"
#include "MosaicGeneration.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "MosaicSelection.h"
#include "core/app/RequestValidation.h"
#include "core/runtime/RuntimeContext.h"
#include "core/runtime/platform/UnicodeIO.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <locale>
#include <random>
#include <sstream>
#include <stdexcept>

namespace mosaicraft
{
MatchingLimits hostMatchingLimits()
{
    MatchingLimits limits;
    const auto memory = desktopMemorySample();
    const auto available = std::min<uint64_t>(SIZE_MAX, hostMemoryHeadroom(memory.total, memory.available));
    const size_t extra = available / 4;
    // 匹配工作区和图库特征同时存活，显式限额下两份默认工作区也不能超过进程余量。
    limits.hostBytes = std::max(limits.hostBytes, extra / 3);
    limits.featureBytes = std::max(limits.featureBytes, extra - extra / 3);
    if (memory.programLimit && limits.hostBytes + limits.featureBytes > available)
    {
        limits.hostBytes = available / 2;
        limits.featureBytes = available - limits.hostBytes;
    }
    return limits;
}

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
    if (!selection.targetVersion || previewPathVersion(targetPath) != selection.targetVersion)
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

    Generation generation(*this, targetPath, dbPath, outputPath, config, runtime, vulkanFallback, validated, cfg);
    return generation.run();
}
} // namespace mosaicraft
