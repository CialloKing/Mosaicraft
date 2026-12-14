#include "CudaCropPipeline.h"
#include "HostMemory.h"
#include "LibraryPng.h"
#include "SmartCrop.h"
#include "WorkerPool.h"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <cctype>
#include <numeric>

namespace mosaicraft::detail
{
namespace
{
std::size_t cropFormat(std::string_view path)
{
    const auto dot = path.find_last_of('.');
    if (dot == std::string_view::npos)
    {
        return 3;
    }
    const auto extension = path.substr(dot + 1);
    const auto equals = [&](std::string_view expected)
    {
        return extension.size() == expected.size() &&
            std::equal(extension.begin(), extension.end(), expected.begin(), [](unsigned char a, char b)
            {
                return std::tolower(a) == b;
            });
    };
    return equals("jpg") || equals("jpeg") ? 0 : equals("png") ? 1 : equals("webp") ? 2 : 3;
}
}

bool canPreencodeCropOutput(std::string_view path, std::size_t pixelBytes, const LibraryEncodingOptions &encoding)
{
    if (pixelBytes < 360 * 640 * 3 || pixelBytes > hostBufferBudget(8))
    {
        return false;
    }
    const auto format = cropFormat(path);
    // 有损 WebP 编码更快，只有在较大的输出尺寸下才值得并行。
    return (format == 1 && encoding.pngLevel == 9) ||
           (format == 2 && (!encoding.webpQuality || pixelBytes >= 540 * 960 * 3));
}

bool isPngCropInput(std::string_view path)
{
    return cropFormat(path) == 1;
}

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
        Waiting, Running, Encoding, Done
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

    const std::size_t readers = library ? cpuWorkers(count, library->readWorkers) : 1;
    const bool parallelReads = readers > 1;
    queueBytes = queueBytes ? queueBytes : hostBufferBudget(8);
    const auto readBudget = queueBytes / 4;
    const auto readLimit = readBudget / readers;
    const auto queueLimit = queueBytes - readBudget;
    const std::size_t encoders = library ? library->encodeWorkers : 0;
    // 大预算建库可以多攒一些廉价输入，跨过耗时较长的大图解码，仍按实际字节限流。
    auto &primary = normalizers.front();
    const auto outputPixelBytes = primary.standaloneOutputPixelBytes();
    const auto maxPending = std::min(count, std::max(normalizers.size() + readers,
        queueLimit / (sizeof(Work) + outputPixelBytes)));
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Work> pending;
    std::vector<Lane> lanes(normalizers.size());
    CudaCropSample sample;
    const bool online = tuner && tuner->online();
    auto phase = online ? CudaCropTuner::Phase{count, tuner->desiredSessions()} :
        tuner ? tuner->next() : CudaCropTuner::Phase{count, static_cast<int>(lanes.size())};
    std::size_t generation = 1;
    auto phaseStart = Clock::now();
    Clock::time_point overlapStart{}, decodeIdleStart{};
    auto phaseEnd = phase.images;
    auto activeSince = phaseStart;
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
    stats.limit = static_cast<int>(lanes.size());

