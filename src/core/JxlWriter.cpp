#include "JxlWriter.h"
#include "RuntimeContext.h"
#include "UnicodeIO.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <streambuf>
#include <jxl/encode.h>
#include <jxl/thread_parallel_runner.h>

namespace mosaicraft
{
namespace
{
class JxlMemory
{
public:
    explicit JxlMemory(size_t limit) : m_limit(limit)
    {
    }

    JxlMemoryManager manager()
    {
        return {this, allocate, release};
    }

    bool exhausted() const
    {
        return m_exhausted.load(std::memory_order_relaxed);
    }

private:
    struct alignas(std::max_align_t) Allocation
    {
        size_t size;
    };

    static void *allocate(void *opaque, size_t bytes) noexcept
    {
        auto &self = *static_cast<JxlMemory *>(opaque);
        auto used = self.m_used.load(std::memory_order_relaxed);
        for (;;)
        {
            if (self.m_limit - used < sizeof(Allocation) || bytes > self.m_limit - used - sizeof(Allocation))
            {
                self.m_exhausted.store(true, std::memory_order_relaxed);
                return nullptr;
            }
            if (self.m_used.compare_exchange_weak(used, used + bytes + sizeof(Allocation), std::memory_order_relaxed))
            {
                break;
            }
        }
        auto *buffer = std::malloc(sizeof(Allocation) + bytes);
        if (!buffer)
        {
            self.m_used.fetch_sub(bytes + sizeof(Allocation), std::memory_order_relaxed);
            self.m_exhausted.store(true, std::memory_order_relaxed);
            return nullptr;
        }
        auto *allocation = new (buffer) Allocation{bytes};
        return allocation + 1;
    }

    static void release(void *opaque, void *buffer) noexcept
    {
        if (buffer)
        {
            auto &self = *static_cast<JxlMemory *>(opaque);
            auto *allocation = static_cast<Allocation *>(buffer) - 1;
            self.m_used.fetch_sub(allocation->size + sizeof(Allocation), std::memory_order_relaxed);
            std::free(allocation);
        }
    }

    size_t m_limit;
    std::atomic_size_t m_used{0};
    std::atomic_bool m_exhausted{false};
};

struct JxlCallbacks
{
    cv::Size size;
    const std::function<void(cv::Rect, cv::Mat &)> &render;
    RuntimeContext *runtime;
    JxlMemoryManager memory;
    std::ostream &output;
    std::array<char, 64 * 1024> outputBuffer{};
    std::atomic_bool failed{false};
    std::exception_ptr failure;

    void captureFailure() noexcept
    {
        // 回调可能由库的工作线程执行。只保留首个异常，在 C 接口返回后重新抛出。
        if (!failed.exchange(true))
        {
            failure = std::current_exception();
        }
    }

    static void pixelFormat(void *, JxlPixelFormat *format) noexcept
    {
        *format = {3, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0};
    }

    static const void *read(void *opaque, size_t x, size_t y, size_t width, size_t height, size_t *stride) noexcept
    {
        auto &self = *static_cast<JxlCallbacks *>(opaque);
        if (self.failed.load())
        {
            return nullptr;
        }
        void *pixels = nullptr;
        try
        {
            if (self.runtime)
            {
                self.runtime->checkCanceled();
            }
            if (!width || !height || x >= size_t(self.size.width) || width > size_t(self.size.width) - x ||
                y >= size_t(self.size.height) || height > size_t(self.size.height) - y ||
                width > std::numeric_limits<size_t>::max() / 3 / height)
            {
                throw std::runtime_error("invalid JXL input rectangle");
            }
            *stride = width * 3;
            pixels = self.memory.alloc(self.memory.opaque, *stride * height);
            if (!pixels)
            {
                throw std::runtime_error("JXL input rectangles exceed the encoder memory budget");
            }
            const cv::Rect rect{int(x), int(y), int(width), int(height)};
            cv::Mat rgb(rect.size(), CV_8UC3, pixels, *stride);
            self.render(rect, rgb);
            return pixels;
        }
        catch (...)
        {
            self.memory.free(self.memory.opaque, pixels);
            self.captureFailure();
            return nullptr;
        }
    }

    static void release(void *opaque, const void *pixels) noexcept
    {
        auto &self = *static_cast<JxlCallbacks *>(opaque);
        self.memory.free(self.memory.opaque, const_cast<void *>(pixels));
    }

    static void *buffer(void *opaque, size_t *bytes) noexcept
    {
        auto &self = *static_cast<JxlCallbacks *>(opaque);
        try
        {
            if (self.runtime)
            {
                self.runtime->checkCanceled();
            }
            if (!self.failed.load() && self.output)
            {
                *bytes = std::min(*bytes, self.outputBuffer.size());
                return self.outputBuffer.data();
            }
        }
        catch (...)
        {
            self.captureFailure();
        }
        *bytes = 0;
        return nullptr;
    }

    static void write(void *opaque, size_t bytes) noexcept
    {
        auto &self = *static_cast<JxlCallbacks *>(opaque);
        try
        {
            self.output.write(self.outputBuffer.data(), static_cast<std::streamsize>(bytes));
        }
        catch (...)
        {
            self.captureFailure();
        }
    }

    static void seek(void *opaque, uint64_t position) noexcept
    {
        auto &self = *static_cast<JxlCallbacks *>(opaque);
        try
        {
            if (position > uint64_t(std::numeric_limits<std::streamoff>::max()))
            {
                throw std::runtime_error("JXL output position exceeds the file offset limit");
            }
            self.output.seekp(static_cast<std::streamoff>(position));
        }
        catch (...)
        {
            self.captureFailure();
        }
    }

