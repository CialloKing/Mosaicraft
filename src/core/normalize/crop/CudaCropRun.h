#pragma once

#include "CudaCropPipeline.h"
#include "core/runtime/HostMemory.h"
#include "core/runtime/WorkerPool.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <vector>

namespace mosaicraft::detail
{
// The caller owns the normalizers and callbacks. A run joins its workers before releasing the queue.
class CudaCropRun
{
  public:
    CudaCropRun(std::vector<ImageNormalizer> &normalizers, std::size_t count,
                const std::function<NormalizePaths(std::size_t)> &paths, const std::function<void(bool)> &complete,
                ImageNormalizer::StandaloneTimings &timings, const CudaCropPipelinePolicy &policy,
                CudaCropPipelineStats &stats, CudaCropTuner *tuner, std::size_t queueBytes,
                const CudaCropLibraryOutput *library);
    void run();

  private:
    using Clock = CudaCropTuner::Clock;
    enum class State
    {
        Waiting,
        Running,
        Encoding,
        Done
    };
    struct Work
    {
        NormalizePaths paths;
        ImageNormalizer::PreparedImage image;
        std::exception_ptr error;
        std::size_t index = 0, bytes = 0;
        std::uint64_t pixels = 0;
        State state = State::Waiting;
        bool ok = false, exclusive = false, retry = false, cuda = false, triedEncode = false;
        Clock::time_point memoryWaitStart{};
        std::array<std::size_t, kCudaCropMaxSessions> deniedAt{};
        std::size_t generation = 0, lane = 0, bypasses = 0;
        cv::Size shape{};
        std::uint64_t rawInputBytes = 0;
        double inferSeconds = 0;
    };
    struct Lane
    {
        ImageNormalizer::StandaloneTimings timings;
        bool resident = false, retire = false, busy = false;
        cv::Size lastShape{};
        std::uint64_t reusableInput = 0;
    };

    std::vector<ImageNormalizer> &normalizers;
    const std::size_t count;
    const std::function<NormalizePaths(std::size_t)> &paths;
    const std::function<void(bool)> &complete;
    ImageNormalizer::StandaloneTimings &timings;
    const CudaCropPipelinePolicy &policy;
    CudaCropPipelineStats &stats;
    CudaCropTuner *const tuner;
    const std::size_t requestedQueueBytes;
    const CudaCropLibraryOutput *const library;

    const std::size_t readers = library ? cpuWorkers(count, library->readWorkers) : 1;
    const bool parallelReads = readers > 1;
    const std::size_t queueBytes = requestedQueueBytes ? requestedQueueBytes : hostBufferBudget(8);
    const std::size_t readBudget = queueBytes / 4;
    const std::size_t readLimit = readBudget / readers;
    const std::size_t queueLimit = queueBytes - readBudget;
    const std::size_t encoders = library ? library->encodeWorkers : 0;
    // 大预算建库可以多攒一些廉价输入，跨过耗时较长的大图解码，仍按实际字节限流。
    ImageNormalizer &primary = normalizers.front();
    const std::size_t outputPixelBytes = primary.standaloneOutputPixelBytes();
    const std::size_t maxPending =
        std::min(count, std::max(normalizers.size() + readers, queueLimit / (sizeof(Work) + outputPixelBytes)));
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Work> pending;
    std::vector<Lane> lanes;
    CudaCropSample sample;
    const bool online = tuner && tuner->online();
    CudaCropTuner::Phase phase = online  ? CudaCropTuner::Phase{count, tuner->desiredSessions()}
                                 : tuner ? tuner->next()
                                         : CudaCropTuner::Phase{count, static_cast<int>(lanes.size())};
    std::size_t generation = 1;
    Clock::time_point phaseStart = Clock::now();
    Clock::time_point overlapStart{}, decodeIdleStart{};
    std::size_t phaseEnd = phase.images;
    Clock::time_point activeSince = phaseStart;
    std::size_t dispatchOpportunity = 1;
    std::size_t firstFailure = count, bytes = 0;
    double readerIdle = 0, writerBackpressure = 0, consumerBackpressure = 0;
    std::uint64_t reserved = 0;
    int running = 0, gpuRunning = 0;
    bool stopped = false, exclusive = false, draining = false, reprobe = false;
    bool checkingRead = false, serialRead = false;
    std::size_t nextRead = 0, nextPrepared = 0, reading = 0;
    std::exception_ptr failure;
    std::optional<SmartCropError> deviceFault;
    std::size_t onlineOoms = 0;
    Clock::time_point resumeAuxiliaryAt{};

    void accountActive(Clock::time_point now);
    void updateDecodeIdle();
    bool retire(std::size_t first = 1);
    void read();
    void infer(std::size_t index);
    void encode();
    void write();
};
} // namespace mosaicraft::detail
