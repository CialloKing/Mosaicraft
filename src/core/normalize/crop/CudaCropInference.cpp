#include "CudaCropRun.h"
#include "core/runtime/BenchmarkTimer.h"

#include <algorithm>
#include <chrono>
#include <numeric>
#include <utility>

namespace mosaicraft::detail
{
void CudaCropRun::infer(std::size_t index)
{
    auto &lane = lanes[index];
    const bool isPrimary = index == 0;
    std::unique_lock lock(mutex);
    for (;;)
    {
        auto selected = pending.end();
        std::uint64_t reservation = 0, reusedInput = 0;
        std::optional<CudaCropMemory> admissionMemory;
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
            auto &head = *selected;
            const bool canUseCuda = policy.primaryUsesCuda();
            const bool oneLane = draining || head.exclusive || !canUseCuda;
            if (oneLane && (!isPrimary || running != 0))
            {
                return false;
            }
            if (!online && head.index >= phaseEnd)
            {
                return false;
            }
            const int target = std::min(online ? tuner->dispatchTarget() : phase.sessions, stats.limit);
            if ((!isPrimary && (!head.pixels || !running || static_cast<int>(index) >= target)) ||
                running >= target)
            {
                return false;
            }

            auto fits = [&](Work &item)
            {
                if (!isPrimary && (!item.pixels || (!lane.resident && count - item.index < 2)))
                {
                    return false;
                }
                reservation = canUseCuda && item.pixels ? cudaCropImageBytes(item.pixels, policy.extraSessionBytes) : 0;
                if (!isPrimary && !lane.resident)
                {
                    reservation += kCudaCropSessionBytes;
                }
                reusedInput = 0;
                if (!reservation)
                {
                    return true;
                }
                if (item.pixels > kCudaCropCachedInputPixels)
                {
                    // 大图每次推理单独申请原始 BGR 缓冲，不能计入会话已有容量。
                    reservation += item.rawInputBytes;
                }
                else if (online && item.rawInputBytes && item.rawInputBytes <= lane.reusableInput)
                {
                    // Only the lane's live staging allocation can be credited. The DNN workspace is opaque.
                    reusedInput = item.rawInputBytes;
                    reservation -= reusedInput;
                }
                if (!admissionMemory)
                {
                    admissionMemory = policy.memory();
                    sample.peakDeviceBytes = std::max(sample.peakDeviceBytes, admissionMemory->observedDeviceBytes);
                }
                if (cudaCropMemoryFits(*admissionMemory, reserved, reservation))
                {
                    return true;
                }
                if (item.deniedAt[index] != dispatchOpportunity)
                {
                    item.deniedAt[index] = dispatchOpportunity;
                    ++stats.memoryDenied;
                }
                return false;
            };

            runWithoutReservation = false;
            admissionMemory.reset();
            const bool headFits = fits(head);
            if (!headFits)
            {
                if (target > 1 && head.deniedAt[index] == dispatchOpportunity)
                {
                    sample.memoryLimited = true;
                    // A speculative lookahead rejection does not start an actual queue-head wait.
                    if (head.memoryWaitStart == Clock::time_point{})
                    {
                        ++stats.memoryThrottles;
                        head.memoryWaitStart = Clock::now();
                    }
                }
                if (online && running && !oneLane && head.memoryWaitStart != Clock::time_point{} &&
                    !head.retry && head.bypasses < 4 && target > 1)
                {
                    auto later = std::next(selected);
                    for (int inspected = 0; later != pending.end() && inspected < 8; ++later, ++inspected)
                    {
                        if (later->index >= firstFailure || later->exclusive || later->retry)
                        {
                            break;
                        }
                        if (later->state == State::Waiting && later->pixels && fits(*later))
                        {
                            selected = later;
                            ++head.bypasses;
                            ++stats.memoryBypasses;
                            return true;
                        }
                    }
                }
                // Let admitted images finish before evicting sessions or running the head alone.
                if (running || !isPrimary || retire())
                {
                    return false;
                }
                if (!head.pixels)
                {
                    return false;
                }
                reservation = reusedInput = 0;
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
            lane.lastShape = {};
            lane.reusableInput = 0;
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
        if (online)
        {
            const auto target = tuner->dispatchTarget();
            item.generation = target == phase.sessions ? generation : 0;
            item.lane = index;
            tuner->admitted();
        }
        stats.memoryExclusiveImages += runWithoutReservation;
        stats.memoryAdmitted += reservation != 0;
        stats.peakReusedInputBytes = std::max(stats.peakReusedInputBytes, reusedInput);
        const auto ticket = ++dispatchOpportunity;
        const bool usedCuda = item.pixels && (!isPrimary || policy.primaryUsesCuda());
        const bool cold = usedCuda && !isPrimary && !lane.resident;
        const bool shapeChange = usedCuda && lane.lastShape != item.shape;
        stats.coldAdmissions += cold;
        stats.shapeChanges += shapeChange;
        const bool observeIsolated = online && policy.sampleIsolatedMemory && admissionMemory &&
            admissionMemory->free && running == 0 && (cold || shapeChange);
        const bool ownsDrain = draining;
        const bool reinitialize = ownsDrain && std::exchange(reprobe, false);
        const auto stopDevice = ownsDrain ? std::exchange(deviceFault, std::nullopt) : std::nullopt;
        const bool defer = isPrimary && usedCuda && !ownsDrain && !item.retry &&
                           (policy.serializePrimaryModels || online || phase.sessions > 1 ||
                            std::any_of(lanes.begin() + 1, lanes.end(), [](const Lane &other)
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

        const auto inferenceStart = online && usedCuda ? Clock::now() : Clock::time_point{};
        std::optional<SmartCropError> retry;
        try
        {
            if (isPrimary && item.retry && policy.serializePrimaryModels)
            {
                // 重试先停掉模型并行，降低再次同时申请两套工作区的风险。
                policy.serializePrimaryModels();
            }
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
                policy.primaryAttempt(defer, item.retry);
            }
            const CpuActivity cpu;
            item.ok = normalizers[index].cropStandaloneImage(item.paths.first, item.paths.second, item.image, lane.timings);
            item.cuda = item.ok && item.pixels && (!isPrimary || policy.primaryUsesCuda());
        }
        catch (const SmartCropError &error)
        {
            if ((!isPrimary || defer) && !item.retry &&
                (error.cudaFault() != SmartCropCudaFault::None || error.canRetryImage()))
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
            policy.primaryAttempt(false, false);
        }

        if (online && item.cuda)
        {
            item.inferSeconds = std::chrono::duration<double>(Clock::now() - inferenceStart).count();
        }
        const auto retainedInput = online && item.cuda && policy.reusableInputBytes ? policy.reusableInputBytes(index) : 0;
        lock.lock();
        lane.busy = false;
        if (observeIsolated && dispatchOpportunity == ticket && item.cuda)
        {
            const auto after = policy.memory();
            if (after.free)
            {
                // Other applications may still affect this device-wide observation.
                const auto growth = admissionMemory->free - std::min(admissionMemory->free, after.free);
                ++stats.isolatedMemorySamples;
                stats.largestIsolatedGrowth = std::max(stats.largestIsolatedGrowth, growth);
                if (cold)
                {
                    stats.largestColdGrowth = std::max(stats.largestColdGrowth, growth);
                }
            }
        }
        if (item.pixels)
        {
            lane.lastShape = item.cuda ? item.shape : cv::Size{};
            lane.reusableInput = retainedInput;
        }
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
            stats.limit = online || isPrimary ? 1 : std::max(1, stats.limit - 1);
            sample.interrupted = true;
            const auto fault = retry->cudaFault();
            if (online && fault == SmartCropCudaFault::OutOfMemory && ++onlineOoms == 1)
            {
                const auto now = Clock::now();
                resumeAuxiliaryAt = now + std::chrono::seconds(5);
                tuner->pauseOnlineForMemory(now);
            }
            else if (tuner)
            {
                resumeAuxiliaryAt = {};
                tuner->limitTo(stats.limit);
            }
            if (online)
            {
                phase.sessions = 1;
                ++generation;
            }
            if (fault == SmartCropCudaFault::RestartRequired)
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
}
} // namespace mosaicraft::detail
