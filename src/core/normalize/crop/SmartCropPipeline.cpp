#include "core/normalize/NormalizeService.h"
#include "core/runtime/HostMemory.h"
#include "core/library/LibraryPng.h"
#include "SmartCropSession.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace mosaicraft
{
void detail::runSmartCropPipeline(ImageNormalizer &normalizer, std::size_t count,
                                  const std::function<NormalizePaths(std::size_t)> &paths,
                                  const std::function<void(bool)> &complete, ImageNormalizer::StandaloneTimings &timings,
                                  std::size_t queueBytes)
{
    if (!count)
    {
        return;
    }
    struct Item
    {
        NormalizePaths paths;
        ImageNormalizer::PreparedImage image;
        bool ok = false;
    };
    Item decoded, cropped;
    queueBytes = queueBytes ? queueBytes : hostBufferBudget(8);
    WorkerPool reader(1), writer(1);
    const auto readAhead = [&](std::size_t index)
    {
        reader.start(1, [&, index](std::size_t)
        {
            decoded.paths = paths(index);
            decoded.ok = normalizer.prepareStandaloneImage(decoded.paths.first, decoded.paths.second, decoded.image, timings);
        });
    };
    const auto waitForWriter = [&]()
    {
        BenchmarkTimer timer(&timings.waitOutputMs);
        writer.wait();
    };
    const auto save = [&](Item item)
    {
        complete(item.ok && normalizer.saveStandaloneImage(item.paths.first, item.paths.second, item.image, timings));
    };
    // Reserve half for each slot so external work never lets one queue starve the other.
    const auto slotLimit = queueBytes / 2;
    const bool largeOutput = normalizer.standaloneOutputPixelBytes() > slotLimit;
    readAhead(0);
    try
    {
        for (std::size_t index = 0; index < count; ++index)
        {
            {
                BenchmarkTimer timer(&timings.waitInputMs);
                BenchmarkTimer decodeWait(&timings.decodeWaitMs);
                reader.wait();
            }
            auto item = std::exchange(decoded, Item{});
            const bool exclusive = item.ok && (largeOutput || item.image.bufferBytes() > slotLimit);
            const bool more = index + 1 < count;
            if (exclusive)
            {
                // Decoding discovers the real allocation size. Keep it and drain instead of decoding twice.
                waitForWriter();
            }
            else if (more)
            {
                readAhead(index + 1);
            }
            if (item.ok)
            {
                item.ok = normalizer.cropStandaloneImage(item.paths.first, item.paths.second, item.image, timings);
            }
            if (exclusive)
            {
                save(std::move(item));
                if (more)
                {
                    readAhead(index + 1);
                }
            }
            else
            {
                waitForWriter();
                cropped = std::move(item);
                writer.start(1, [&](std::size_t)
                {
                    save(std::exchange(cropped, Item{}));
                });
            }
        }
    }
    catch (...)
    {
        // Do not lose the preceding output if the ordered inference fails. Never publish a prefetched successor.
        waitForWriter();
        throw;
    }
    waitForWriter();
}

void detail::runDualSmartCropPipeline(ImageNormalizer &cuda, ImageNormalizer &vulkan, std::size_t count,
                                      const std::function<NormalizePaths(std::size_t)> &paths,
                                      const std::function<void(bool)> &complete, ImageNormalizer::StandaloneTimings &timings,
                                      std::size_t queueBytes, std::size_t vulkanMaxPixels,
                                      const DualCropLibraryOutput *library)
{
    if (!count)
    {
        return;
    }
    using Clock = std::chrono::steady_clock;
    enum class State
    {
        Waiting, Running, Done
    };
    struct Item
    {
        std::size_t index = 0, bytes = 0;
        NormalizePaths paths;
        ImageNormalizer::PreparedImage image;
        std::exception_ptr failure;
        State state = State::Waiting;
        bool ok = false, exclusive = false, vulkanEligible = false;
    };
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Item> queue;
    std::array<ImageNormalizer::StandaloneTimings, 2> laneTimes;
    std::array<bool, 2> active{};
    Clock::time_point overlapStart;
    std::size_t firstFailure = count, reserved = 0;
    std::exception_ptr failure;
    bool stopped = false;

    // One prefetched input gets its own reservation. The ordered queue also
    // holds running tasks and the writer's current item, not just finished results.
    queueBytes = queueBytes ? queueBytes : hostBufferBudget(8);
    const auto readLimit = queueBytes / 4;
    const auto pendingLimit = queueBytes - readLimit;
    const auto outputBytes = cuda.standaloneOutputPixelBytes();
    const auto maxPending = std::min(count, std::max(active.size(), pendingLimit / (sizeof(Item) + outputBytes)));
    const auto read = [&]()
    {
        for (std::size_t index = 0; index < count; ++index)
        {
            std::unique_lock<std::mutex> lock(mutex);
            const auto cancelled = [&]()
            {
                return stopped || index >= firstFailure;
            };
            changed.wait(lock, [&]()
            {
                return cancelled() || queue.empty() || !queue.front().exclusive;
            });
            if (cancelled())
            {
                return;
            }
            lock.unlock();

            Item item;
            item.index = index;
            item.paths = paths(index);
            {
                const CpuActivity cpu;
                item.ok = library
                    ? cuda.prepareLibraryImage(item.paths.first, item.paths.second, item.image, timings)
                    : cuda.prepareStandaloneImage(item.paths.first, item.paths.second, item.image, timings);
            }
            if (item.ok)
            {
                item.bytes = item.image.bufferBytes();
                if (!item.image.copyOriginal)
                {
                    item.bytes = std::max(item.bytes, outputBytes);
                    const auto w = (static_cast<std::uint64_t>(item.image.pixels.cols) + 31) / 32 * 32;
                    const auto h = (static_cast<std::uint64_t>(item.image.pixels.rows) + 31) / 32 * 32;
                    item.vulkanEligible = count - index >= 4 && w * h <= vulkanMaxPixels;
                }
                item.exclusive = item.bytes > readLimit;
            }
            if (!item.ok || item.image.copyOriginal)
            {
                item.state = State::Done;
            }

            lock.lock();
            {
                BenchmarkTimer timer(&timings.waitOutputMs);
                changed.wait(lock, [&]()
                {
                    return cancelled() || queue.empty() ||
                           (!item.exclusive && queue.size() < maxPending && item.bytes <= pendingLimit - reserved &&
                            queue.back().state != State::Waiting);
                });
            }
            if (cancelled())
            {
                return;
            }
            // Oversized inputs drain both lanes before running alone. Do not decode them again.
            reserved += item.bytes;
            if (!item.exclusive)
            {
                timings.dualQueuePeakBytes = std::max(timings.dualQueuePeakBytes, reserved);
            }
            queue.push_back(std::move(item));
            timings.dualPendingPeak = std::max(timings.dualPendingPeak, queue.size());
            changed.notify_all();
        }
    };
    const auto infer = [&](std::size_t lane)
    {
        auto &normalizer = lane == 0 ? cuda : vulkan;
        const auto other = 1 - lane;
        std::unique_lock<std::mutex> lock(mutex);
        for (;;)
        {
            changed.wait(lock, [&]()
            {
                return stopped || firstFailure < count ||
                       (!queue.empty() && queue.back().state == State::Waiting &&
                        (lane == 0 || (active[0] && queue.back().vulkanEligible && !queue.back().exclusive)));
            });
            if (stopped || firstFailure < count)
            {
                return; // Items already claimed before the failure still finish.
            }
            auto &item = queue.back();
            item.state = State::Running;
            active[lane] = true;
            if (active[other])
            {
                overlapStart = Clock::now();
            }
            changed.notify_all();
            lock.unlock();

            try
            {
                const CpuActivity cpu;
                item.ok = normalizer.cropStandaloneImage(item.paths.first, item.paths.second, item.image, laneTimes[lane]);
            }
            catch (...)
            {
                item.failure = std::current_exception();
                item.ok = false;
            }
            if (!item.ok)
            {
                item.image = {};
            }

            lock.lock();
            if (active[other])
            {
                timings.dualOverlapMs += std::chrono::duration<double, std::milli>(Clock::now() - overlapStart).count();
            }
            active[lane] = false;
            reserved -= item.bytes;
            item.bytes = item.image.bufferBytes();
            reserved += item.bytes;
            if (item.failure)
            {
                firstFailure = std::min(firstFailure, item.index);
            }
            item.state = State::Done;
            // The lane can claim more work immediately, even with an unfinished queue head.
            changed.notify_all();
        }
    };
    const auto write = [&]()
    {
        std::unique_lock<std::mutex> lock(mutex);
        for (std::size_t index = 0; index < count; ++index)
        {
            {
                BenchmarkTimer timer(&timings.waitInputMs);
                changed.wait(lock, [&]()
                {
                    return stopped || (!queue.empty() && queue.front().state == State::Done);
                });
            }
            if (stopped)
            {
                return;
            }
            auto &item = queue.front();
            if (item.failure)
            {
                std::rethrow_exception(item.failure);
            }
            lock.unlock();
            if (library)
            {
                cv::Mat pixels;
                if (item.ok)
                {
                    const CpuActivity cpu;
                    cuda.saveLibraryImage(item.paths.first, item.paths.second, item.image, library->encoding, pixels, timings);
                }
                // Feature extraction must see the pixels decoded from the actual encoded library copy.
                library->accept(index, std::move(pixels));
            }
            else
            {
                const bool saved = [&]()
                {
                    const CpuActivity cpu;
                    return item.ok && cuda.saveStandaloneImage(item.paths.first, item.paths.second, item.image, timings);
                }();
                complete(saved);
            }
            lock.lock();
            reserved -= item.bytes;
            queue.pop_front();
            changed.notify_all();
        }
        stopped = true;
        changed.notify_all();
    };

    const auto roles = active.size() + 2;
    WorkerPool workers(static_cast<unsigned>(roles), WorkerPool::Work::PipelineRoles);
    workers.run(roles, [&](std::size_t role)
    {
        try
        {
            if (role == 0)
            {
                read();
            }
            else if (role + 1 == roles)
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
            std::lock_guard<std::mutex> lock(mutex);
            if (!failure)
            {
                failure = std::current_exception();
            }
            stopped = true;
            changed.notify_all();
        }
    });
    timings.cropMs += laneTimes[0].cropMs + laneTimes[1].cropMs;
    if (failure)
    {
        std::rethrow_exception(failure);
    }
}
} // namespace mosaicraft
