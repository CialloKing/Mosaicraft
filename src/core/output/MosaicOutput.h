#pragma once
#include "core/image/TargetImage.h"

#include "core/output/avif/AvifWriter.h"
#include "core/library/storage/Database.h"
#include "core/mosaic/MosaicEngine.h"
#include "OutputPlan.h"
#include "core/output/writers/ParallelPngWriter.h"
#include <cstdint>
#include <opencv2/core.hpp>
#include <vector>

namespace mosaicraft
{

struct HostMemorySample;

struct OutputBudget
{
    uint64_t rawBytes, rowBytes, batchBytes, streamBytes;
    size_t cacheBytes;
    int rgbRows;
    bool stream;
    ParallelPngPlan png;
    uint64_t availableBytes = 0;
    size_t jxlBytes = 0;
    unsigned jxlThreads = 0;
    bool fits = true;
    AvifGridPlan avif;
};

struct VerifiedOutputTile
{
    int id = 0;
    cv::Mat pixels;
};

unsigned outputThreadLimit(const MosaicEngine::Config &config, const detail::OutputPlan &plan);

OutputBudget outputBudget(const MosaicEngine::Config &config, const detail::OutputPlan &plan,
                          uint64_t referenceBytes, uint64_t overlayWorkingBytes, uint64_t reusableTiles = 0);

OutputBudget outputBudget(const MosaicEngine::Config &config, const detail::OutputPlan &plan,
                          uint64_t referenceBytes, uint64_t overlayWorkingBytes, uint64_t reusableTiles,
                          HostMemorySample sample, uint64_t residentBytes = 0,
                          std::optional<bool> repeatedMaterials = std::nullopt);
std::string outputMemoryError(const detail::OutputPlan &plan, const OutputBudget &budget);

size_t outputCacheBudget(uint64_t total, uint64_t available, uint64_t writerBytes, uint64_t tileBytes,
                         uint64_t reusableTiles);

struct OutputStats
{
    AvifOutputStats avif;
    int matched = 0;
    int failed = 0;
    double placementMs = 0;
    double encodingMs = 0;
    double previewMs = 0; // 包含在 encodingMs 中，不能再次加入总耗时。
    double loadingMs = 0; // 工作线程耗时之和，不计入墙钟总和。
    double decodeMs = 0, resizeMs = 0; // Owner-only worker time, excluding cache waits.
    double colorMs = 0, codecMs = 0;
    double overlaySamplingMs = 0, overlayBlendMs = 0; // 工作线程耗时之和。
    uint64_t overlayReferenceBytes = 0, overlayWorkingBytes = 0; // 后者为工作线程临时缓冲预算。
    double producerWaitMs = 0, consumerWaitMs = 0;
    size_t cacheHits = 0, cacheDecodes = 0, cachePeakBytes = 0, cacheSharedLoads = 0;
    size_t cacheEvictions = 0, cacheBudgetBytes = 0, cacheFinalBudgetBytes = 0;
    double cacheLockWaitMs = 0;
    size_t workerSlots = 0, pngWorkerSlots = 0;
    uint64_t pngBufferBytes = 0;
    bool rowCodec = false, rowColorConversion = false, parallelStream = false;
    std::string path;
    std::string previewPath;
};

bool writeMosaicOutput(const MosaicEngine::Config &config, const std::string &path, int tilesX, int tilesY, int tileW,
                       int tileH, const std::vector<ImageRecord> &records, const std::vector<int> &selected,
                       OutputStats &stats,
                       const TargetImage &target = cv::Mat(), RuntimeContext *runtime = nullptr);

// 选择结果保存图库下标；输出引用图库记录，不再为每个 tile 复制路径和 Grid。
bool writeIndexedMosaicOutput(const MosaicEngine::Config &config, const std::string &path, int tilesX, int tilesY,
                              int tileW, int tileH, const std::vector<ImageRecord> &library,
                              const std::vector<int> &selected,
                              OutputStats &stats,
                              const TargetImage &target = cv::Mat(), RuntimeContext *runtime = nullptr,
                              std::vector<VerifiedOutputTile> verifiedTiles = {});

bool writeIndexedMosaicOutput(const MosaicEngine::Config &config, const detail::OutputPlan &plan,
                              const std::vector<ImageRecord> &library, const std::vector<int> &selected,
                              OutputStats &stats,
                              const TargetImage &target = cv::Mat(), RuntimeContext *runtime = nullptr);

bool writeLibraryGridOutput(const MosaicEngine::Config &config, const detail::OutputPlan &plan,
                            const std::vector<ImageRecord> &ordered, OutputStats &stats, RuntimeContext &runtime);

} // namespace mosaicraft
