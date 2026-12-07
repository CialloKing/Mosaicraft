#pragma once

#include "CudaCropCache.h"
#include "CudaCropTuning.h"
#include "NormalizeService.h"
#include "SmartCrop.h"

#include <string_view>
#include <vector>

namespace mosaicraft
{
class SmartCropSession;
}

namespace mosaicraft::detail
{
inline constexpr std::size_t kCudaCropDefaultQueueBytes = 256ull * 1024 * 1024;
inline constexpr std::size_t kCudaCropLargeQueueBytes = 4 * kCudaCropDefaultQueueBytes;

bool canPreencodeCropOutput(std::string_view path, std::size_t pixelBytes, const LibraryEncodingOptions &encoding);
bool isPngCropInput(std::string_view path);

struct CudaCropPipelinePolicy
{
    std::function<CudaCropMemory()> memory;
    std::function<bool()> primaryUsesCuda;
    std::function<void(std::size_t)> release;
    std::function<void(bool)> deferPrimaryFault;
    std::function<void()> retryPrimary;
    std::function<void(const SmartCropError &)> stopCuda;
    std::function<void()> checkCanceled;
    std::uint64_t extraSessionBytes = 0;
    std::function<std::uint64_t(std::size_t)> reusableInputBytes;
    bool sampleIsolatedMemory = false;
    bool largeFusedInput = false;
    std::function<void()> serializePrimaryModels;
};

struct CudaCropPipelineStats
{
    int peak = 0, limit = 1;
    std::size_t memoryThrottles = 0, retries = 0, deviceFaults = 0;
    std::size_t memoryExclusiveImages = 0;
    std::size_t hostExclusiveImages = 0;
    double memoryWaitMs = 0;
    uint64_t peakReservedBytes = 0;
    int peakResident = 0;
    std::size_t memoryAdmitted = 0, memoryDenied = 0;
    std::size_t preencodedImages = 0;
    double preencodeMs = 0;
    double writerBackpressureMs = 0;
    std::size_t memoryBypasses = 0, coldAdmissions = 0, shapeChanges = 0, isolatedMemorySamples = 0;
    std::uint64_t largestIsolatedGrowth = 0, largestColdGrowth = 0, peakReusedInputBytes = 0;
    std::array<std::size_t, kCudaCropMaxSessions> laneImages{};
    std::array<double, kCudaCropMaxSessions + 1> activeSeconds{};
};

struct CudaCropLibraryOutput
{
    const LibraryEncodingOptions &encoding;
    std::function<void(std::size_t, cv::Mat)> accept;
    std::size_t encodeWorkers = 0;
    bool parallelPngReads = false;
};

void runCudaCropPipeline(std::vector<ImageNormalizer> &normalizers, std::size_t count,
                         const std::function<NormalizePaths(std::size_t)> &paths, const std::function<void(bool)> &complete,
                         ImageNormalizer::StandaloneTimings &timings, const CudaCropPipelinePolicy &policy,
                         CudaCropPipelineStats &stats, CudaCropTuner *tuner = nullptr,
                         std::size_t queueBytes = kCudaCropDefaultQueueBytes,
                         const CudaCropLibraryOutput *library = nullptr);

#if MOSAICRAFT_SMART_CROP_CUTLASS && defined(_WIN32)
class CudaCropSchedule
{
public:
    CudaCropSchedule() = default;
    CudaCropSchedule(const CudaCropSchedule &) = delete;
    CudaCropSchedule &operator=(const CudaCropSchedule &) = delete;
    void configure(const BuildRequest &request, SmartCropSession &session, std::size_t count, int threads,
                   uint64_t featureReserve = 0, bool hasPreencodeOutput = false, bool allPngInputs = false);
    int sessions() const
    {
        return m_sessions;
    }
    int encodeWorkers() const
    {
        return m_encodeWorkers;
    }
    int modelWorkers() const
    {
        return m_overlapModels ? m_sessions : 0;
    }
    bool parallelPngReads() const
    {
        return m_parallelPngReads;
    }
    bool usesPipeline() const
    {
        return m_sessions > 1 || m_singlePipeline;
    }
    void run(const BuildRequest &request, SmartCropSession &session, std::size_t count,
             const std::function<NormalizePaths(std::size_t)> &paths, const std::function<void(bool)> &complete,
             ImageNormalizer::StandaloneTimings &timings, const std::function<void()> &checkCanceled,
             const CudaCropLibraryOutput *library = nullptr);
    void report(RuntimeContext &runtime, const ImageNormalizer::StandaloneTimings &timings) const;
    void save() const;
    bool limited() const
    {
        return m_stats.retries || m_stats.memoryThrottles;
    }

private:
    int m_sessions = 1, m_requested = 0, m_encodeWorkers = 0;
    bool m_singlePipeline = false;
    bool m_overlapModels = false;
    bool m_parallelPngReads = false;
    uint64_t m_featureReserve = 0;
    uint64_t m_precisionWeightReserve = 0;
    std::size_t m_queueBytes = kCudaCropDefaultQueueBytes;
    CudaCropPipelineStats m_stats;
    std::optional<CudaCropCache> m_cache;
    std::optional<CudaCropTuner> m_tuner;
};
#endif
}
