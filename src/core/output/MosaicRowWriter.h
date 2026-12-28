#pragma once

#include "OutputEncoding.h"

#include <array>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>

namespace mosaicraft
{
class PngStreamWriter;
class JpgStreamWriter;
class BigTiffWriter;

namespace output_detail
{
class MosaicRowWriter
{
public:
    MosaicRowWriter(const MosaicEngine::Config &config, const detail::OutputPlan &plan, const OutputBudget &budget,
                    OutputStats &stats, RuntimeContext *runtime, WorkerPool *pool, int quality, bool rgbOutput);
    ~MosaicRowWriter();

    void openWriter();
    void writeRows(const cv::Mat &rows, int offset);
    void encodedRows(int rows) const;
    void finish();

    template<class Fill, class Preview>
    void writeStream(int tilesY, int tileH, bool sequential, const Fill &fill, const Preview &previewRows)
    {
        const int width = plan.width;
        if (sequential)
        {
            // PNG 拼贴与并行编码复用同一线程池，不在同一时刻各占一套线程。
            // 显式线程预算的串行编码也保留现有的分阶段行为。
            cv::Mat rows(tileH, width, CV_8UC3);
            for (int y = 0; y < tilesY; ++y)
            {
                const auto start = now();
                fill(rows, y);
                stats.placementMs += elapsed(start);
                const auto writing = now();
                writeRows(rows, y * tileH);
                previewRows(rows, y * tileH);
                stats.encodingMs += elapsed(writing);
            }
        }
        else
        {
            stats.parallelStream = true;
            std::array<cv::Mat, 2> rows{cv::Mat(tileH, width, CV_8UC3), cv::Mat(tileH, width, CV_8UC3)};
            std::array<bool, 2> ready{false, false};
            std::mutex mutex;
            std::condition_variable changed;
            bool stop = false;
            std::exception_ptr error;
            // 一条生产线程协调固定工作池；两个槽位限制预取内存和背压。
            std::thread producer(
                [&]()
                {
                    try
                    {
                        for (int y = 0; y < tilesY; ++y)
                        {
                            const int slot = y % 2;
                            std::unique_lock<std::mutex> lock(mutex);
                            const auto waitStart = now();
                            changed.wait(lock, [&]() { return stop || !ready[slot]; });
                            stats.producerWaitMs += elapsed(waitStart);
                            if (stop)
                            {
                                return;
                            }
                            lock.unlock();
                            const auto start = now();
                            fill(rows[slot], y);
                            stats.placementMs += elapsed(start);
                            lock.lock();
                            ready[slot] = true;
                            changed.notify_all();
                        }
                    }
                    catch (...)
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        error = std::current_exception();
                        changed.notify_all();
                    }
                });
            try
            {
                for (int y = 0; y < tilesY; ++y)
                {
                    const int slot = y % 2;
                    std::unique_lock<std::mutex> lock(mutex);
                    const auto waitStart = now();
                    changed.wait(lock, [&]() { return ready[slot] || error; });
                    stats.consumerWaitMs += elapsed(waitStart);
                    if (error)
                    {
                        std::rethrow_exception(error);
                    }
                    lock.unlock();
                    const auto start = now();
                    writeRows(rows[slot], y * tileH);
                    previewRows(rows[slot], y * tileH);
                    stats.encodingMs += elapsed(start);
                    lock.lock();
                    ready[slot] = false;
                    changed.notify_all();
                }
            }
            catch (...)
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    stop = true;
                }
                changed.notify_all();
                producer.join();
                throw;
            }
            producer.join();
        }
    }

private:
    Clock::time_point now() const { return config.benchmark ? Clock::now() : Clock::time_point{}; }
    double elapsed(Clock::time_point start) const { return config.benchmark ? milliseconds(start) : 0.0; }

    const MosaicEngine::Config &config;
    const detail::OutputPlan &plan;
    const OutputBudget &budget;
    OutputStats &stats;
    RuntimeContext *runtime;
    WorkerPool *pool;
    int quality;
    bool rgbOutput;
    std::unique_ptr<PngStreamWriter> png;
    std::unique_ptr<ParallelPngWriter> parallelPng;
    std::unique_ptr<JpgStreamWriter> jpg;
    std::unique_ptr<BigTiffWriter> tiff;
    cv::Mat rgb;
};
} // namespace output_detail
} // namespace mosaicraft
