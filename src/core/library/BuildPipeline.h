#pragma once

#include "BuildService.h"
#include "core/runtime/BenchmarkTimer.h"
#include "core/normalize/crop/CudaCropPipeline.h"
#include "core/library/storage/Database.h"
#include "core/features/FeatureExtractor.h"
#include "core/runtime/HostMemory.h"
#include "core/normalize/ImageNormalizer.h"
#include "LibraryColorOrder.h"
#include "core/normalize/NormalizeService.h"
#include "core/normalize/crop/SmartCropSession.h"
#include "compute/ComputeBackend.h"
#include "compute/cuda/CudaBackend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <vector>

namespace mosaicraft::build_detail
{
struct AppendBenchmark
{
    ImageNormalizer::LibraryTimings normalization;
    BenchmarkSample hash, sql, batchDedup, transaction, blobWrite, commit, producerWait, consumerWait;
    size_t sqlHits = 0, batchDuplicates = 0, normalizeSlots = 0, featureSlots = 0;

    void report(RuntimeContext &runtime, int threads) const;
};

inline std::string hashMatForBuild(const cv::Mat& mat)
{
    if (mat.empty()) return "0";
    const uint8_t* data = mat.data;
    const std::size_t len = mat.total() * mat.elemSize();

    constexpr std::uint64_t FNV_OFFSET = 14695981039346656037ULL;
    constexpr std::uint64_t FNV_PRIME  = 1099511628211ULL;

    std::uint64_t hash = FNV_OFFSET;
    for (std::size_t i = 0; i < len; ++i)
    {
        hash ^= static_cast<std::uint64_t>(data[i]);
        hash *= FNV_PRIME;
    }
    return std::to_string(hash);
}

struct BuildPipeline
{
    // Inputs and resources owned by runBuild. Both extraction paths finish before it returns.
    const BuildRequest &request;
    RuntimeContext &runtime;
    Database &db;
    const std::string &dbPath;
    BuildVisuals &visuals;
    const std::vector<std::string> &files;
    std::vector<std::string> &outPaths;
    std::vector<uint8_t> &okFlags;
    ImageNormalizer &normalizer;
    std::optional<LibraryIngest> &ingest;
    SmartCropSessions &cropSessions;
    const bool inputIsOutput;
    const cv::Size requestedSize;
    const bool useDualCrop;

    using Clock = std::chrono::steady_clock;
    const Clock::time_point tNormStart;
    Clock::time_point tNormEnd = tNormStart;
    Clock::time_point tGpuStart = tNormStart;
    Clock::duration batchNormalization{};
    std::optional<SmartCropSession> &smartCrop = cropSessions.primary;

    std::atomic<int> normDone{0};
    std::atomic<int> normalizationProcessed{0};
    int normThreads = normalizationWorkerCount(request.threads);

    AppendBenchmark benchmark{};
    AppendBenchmark *profile = request.benchmark ? &benchmark : nullptr;
    std::mutex singleWorkerBudget{};

    struct NormItem
    {
        cv::Mat img;
        size_t index;
    };
    std::queue<NormItem> normQueue{};
    std::mutex queueMtx{};
    std::condition_variable queueCV{};
    std::condition_variable queueFullCV{};
    const size_t pixelsPerImage = static_cast<size_t>(request.normalizeWidth) * request.normalizeHeight * 3;
    // 上传批次受预分配的 CUDA 模板容量约束，解码队列按实测主机余量独立限流。
    const size_t templatePixelBudget = hostBufferBudget(16);
    const size_t gpuBatch = std::clamp<size_t>(templatePixelBudget / std::max<size_t>(1, pixelsPerImage), 1, 256);
    const size_t normalizedQueueBudget = hostBufferBudget(8);
    const size_t queueLimit = std::max(gpuBatch, std::min(files.size(), normalizedQueueBudget / pixelsPerImage));
    std::atomic<bool> normPhaseDone{false};
    std::atomic<int> gpuDone{0};

    ImageNormalizer::StandaloneTimings cropTimings{};
    bool useCropSchedule = useDualCrop;
#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
    detail::CudaCropSchedule cropSchedule{};
    int cropThreadBudget = 0;
#endif
    bool usedCompatibleFeatures = false;
    int inserted = 0;
    int skipped = 0;
    std::exception_ptr normalizationError{};

    ServiceResult run(const std::string &outputDir, Clock::time_point commandStart, bool hasPreencodeOutput);

private:
    std::optional<ServiceResult> runTemplateQueue(bool gpuOk, bool autoFeatures, FeatureExtractor &extractor);
    std::optional<ServiceResult> runOrderedBatches(const compute::Device &portableDevice, bool &portableRequested,
                                                   bool autoFeatures, bool autoVulkan, const cuda::CudaAvailability &preflight);

    bool publishBatch(const std::vector<ImageRecord *> &records);
    void completeNormalization(size_t index, bool saved);
    bool normalizeOne(size_t index, cv::Mat *pixels, ImageNormalizer::LibraryTimings *timings = nullptr);
    void runCropSchedule(std::function<void(size_t, cv::Mat)> consume, const std::function<void()> &checkCanceled);
    std::string pixelHash(const cv::Mat &image);
    bool isDuplicate(const std::string &hash, std::set<std::string> &pendingHashes);
    bool writeImage(const ImageRecord &record, const TextureFeatures &texture);
    bool commitBatch();
};
} // namespace mosaicraft::build_detail
