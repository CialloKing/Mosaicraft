#include "CudaCropRun.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <mutex>

namespace mosaicraft::detail
{
void runCudaCropPipeline(std::vector<ImageNormalizer> &normalizers, std::size_t count,
                         const std::function<NormalizePaths(std::size_t)> &paths, const std::function<void(bool)> &complete,
                         ImageNormalizer::StandaloneTimings &timings, const CudaCropPipelinePolicy &policy,
                         CudaCropPipelineStats &stats, CudaCropTuner *tuner, std::size_t queueBytes,
                         const CudaCropLibraryOutput *library)
{
    if (!count || normalizers.empty())
    {
        return;
    }
    CudaCropRun pipeline(normalizers, count, paths, complete, timings, policy, stats, tuner, queueBytes, library);
    pipeline.run();
}

CudaCropRun::CudaCropRun(std::vector<ImageNormalizer> &normalizers, std::size_t count,
                         const std::function<NormalizePaths(std::size_t)> &paths,
                         const std::function<void(bool)> &complete, ImageNormalizer::StandaloneTimings &timings,
                         const CudaCropPipelinePolicy &policy, CudaCropPipelineStats &stats, CudaCropTuner *tuner,
                         std::size_t queueBytes, const CudaCropLibraryOutput *library)
    : normalizers(normalizers), count(count), paths(paths), complete(complete), timings(timings), policy(policy),
      stats(stats), tuner(tuner), requestedQueueBytes(queueBytes), library(library), lanes(normalizers.size())
{
}

void CudaCropRun::accountActive(Clock::time_point now)
{
    const auto seconds = std::chrono::duration<double>(now - activeSince).count();
    stats.activeSeconds[gpuRunning] += seconds;
    sample.activeSeconds[gpuRunning] += seconds;
    activeSince = now;
}

void CudaCropRun::updateDecodeIdle()
{
    // Count wall time only while there is no runnable image and the reader is actively preparing one.
    const bool waiting = !stopped && reading && !running && policy.primaryUsesCuda() &&
        std::none_of(pending.begin(), pending.end(), [&](const Work &item)
        {
            return item.state == State::Waiting && item.index < firstFailure;
        });
    if (waiting && decodeIdleStart == Clock::time_point{})
    {
        decodeIdleStart = Clock::now();
    }
    else if (!waiting && decodeIdleStart != Clock::time_point{})
    {
        const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - decodeIdleStart).count();
        timings.decodeWaitMs += ms;
        readerIdle += ms;
        decodeIdleStart = {};
    }
}

bool CudaCropRun::retire(std::size_t first)
{
    bool needed = false, changedLane = false;
    for (auto it = lanes.begin() + first; it != lanes.end(); ++it)
    {
        changedLane |= !it->retire && (it->resident || it->busy);
        it->retire = it->retire || it->resident || it->busy;
        needed |= it->retire;
    }
    if (changedLane)
    {
        changed.notify_all();
    }
    return needed;
}

void CudaCropRun::run()
{
    stats.limit = static_cast<int>(lanes.size());
    const auto writer = lanes.size() + readers;
    const auto roles = writer + 1 + encoders;
    WorkerPool workers(static_cast<unsigned>(roles), WorkerPool::Work::PipelineRoles);
    workers.run(roles, [&](std::size_t role)
    {
        try
        {
            if (role < readers)
            {
                read();
            }
            else if (role == writer)
            {
                write();
            }
            else if (role > writer)
            {
                encode();
            }
            else
            {
                infer(role - readers);
            }
        }
        catch (...)
        {
            std::lock_guard lock(mutex);
            if (!failure)
            {
                failure = std::current_exception();
            }
            stopped = true;
            updateDecodeIdle();
            changed.notify_all();
        }
        if (role > readers && role < writer)
        {
            policy.release(role - readers);
        }
    });
    for (const auto &lane : lanes)
    {
        timings.cropMs += lane.timings.cropMs;
    }
    if (failure)
    {
        std::rethrow_exception(failure);
    }
}
} // namespace mosaicraft::detail
