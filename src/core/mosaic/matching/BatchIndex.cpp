#include "BatchWork.h"
#include "core/features/FeatureUtils.h"
#include "core/preview/PreviewEvaluation.h"
#include "core/runtime/RuntimeContext.h"
#include "core/runtime/platform/UnicodeIO.h"
#include <algorithm>
#include <filesystem>
#include <iostream>
#include <memory>
#include <utility>

namespace mosaicraft
{
bool MosaicEngine::Generation::prepareBatchIndex(Database &db, BatchIndex &index)
{
    const auto preparationEnd = Clock::now();
    metrics.msPrep = Ms(preparationEnd - tStart).count();
    runtime.stage("building_index");
    if (canceled())
    {
        return runtime.fail("preview_canceled", "preview canceled");
    }
    if (engine.m_preview)
    {
        std::cout << "[Preview] Preparing the ANN index..." << std::endl;
    }
    const bool reuseIndex = engine.m_previewWorkspace && engine.m_previewWorkspace->index &&
                            engine.m_previewWorkspace->libraryFeatureKey == db.featureKey() && !includeUseCounts;
    auto &annIndex = index.ann;
    annIndex = reuseIndex ? engine.m_previewWorkspace->index : std::make_shared<FeatureIndex>();
    const auto annDirectory = u8path(db.path()).parent_path() / "index";
    const auto annPath = pathToUtf8(annDirectory / "lib.ann196");
    // Only CPU and CUDA sessions were qualified; portable backends keep their original preview behavior.
    auto *indexSession = portableRequested ? nullptr : engine.m_indexSession;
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
    bool loaded = (reuseIndex && !indexSession) ||
                  annIndex->load(annPath, FeatureIndex::kDimension, allRecords, retainIndex ? &hotIndex : nullptr,
                                 cfg.benchmark ? &indexTimes : nullptr);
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
        std::cout << "  building ANN index (196 dimensions)..." << (engine.m_preview ? "\n" : "") << std::flush;
        if (!annIndex->build(allRecords, &runtime))
        {
            releaseGpuLib();
            return runtime.fail("library_unavailable", "ANN index could not be built", "dbPath", dbPath);
        }
        std::error_code indexError;
        if (!engine.m_preview)
        {
            runtime.stage("saving_index");
            std::filesystem::create_directories(annDirectory, indexError);
            if (indexError || !annIndex->save(annPath))
            {
                runtime.emit("warning", "feature_cache_failed", "ANN cache could not be saved.", "dbPath", annPath);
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
    if (engine.m_previewWorkspace)
    {
        // 196 维索引按图库代际复用；超大图库仍沿用单次匹配的内存模型。
        if (!engine.m_previewWorkspace->catalog || engine.m_previewWorkspace->libraryPath != db.path() ||
            engine.m_previewWorkspace->libraryVersion != libraryVersion)
        {
            engine.m_previewWorkspace->catalog = makePreviewCatalog(allRecords);
        }
        engine.m_previewWorkspace->index = dbCount <= 100000 ? annIndex : nullptr;
        engine.m_previewWorkspace->libraryPath = db.path();
        engine.m_previewWorkspace->libraryVersion = libraryVersion;
        engine.m_previewWorkspace->libraryFeatureKey = db.featureKey();
        runtime.metric("previewIndexReused", indexSession ? hotIndex : reuseIndex);
    }
    runtime.stage("matching");
    if (engine.m_preview)
    {
        reportMatching(0);
    }
    if (!templateCuda && static_cast<size_t>(dbCount) > readerBudget / LibraryFeatureStore::Reader::rowBytes)
    {
        // ANN 保留量会压缩读缓存，批次必须随实际预算下降才能在评分前固定所有候选。
        batchRows = std::min(batchRows, std::max<size_t>(1, readerBudget / LibraryFeatureStore::Reader::rowBytes / N));
    }
    index.retained = retainIndex ? indexSession : nullptr;
    index.readerBudget = readerBudget;
    return true;
}
} // namespace mosaicraft