    const auto accountActive = [&](Clock::time_point now)
    {
        const auto seconds = std::chrono::duration<double>(now - activeSince).count();
        stats.activeSeconds[gpuRunning] += seconds;
        sample.activeSeconds[gpuRunning] += seconds;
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
        for (;;)
        {
            std::unique_lock lock(mutex);
            changed.wait(lock, [&]()
            {
                // 调优窗口只限制推理。读图按队列预算为下一窗口准备输入。
                return stopped || nextRead >= firstFailure ||
                    (!checkingRead && !serialRead && (pending.empty() || !pending.front().exclusive));
            });
            if (stopped || nextRead >= firstFailure)
            {
                return;
            }
            const auto index = nextRead++;
            const auto canceled = [&]()
            {
                return stopped || index >= firstFailure;
            };
            Work item;
            ImageNormalizer::StandaloneTimings preparation;
            item.index = index;
            bool solo = false;
            if (parallelReads)
            {
                // 先判断能否平分读槽，无法估算或超过预算的输入继续独立解码。
                checkingRead = true;
                lock.unlock();
                item.paths = paths(index);
                {
                    BenchmarkTimer timer(&preparation.readDecodeMs);
                    solo = !pngFitsParallelRead(item.paths.first, readLimit);
                }
                lock.lock();
                changed.wait(lock, [&]()
                {
                    return canceled() || ((!solo || index == nextPrepared) &&
                        (pending.empty() || !pending.front().exclusive));
                });
                checkingRead = false;
                if (canceled())
                {
                    changed.notify_all();
                    return;
                }
                serialRead = solo;
                changed.notify_all();
            }
            ++reading;
            updateDecodeIdle();
            lock.unlock();
            policy.checkCanceled();
            if (!parallelReads)
            {
                item.paths = paths(index);
            }
            const auto slot = solo ? readBudget : readLimit;
            {
                const CpuActivity cpu;
                item.ok = library ? primary.prepareLibraryImage(item.paths.first, item.paths.second, item.image, preparation, slot)
                                  : primary.prepareStandaloneImage(item.paths.first, item.paths.second, item.image, preparation);
            }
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
                    item.shape = item.image.pixels.size();
                    if (item.image.pixels.type() == CV_8UC3 && (item.pixels <= kCudaCropCachedInputPixels ||
                        (policy.largeFusedInput && item.image.pixels.isContinuous())))
                    {
                        item.rawInputBytes = item.image.pixels.total() * item.image.pixels.elemSize();
                    }
                }
            }
            item.exclusive = item.bytes > slot;
            lock.lock();
            timings.readDecodeMs += preparation.readDecodeMs;
            timings.cropMs += preparation.cropMs;
            --reading;
            updateDecodeIdle();
            {
                const bool writerIsBackingUp = !pending.empty() && pending.front().state == State::Done;
                BenchmarkTimer timer(&timings.waitOutputMs);
                BenchmarkTimer pressure(writerIsBackingUp ? &writerBackpressure : nullptr);
                BenchmarkTimer totalPressure(writerIsBackingUp ? &stats.writerBackpressureMs : nullptr);
                changed.wait(lock, [&]()
                {
                    // 即使队首解码较慢，也可并行准备下一项。发布仍按原始下标。
                    return canceled() || (index == nextPrepared && (pending.empty() ||
                           (!pending.front().exclusive && !item.exclusive && bytes <= queueLimit &&
                            item.bytes <= queueLimit - bytes && pending.size() < maxPending)));
                });
            }
            if (canceled())
            {
                return;
            }
            stats.hostExclusiveImages += item.exclusive;
            bytes += item.bytes;
            pending.push_back(std::move(item));
            ++nextPrepared;
            if (solo)
            {
                serialRead = false;
            }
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
    };

    const auto encode = [&]()
    {
        std::unique_lock lock(mutex);
        for (;;)
        {
            auto selected = pending.end();
            changed.wait(lock, [&]()
            {
                if (stopped)
                {
                    return true;
                }
                if (pending.size() < 3 || bytes >= queueLimit)
                {
                    return false;
                }
                // 给有序写出线程留出队首和下一项，让它能与辅助编码器并行。
                selected = std::find_if(std::next(pending.begin(), 2), pending.end(), [&](const Work &item)
                {
                    return item.index < firstFailure && item.state == State::Done && item.ok && !item.triedEncode &&
                        !item.image.copyOriginal &&
                        item.bytes <= (queueLimit - bytes) / 2 &&
                        canPreencodeCropOutput(item.paths.second, outputPixelBytes, library->encoding);
                });
                return selected != pending.end();
            });
            if (stopped)
            {
                return;
            }
            auto &item = *selected;
            item.state = State::Encoding;
            item.triedEncode = true;
            // 为编码输出和容器扩容留出空间，完成后按实际占用记账。
            const auto reserve = 2 * item.bytes;
            bytes += reserve;
            auto image = std::move(item.image);
            lock.unlock();
            policy.checkCanceled();
            double elapsed = 0;
            try
            {
                BenchmarkTimer timer(&elapsed);
                const CpuActivity cpu;
                ImageNormalizer::preencodeLibraryImage(item.paths.second, image, library->encoding);
            }
            catch (const std::exception &)
            {
                // 有序写出路径统一报告编码失败。
                std::vector<std::uint8_t>().swap(image.bytes);
            }
            lock.lock();
            stats.preencodeMs += elapsed;
            stats.preencodedImages += !image.bytes.empty();
            bytes -= reserve + item.bytes;
            item.bytes = image.bufferBytes();
            bytes += item.bytes;
            item.image = std::move(image);
            item.state = State::Done;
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
            auto image = std::move(item.image);
            lock.unlock();
            policy.checkCanceled();
            cv::Mat storedPixels;
            bool saved = false;
            {
                const CpuActivity cpu;
                saved = item.ok && (library ? primary.saveLibraryImage(item.paths.first, item.paths.second, image,
                                                                       library->encoding, storedPixels, timings)
                                           : primary.saveStandaloneImage(item.paths.first, item.paths.second, image, timings));
            }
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
            const auto outputFormat = cropFormat(item.paths.second);
            if (online)
            {
                const bool old = item.pixels && item.generation != generation;
                if (sample.mixed && item.pixels && !old)
                {
                    // Close the old tail at its real write boundary without holding the reader or inference lanes.
                    const auto now = Clock::now();
                    accountActive(now);
                    tuner->discardOnlineTail(sample.processed);
                    sample = {};
                    phaseStart = now;
                    readerIdle = writerBackpressure = consumerBackpressure = 0;
                }
                sample.mixed |= old;
                ++sample.processed;
                const auto inputFormat = cropFormat(item.paths.first);
                ++sample.inputFormats[inputFormat];
                ++sample.outputFormats[outputFormat];
                sample.workload.add(item.pixels, inputFormat == 1);
                if (item.cuda)
                {
                    ++sample.laneImages[item.lane];
                    if (!old && phase.sessions == 1)
                    {
                        const auto bucket = CudaCropWorkload::bucket(item.pixels);
                        sample.soloSeconds[bucket] += item.inferSeconds;
                        ++sample.soloImages[bucket];
                    }
                }
            }
            else
            {
                sample.workload.add(item.pixels, outputFormat == 1);
            }
            sample.saved += saved;
            sample.cudaImages += item.cuda;
            bytes -= item.bytes;
            pending.pop_front();
            if (online)
            {
                const auto now = Clock::now();
                if (resumeAuxiliaryAt != Clock::time_point{} && now >= resumeAuxiliaryAt && !draining &&
                    policy.primaryUsesCuda() && sample.cudaImages)
                {
                    // The next auxiliary job still has to pass normal per-image admission.
                    stats.limit = static_cast<int>(lanes.size());
                    resumeAuxiliaryAt = {};
                }
                const auto elapsed = std::chrono::duration<double>(now - phaseStart).count();
                if (tuner->onlineWindowComplete(sample.processed, elapsed))
                {
                    accountActive(now);
                    sample.seconds = elapsed;
                    sample.decoderStarved = readerIdle > elapsed * 500;
                    sample.writerBlocked = std::max(writerBackpressure, consumerBackpressure) > elapsed * 500;
                    tuner->completeOnline(sample, now);
                    const int target = tuner->desiredSessions();
                    if (phase.sessions != target)
                    {
                        phase.sessions = target;
                        ++generation;
                        ++dispatchOpportunity;
                    }
                    sample = {};
                    phaseStart = now;
                    readerIdle = writerBackpressure = consumerBackpressure = 0;
                }
            }
            else if (tuner && index + 1 == phaseEnd)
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
}
