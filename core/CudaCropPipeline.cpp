#include "CudaCropPipeline.h"
#include "SmartCrop.h"
#include "WorkerPool.h"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <cctype>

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
    using Clock = CudaCropTuner::Clock;
    enum class State
    {
        Waiting, Running, Done
    };
    struct Work
    {
        NormalizePaths paths;
        ImageNormalizer::PreparedImage image;
        std::exception_ptr error;
        std::size_t index = 0, bytes = 0;
        std::uint64_t pixels = 0;
        State state = State::Waiting;
        bool ok = false, exclusive = false, retry = false, cuda = false;
        Clock::time_point memoryWaitStart{};
        std::array<std::size_t, kCudaCropMaxSessions> deniedAt{};
    };
    struct Lane
    {
        ImageNormalizer::StandaloneTimings timings;
        bool resident = false, retire = false, busy = false;
    };

    const auto readLimit = queueBytes / 4;
    const auto queueLimit = queueBytes - readLimit;
    const auto maxPending = std::max<std::size_t>(8, normalizers.size() + 2);
    auto &primary = normalizers.front();
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Work> pending;
    std::vector<Lane> lanes(normalizers.size());
    CudaCropSample sample;
    auto phase = tuner ? tuner->next() : CudaCropTuner::Phase{count, static_cast<int>(lanes.size())};
    auto phaseStart = Clock::now();
    Clock::time_point overlapStart{}, decodeIdleStart{};
    auto phaseEnd = phase.images;
    auto activeSince = phaseStart;
    std::size_t dispatchOpportunity = 1;
    std::size_t firstFailure = count, bytes = 0;
    double readerIdle = 0, writerBackpressure = 0, consumerBackpressure = 0;
    std::uint64_t reserved = 0;
    int running = 0, gpuRunning = 0;
    bool stopped = false, exclusive = false, draining = false, reprobe = false, reading = false;
    std::exception_ptr failure;
    std::optional<SmartCropError> deviceFault;
    stats.limit = static_cast<int>(lanes.size());

    const auto accountActive = [&](Clock::time_point now)
    {
        stats.activeSeconds[gpuRunning] += std::chrono::duration<double>(now - activeSince).count();
        activeSince = now;
    };

    const auto updateDecodeIdle = [&]()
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
    };

    const auto retire = [&](std::size_t first = 1)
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
    };
    const auto read = [&]()
    {
        for (std::size_t index = 0; index < count; ++index)
        {
            std::unique_lock lock(mutex);
            const auto canceled = [&]()
            {
                return stopped || index >= firstFailure;
            };
            changed.wait(lock, [&]()
            {
                return canceled() || (index < phaseEnd && (pending.empty() || !pending.front().exclusive));
            });
            if (canceled())
            {
                return;
            }
            reading = true;
            updateDecodeIdle();
            lock.unlock();
            policy.checkCanceled();
            Work item;
            item.index = index;
            item.paths = paths(index);
            item.ok = library ? primary.prepareLibraryImage(item.paths.first, item.paths.second, item.image, timings)
                              : primary.prepareStandaloneImage(item.paths.first, item.paths.second, item.image, timings);
            if (!item.ok || item.image.copyOriginal)
            {
                item.state = State::Done;
                item.bytes = item.image.bufferBytes();
            }
            else
            {
                item.bytes = std::max(item.image.bufferBytes(), primary.standaloneOutputPixelBytes());
                if (primary.requiresSmartCrop(item.image.pixels.size()))
                {
                    const auto width = (static_cast<std::uint64_t>(item.image.pixels.cols) + 31) & ~31ull;
                    const auto height = (static_cast<std::uint64_t>(item.image.pixels.rows) + 31) & ~31ull;
                    item.pixels = width * height;
                }
            }
            item.exclusive = item.bytes > readLimit;
            lock.lock();
            reading = false;
            updateDecodeIdle();
            {
                const bool writerIsBackingUp = !pending.empty() && pending.front().state == State::Done;
                BenchmarkTimer timer(&timings.waitOutputMs);
                BenchmarkTimer pressure(writerIsBackingUp ? &writerBackpressure : nullptr);
                BenchmarkTimer totalPressure(writerIsBackingUp ? &stats.writerBackpressureMs : nullptr);
                changed.wait(lock, [&]()
                {
                    return canceled() || pending.empty() || (!item.exclusive && bytes <= queueLimit &&
                           item.bytes <= queueLimit - bytes && pending.size() < maxPending);
                });
            }
            if (canceled())
            {
                return;
            }
            bytes += item.bytes;
            pending.push_back(std::move(item));
            changed.notify_all();
        }
    };

    const auto infer = [&](std::size_t index)
    {
        auto &lane = lanes[index];
        const bool isPrimary = index == 0;
        std::unique_lock lock(mutex);
        for (;;)
        {
            auto selected = pending.end();
            std::uint64_t reservation = 0;
            bool runWithoutReservation = false;
            changed.wait(lock, [&]()
            {
                if (stopped || lane.retire)
                {
                    return true;
                }
                selected = std::find_if(pending.begin(), pending.end(), [&](const Work &item)
                {
                    return item.state == State::Waiting && item.index < firstFailure;
                });
                if (selected == pending.end() || exclusive)
                {
                    return false;
                }
                auto &item = *selected;
                const bool canUseCuda = policy.primaryUsesCuda();
                const bool oneLane = draining || item.exclusive || !canUseCuda;
                if (oneLane && (!isPrimary || running != 0))
                {
                    return false;
                }
                const int target = std::min(phase.sessions, stats.limit);
                if (!isPrimary && (!item.pixels || !running || static_cast<int>(index) >= target || running >= target ||
                                   (!lane.resident && count - item.index < 2)))
                {
                    return false;
                }
                if (running && running >= target)
                {
                    return false;
                }
                runWithoutReservation = false;
                reservation = canUseCuda && item.pixels ? cudaCropImageBytes(item.pixels, policy.extraSessionBytes) : 0;
                if (!isPrimary && !lane.resident)
                {
                    reservation += kCudaCropSessionBytes;
                }
                const auto memory = reservation ? policy.memory() : CudaCropMemory{};
                sample.peakDeviceBytes = std::max(sample.peakDeviceBytes, memory.observedDeviceBytes);
                if (reservation && !cudaCropMemoryFits(memory, reserved, reservation))
                {
                    // Repeated condition-variable wakeups do not create new admission opportunities.
                    if (item.deniedAt[index] != dispatchOpportunity)
                    {
                        item.deniedAt[index] = dispatchOpportunity;
                        ++stats.memoryDenied;
                    }
                    sample.memoryLimited |= target > 1;
                    if (item.memoryWaitStart == Clock::time_point{} && target > 1)
                    {
                        ++stats.memoryThrottles;
                        item.memoryWaitStart = Clock::now();
                    }
                    // Let active work release its reservation before evicting any warmed sessions.
                    if (running || !isPrimary || retire())
                    {
                        return false;
                    }
                    // A job that cannot fit the estimate can still try alone and use normal CUDA recovery.
                    reservation = 0;
                    runWithoutReservation = true;
                }
                return !(draining && retire());
            });
            if (stopped)
            {
                return;
            }
            if (lane.retire)
            {
                lock.unlock();
                policy.release(index);
                lock.lock();
                lane.resident = lane.retire = false;
                ++dispatchOpportunity;
                changed.notify_all();
                continue;
            }
            auto &item = *selected;
            if (item.memoryWaitStart != Clock::time_point{})
            {
                stats.memoryWaitMs += std::chrono::duration<double, std::milli>(Clock::now() - item.memoryWaitStart).count();
                item.memoryWaitStart = {};
            }
            stats.memoryExclusiveImages += runWithoutReservation;
            stats.memoryAdmitted += reservation != 0;
            ++dispatchOpportunity;
            const bool usedCuda = item.pixels && (!isPrimary || policy.primaryUsesCuda());
            const bool ownsDrain = draining;
            const bool reinitialize = ownsDrain && std::exchange(reprobe, false);
            const auto stopDevice = ownsDrain ? std::exchange(deviceFault, std::nullopt) : std::nullopt;
            const bool defer = isPrimary && usedCuda && !ownsDrain && !item.retry &&
                               (phase.sessions > 1 || std::any_of(lanes.begin() + 1, lanes.end(), [](const Lane &other)
                               {
                                   return other.busy || other.resident;
                               }));
            exclusive = ownsDrain || item.exclusive || item.retry || runWithoutReservation;
            item.state = State::Running;
            lane.busy = true;
            ++running;
            if (usedCuda)
            {
                accountActive(Clock::now());
                ++gpuRunning;
                if (gpuRunning == 2)
                {
                    overlapStart = Clock::now();
                }
                stats.peak = std::max(stats.peak, gpuRunning);
                sample.peak = std::max(sample.peak, gpuRunning);
            }
            reserved += reservation;
            stats.peakReservedBytes = std::max(stats.peakReservedBytes, reserved);
            changed.notify_all();
            lock.unlock();

            std::optional<SmartCropError> retry;
            try
            {
                if (stopDevice)
                {
                    policy.stopCuda(*stopDevice);
                }
                else if (reinitialize)
                {
                    policy.retryPrimary();
                }
                if (isPrimary)
                {
                    policy.deferPrimaryFault(defer);
                }
                item.ok = normalizers[index].cropStandaloneImage(item.paths.first, item.paths.second, item.image, lane.timings);
                item.cuda = item.ok && item.pixels && (!isPrimary || policy.primaryUsesCuda());
            }
            catch (const SmartCropError &error)
            {
                if ((!isPrimary || defer) && !item.retry && error.cudaFault() != SmartCropCudaFault::None)
                {
                    retry = error;
                }
                else
                {
                    item.error = std::current_exception();
                    item.ok = false;
                }
            }
            catch (...)
            {
                item.error = std::current_exception();
                item.ok = false;
            }
            if (isPrimary)
            {
                policy.deferPrimaryFault(false);
            }

            lock.lock();
            lane.busy = false;
            lane.resident |= !isPrimary;
            stats.peakResident = std::max(stats.peakResident, int(policy.primaryUsesCuda()) +
                static_cast<int>(std::count_if(lanes.begin() + 1, lanes.end(), [](const Lane &other)
                {
                    return other.resident;
                })));
            stats.laneImages[index] += item.cuda;
            if (usedCuda)
            {
                accountActive(Clock::now());
            }
            ++dispatchOpportunity;
            --running;
            if (usedCuda && gpuRunning == 2)
            {
                timings.dualOverlapMs += std::chrono::duration<double, std::milli>(Clock::now() - overlapStart).count();
            }
            gpuRunning -= usedCuda;
            reserved -= reservation;
            exclusive = false;
            if (retry)
            {
                ++stats.retries;
                stats.limit = isPrimary ? 1 : std::max(1, stats.limit - 1);
                sample.interrupted = true;
                if (tuner)
                {
                    tuner->limitTo(stats.limit);
                }
                if (retry->cudaFault() == SmartCropCudaFault::RestartRequired)
                {
                    ++stats.deviceFaults;
                    stats.limit = 1;
                    deviceFault = *retry;
                    if (tuner)
                    {
                        tuner->limitTo(1);
                    }
                }
                reprobe |= isPrimary;
                draining = true;
                retire();
                item.retry = true;
                item.state = State::Waiting;
                changed.notify_all();
                continue;
            }
            if (ownsDrain)
            {
                draining = std::any_of(pending.begin(), pending.end(), [&](const Work &other)
                {
                    return &other != &item && other.retry && other.state == State::Waiting && other.index < firstFailure;
                });
            }
            if (!policy.primaryUsesCuda())
            {
                sample.interrupted |= item.pixels != 0;
                retire();
            }
            if (!item.ok)
            {
                item.image = {};
            }
            bytes -= item.bytes;
            item.bytes = item.image.bufferBytes();
            bytes += item.bytes;
            if (item.error)
            {
                firstFailure = std::min(firstFailure, item.index);
            }
            item.state = State::Done;
            updateDecodeIdle();
            changed.notify_all();
        }
    };

    const auto write = [&]()
    {
        std::unique_lock lock(mutex);
        for (std::size_t index = 0; index < count; ++index)
        {
            {
                BenchmarkTimer timer(&timings.waitInputMs);
                changed.wait(lock, [&]()
                {
                    return stopped || (!pending.empty() && pending.front().state == State::Done);
                });
            }
            if (stopped)
            {
                return;
            }
            auto &item = pending.front();
            if (item.error)
            {
                std::rethrow_exception(item.error);
            }
            lock.unlock();
            policy.checkCanceled();
            cv::Mat storedPixels;
            const bool saved = item.ok && (library ? primary.saveLibraryImage(item.paths.first, item.paths.second, item.image,
                                                                              library->encoding, storedPixels, timings)
                                                  : primary.saveStandaloneImage(item.paths.first, item.paths.second, item.image, timings));
            const auto consumeStart = tuner ? Clock::now() : Clock::time_point{};
            if (library)
            {
                // 以原始下标交付，空像素也占一个槽，保留建库的去重和提交次序。
                library->accept(index, saved ? std::move(storedPixels) : cv::Mat{});
            }
            if (complete)
            {
                complete(saved);
            }
            const auto consumeEnd = tuner && library ? Clock::now() : Clock::time_point{};
            lock.lock();
            if (tuner && library)
            {
                // accept() waits for downstream capacity once the feature queue fills.
                const auto elapsed = std::chrono::duration<double, std::milli>(consumeEnd - consumeStart).count();
                consumerBackpressure += elapsed;
                stats.writerBackpressureMs += elapsed;
            }
            const auto extension = std::string_view(item.paths.second).substr(item.paths.second.find_last_of('.') + 1);
            sample.workload.add(item.pixels, extension.size() == 3 && std::tolower(static_cast<unsigned char>(extension[0])) == 'p' &&
                                             std::tolower(static_cast<unsigned char>(extension[1])) == 'n' &&
                                             std::tolower(static_cast<unsigned char>(extension[2])) == 'g');
            sample.saved += saved;
            sample.cudaImages += item.cuda;
            bytes -= item.bytes;
            pending.pop_front();
            if (tuner && index + 1 == phaseEnd)
            {
                const auto now = Clock::now();
                sample.seconds = std::chrono::duration<double>(now - phaseStart).count();
                sample.decoderStarved = phase.sessions > 1 && readerIdle > sample.seconds * 500;
                sample.writerBlocked = phase.sessions > 1 && std::max(writerBackpressure, consumerBackpressure) > sample.seconds * 500;
                sample.interrupted |= sample.decoderStarved || (phase.sessions > 1 && writerBackpressure > sample.seconds * 500);
                tuner->complete(sample, now);
                phase = tuner->next();
                if (!phase.tuning)
                {
                    retire(static_cast<std::size_t>(std::min(phase.sessions, stats.limit)));
                }
                phaseEnd += phase.images;
                phaseStart = Clock::now();
                sample = {};
                readerIdle = writerBackpressure = consumerBackpressure = 0;
            }
            changed.notify_all();
        }
        accountActive(Clock::now());
        stopped = true;
        updateDecodeIdle();
        changed.notify_all();
    };

    const auto roles = lanes.size() + 2;
    WorkerPool workers(static_cast<unsigned>(roles));
    workers.run(roles, [&](std::size_t role)
    {
        try
        {
            if (role == 0)
            {
                read();
            }
            else if (role == roles - 1)
            {
                write();
            }
            else
            {
                infer(role - 1);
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
        if (role > 1 && role < roles - 1)
        {
            policy.release(role - 1);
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
}