    static void finalizePosition(void *, uint64_t) noexcept
    {
        // 临时成品需要在编码结束后才发布，无需提前交付已写出的区间。
    }
};
// 抽样沿用可定位的 JXL 输出，允许编码器先越过头部再回填，只记录实际写到的最大位置。
class JxlSizeSink : public std::streambuf
{
public:
    uint64_t size() const
    {
        return static_cast<uint64_t>(m_size);
    }

protected:
    std::streamsize xsputn(const char *, std::streamsize bytes) override
    {
        if (bytes > std::numeric_limits<std::streamoff>::max() - m_position)
        {
            return 0;
        }
        m_position += bytes;
        m_size = std::max(m_size, m_position);
        return bytes;
    }

    pos_type seekpos(pos_type position, std::ios::openmode) override
    {
        if (static_cast<std::streamoff>(position) < 0)
        {
            return pos_type(-1);
        }
        m_position = static_cast<std::streamoff>(position);
        return position;
    }

private:
    std::streamoff m_position = 0, m_size = 0;
};

void encodeJxl(std::ostream &output, cv::Size size, int quality, unsigned threads, size_t memoryBudget,
               const std::function<void(cv::Rect, cv::Mat &)> &render, RuntimeContext *runtime)
{
    JxlMemory memory(memoryBudget);
    auto manager = memory.manager();
    JxlCallbacks callbacks{size, render, runtime, manager, output};
    std::unique_ptr<void, decltype(&JxlThreadParallelRunnerDestroy)> runner(
        threads > 1 ? JxlThreadParallelRunnerCreate(&manager, threads - 1) : nullptr, JxlThreadParallelRunnerDestroy);
    std::unique_ptr<JxlEncoder, decltype(&JxlEncoderDestroy)> encoder(JxlEncoderCreate(&manager), JxlEncoderDestroy);
    if (!encoder || (threads > 1 && !runner))
    {
        throw std::runtime_error("cannot allocate JXL encoder");
    }
    auto check = [&](JxlEncoderStatus status)
    {
        if (callbacks.failure)
        {
            std::rethrow_exception(callbacks.failure);
        }
        if (!callbacks.output)
        {
            throw std::runtime_error("JXL output write or seek failed");
        }
        if (status != JXL_ENC_SUCCESS)
        {
            if (memory.exhausted())
            {
                throw std::runtime_error("JXL encoding exceeds the encoder memory budget");
            }
            throw std::runtime_error("JXL encoder error " + std::to_string(JxlEncoderGetError(encoder.get())));
        }
    };
    if (runner)
    {
        check(JxlEncoderSetParallelRunner(encoder.get(), JxlThreadParallelRunner, runner.get()));
    }
    JxlBasicInfo info;
    JxlEncoderInitBasicInfo(&info);
    info.xsize = static_cast<uint32_t>(size.width);
    info.ysize = static_cast<uint32_t>(size.height);
    info.bits_per_sample = 8;
    const bool lossless = quality == 100;
    info.uses_original_profile = lossless ? JXL_TRUE : JXL_FALSE;
    check(JxlEncoderSetBasicInfo(encoder.get(), &info));
    JxlColorEncoding color;
    JxlColorEncodingSetToSRGB(&color, JXL_FALSE);
    check(JxlEncoderSetColorEncoding(encoder.get(), &color));

    auto *frame = JxlEncoderFrameSettingsCreate(encoder.get(), nullptr);
    if (!frame)
    {
        throw std::runtime_error("cannot allocate JXL frame settings");
    }
    // 固定全分辨率采样，避免低质量触发自动重采样并退回整帧。
    check(JxlEncoderFrameSettingsSetOption(frame, JXL_ENC_FRAME_SETTING_EFFORT, 3));
    check(JxlEncoderFrameSettingsSetOption(frame, JXL_ENC_FRAME_SETTING_BUFFERING, 2));
    check(JxlEncoderFrameSettingsSetOption(frame, JXL_ENC_FRAME_SETTING_RESAMPLING, 1));
    if (lossless)
    {
        check(JxlEncoderSetFrameLossless(frame, JXL_TRUE));
    }
    else
    {
        check(JxlEncoderSetFrameDistance(frame, JxlEncoderDistanceFromQuality(static_cast<float>(quality))));
    }
    check(JxlEncoderSetOutputProcessor(encoder.get(),
        {&callbacks, JxlCallbacks::buffer, JxlCallbacks::write, JxlCallbacks::seek, JxlCallbacks::finalizePosition}));
    check(JxlEncoderAddChunkedFrame(frame, JXL_TRUE,
        {&callbacks, JxlCallbacks::pixelFormat, JxlCallbacks::read, nullptr, nullptr, JxlCallbacks::release}));
}
} // namespace

void writeJxl(const std::string &path, cv::Size size, int quality, unsigned threads, size_t memoryBudget,
              const std::function<void(cv::Rect, cv::Mat &)> &render, RuntimeContext *runtime)
{
    std::ofstream output(u8path(path), std::ios::binary);
    if (!output)
    {
        throw std::runtime_error("cannot open JXL output");
    }
    encodeJxl(output, size, quality, threads, memoryBudget, render, runtime);
    output.close();
    if (!output)
    {
        throw std::runtime_error("cannot finalize JXL output");
    }
}

uint64_t measureJxl(cv::Size size, int quality, const std::function<void(cv::Rect, cv::Mat &)> &render,
                    RuntimeContext *runtime)
{
    JxlSizeSink sink;
    std::ostream output(&sink);
    encodeJxl(output, size, quality, 1, 256 * 1024 * 1024, render, runtime);
    return sink.size();
}
} // namespace mosaicraft
