#include "ImageFile.h"
#include "HostMemory.h"
#include "JxlMemory.h"
#include "ProcessResources.h"
#include <jxl/decode.h>
#include <jxl/thread_parallel_runner.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <random>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#include <sys/mman.h>
#include <fcntl.h>
#endif

namespace mosaicraft
{
namespace
{
using Temp = std::unique_ptr<FILE, decltype(&std::fclose)>;

Temp temporary(uint64_t bytes)
{
    const auto dir = std::filesystem::temp_directory_path();
    if (std::filesystem::space(dir).available < bytes)
    {
        throw std::runtime_error("not enough temporary disk space for JPEG XL pixel cache");
    }
    // 让系统在最后一个句柄关闭时删除文件，包括进程意外退出。
#ifdef _WIN32
    std::random_device random;
    const auto path = dir / ("mosaicraft-" + std::to_string(random()) + "-" + std::to_string(random()) + ".tmp");
    int fd = -1;
    if (_wsopen_s(&fd, path.c_str(), _O_CREAT | _O_EXCL | _O_BINARY | _O_RDWR | _O_TEMPORARY,
                  _SH_DENYRW, _S_IREAD | _S_IWRITE))
    {
        throw std::runtime_error("cannot create JPEG XL cache");
    }
    Temp file(_fdopen(fd, "w+b"), std::fclose);
    if (!file)
    {
        _close(fd);
    }
#else
    auto path = (dir / "mosaicraft-XXXXXX").string();
    const int fd = mkstemp(path.data());
    if (fd < 0)
    {
        throw std::runtime_error("cannot create JPEG XL cache");
    }
    unlink(path.c_str());
    Temp file(fdopen(fd, "w+b"), std::fclose);
    if (!file)
    {
        close(fd);
    }
#endif
    if (!file)
    {
        throw std::runtime_error("cannot open JPEG XL cache");
    }
    return file;
}

// Modular 等码流可能在第一次像素回调前申请多个全尺寸平面。
// 只把大工作区映射到临时文件，零碎分配继续走与编码器共用的物理内存预算。
class DecoderMemory
{
    struct alignas(std::max_align_t) Header
    {
        size_t length;
        bool mapped;
    };

    JxlMemory heap;
    JxlMemoryManager memory;
    uint64_t reservedDisk;
    std::atomic_uint64_t mapped{0}, mappedPeak{0};
    std::atomic_bool failed{false};

    static void *map(size_t bytes, uint64_t reserve)
    {
        auto file = temporary(bytes + reserve);
#ifdef _WIN32
        const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file.get())));
        const auto section = CreateFileMappingW(handle, nullptr, PAGE_READWRITE,
                                                 DWORD(uint64_t(bytes) >> 32), DWORD(bytes), nullptr);
        if (!section)
        {
            return nullptr;
        }
        auto *base = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, bytes);
        CloseHandle(section);
        return base;
#else
        const int fd = fileno(file.get());
#ifdef __APPLE__
        fstore_t space{};
        space.fst_flags = F_ALLOCATEALL;
        space.fst_posmode = F_PEOFPOSMODE;
        space.fst_length = off_t(bytes);
        if (fcntl(fd, F_PREALLOCATE, &space) < 0 || ftruncate(fd, off_t(bytes)))
#else
        if (posix_fallocate(fd, 0, off_t(bytes)))
#endif
        {
            return nullptr;
        }
        auto *base = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        return base == MAP_FAILED ? nullptr : base;
#endif
    }

    static void *allocate(void *context, size_t bytes) noexcept
    {
        auto &self = *static_cast<DecoderMemory *>(context);
        if (bytes > SIZE_MAX - sizeof(Header))
        {
            return nullptr;
        }
        const auto length = sizeof(Header) + bytes;
        const bool toDisk = self.reservedDisk && length >= 16 * hostMiB;
        void *base = nullptr;
        try
        {
            if (toDisk)
            {
                if (length <= UINT64_MAX - self.reservedDisk)
                {
                    base = map(length, self.reservedDisk);
                }
                if (base)
                {
                    const auto total = self.mapped.fetch_add(length) + length;
                    auto peak = self.mappedPeak.load();
                    while (peak < total && !self.mappedPeak.compare_exchange_weak(peak, total))
                    {
                    }
                }
            }
            else
            {
                base = self.memory.alloc(self.memory.opaque, length);
            }
        }
        catch (...)
        {
            // C 回调不能传播临时目录或文件系统异常。
        }
        if (!base)
        {
            self.failed = true;
            return nullptr;
        }
        return new (base) Header{length, toDisk} + 1;
    }

    static void release(void *context, void *data) noexcept
    {
        if (!data)
        {
            return;
        }
        auto &self = *static_cast<DecoderMemory *>(context);
        auto *block = static_cast<Header *>(data) - 1;
        if (block->mapped)
        {
            self.mapped -= block->length;
#ifdef _WIN32
            UnmapViewOfFile(block);
#else
            munmap(block, block->length);
#endif
        }
        else
        {
            self.memory.free(self.memory.opaque, block);
        }
    }

public:
    DecoderMemory(size_t limit, uint64_t disk) : heap(limit), memory(heap.manager()), reservedDisk(disk)
    {
    }
    JxlMemoryManager manager()
    {
        return {this, allocate, release};
    }
    bool exhausted() const
    {
        return failed || heap.exhausted();
    }
    size_t peak() const
    {
        return heap.peak();
    }
    uint64_t mappedBytes() const
    {
        return mappedPeak.load();
    }
};

// 每个块紧密排列，边块不补齐。偏移可从坐标直接推导，无需常驻整张索引。
class PixelStore
{
    static constexpr int side = 512;
    cv::Size size;
    cv::Mat pixels;
    Temp file{nullptr, std::fclose};

    void transfer(int x, int y, int length, uint8_t *data, bool writing)
    {
        while (length)
        {
            const int left = x / side * side, top = y / side * side;
            const int w = std::min(side, size.width - left), h = std::min(side, size.height - top);
            const size_t n = std::min(length, left + w - x);
            const auto offset = (int64_t(top) * size.width + int64_t(left) * h + (y - top) * w + x - left) * 3;
#ifdef _WIN32
            const auto error = _fseeki64(file.get(), offset, SEEK_SET);
#else
            const auto error = fseeko(file.get(), offset, SEEK_SET);
#endif
            if (error || (writing ? std::fwrite(data, 3, n, file.get()) : std::fread(data, 3, n, file.get())) != n)
            {
                throw std::runtime_error("JPEG XL cache I/O failed, check temporary disk space");
            }
            data += n * 3;
            length -= int(n);
            x += int(n);
        }
    }

public:
    PixelStore(const ImageMetadata &info, const ImageRead &task) : size(info.size())
    {
        HostAllocation pending;
        if (info.bytes() <= task.budget() && (info.bytes() <= hostMiB || pending.grow(info.bytes())))
        {
            pixels.create(size, CV_8UC3);
        }
        else
        {
            file = temporary(info.bytes());
        }
    }

    bool onDisk() const
    {
        return bool(file);
    }

    void write(int x, int y, int count, const uint8_t *rgb)
    {
        thread_local std::array<uint8_t, side * 3> buffer;
        while (count)
        {
            const int n = std::min(count, side);
            auto *dst = file ? buffer.data() : pixels.ptr(y) + x * 3;
            for (int i = 0; i < n; ++i)
            {
                dst[i * 3] = rgb[2];
                dst[i * 3 + 1] = rgb[1];
                dst[i * 3 + 2] = rgb[0];
                rgb += 3;
            }
            if (file)
            {
                transfer(x, y, n, dst, true);
            }
            x += n;
            count -= n;
        }
    }

    cv::Mat region(cv::Rect r)
    {
        if (!file)
        {
            return pixels(r);
        }
        cv::Mat output(r.size(), CV_8UC3);
        for (int y = 0; y < r.height; ++y)
        {
            transfer(r.x, r.y + y, r.width, output.ptr(y), false);
        }
        return output;
    }
};

class JxlSource final : public ImageSource
{
    ImageInput file;
    std::mutex mutex;
    std::unique_ptr<PixelStore> pixels;
    std::atomic_uint64_t peak{0}, disk{0}, mapped{0};

    struct Output
    {
        PixelStore &store;
        const ImageRead &task;
        const ImageMetadata &info;
        void *runner;
        std::mutex lock;
        uint64_t completed = 0;
        std::exception_ptr error;

        // 一次 ProcessInput 可能处理整帧。分批调用同一线程池，批间检查取消，
        // 并且只在首批初始化 libjxl 的线程私有状态。
        static JxlParallelRetCode run(void *context, void *opaque, JxlParallelRunInit init,
                                      JxlParallelRunFunction func, uint32_t begin, uint32_t end) noexcept
        {
            auto &out = *static_cast<Output *>(context);
            while (begin < end)
            {
                try
                {
                    if (out.task.check)
                    {
                        out.task.check();
                    }
                }
                catch (...)
                {
                    out.error = std::current_exception();
                    return JXL_PARALLEL_RET_RUNNER_ERROR;
                }
                const auto next = begin + std::min<uint32_t>(end - begin, 64);
                const auto status = JxlThreadParallelRunner(out.runner, opaque, init, func, begin, next);
                if (status != JXL_PARALLEL_RET_SUCCESS || out.error)
                {
                    return out.error ? JXL_PARALLEL_RET_RUNNER_ERROR : status;
                }
                init = [](void *, size_t)
                {
                    return JXL_PARALLEL_RET_SUCCESS;
                };
                begin = next;
            }
            return JXL_PARALLEL_RET_SUCCESS;
        }

        static void receive(void *opaque, size_t x, size_t y, size_t n, const void *data) noexcept
        {
            auto &out = *static_cast<Output *>(opaque);
            // libjxl 可并行递交不相交的行段；文件位置与进度共享，异常不能跨 C 边界。
            std::lock_guard guard(out.lock);
            if (out.error)
            {
                return;
            }
            try
            {
                if (y >= out.info.height || x > out.info.width || n > out.info.width - x)
                {
                    throw std::runtime_error("invalid JPEG XL output coordinates");
                }
                out.store.write(int(x), int(y), int(n), static_cast<const uint8_t *>(data));
                const auto before = out.completed;
                out.completed += n;
                if (before / hostMiB != out.completed / hostMiB)
                {
                    out.task.update("jxl_pixels", out.completed, out.info.width * out.info.height);
                }
            }
            catch (...)
            {
                out.error = std::current_exception();
            }
        }
    };

    void process(PixelStore *store, const ImageRead &task)
    {
        DecoderMemory memory(std::max<size_t>(ImageRead{}.budget() * 4, 16 * hostMiB),
                             store && store->onDisk() ? info.bytes() : 0);
        auto manager = memory.manager();
        const auto workers = std::min(4u, cpuLimit(task.threads));
        const bool large = store && info.bytes() >= 3 * hostMiB;
        std::unique_ptr<void, decltype(&JxlThreadParallelRunnerDestroy)> runner(
            large ? JxlThreadParallelRunnerCreate(&manager, workers > 1 ? workers : 0) : nullptr,
            JxlThreadParallelRunnerDestroy);
        std::unique_ptr<Output> out;
        if (store)
        {
            out.reset(new Output{*store, task, info, runner.get()});
            task.update("jxl_pixels", 0, info.width * info.height);
        }
        std::unique_ptr<JxlDecoder, decltype(&JxlDecoderDestroy)> decoder(JxlDecoderCreate(&manager), JxlDecoderDestroy);
        auto *d = decoder.get();
        const auto fail = [&]
        {
            throw std::runtime_error(memory.exhausted() ? "JPEG XL decoder exceeded available working memory or temporary disk space" :
                "libjxl cannot decode this stream (damaged data or unsupported JPEG XL dimensions/features)");
        };
        if (!d || (large && (!runner || JxlDecoderSetParallelRunner(d, Output::run, out.get()) != JXL_DEC_SUCCESS)) ||
            JxlDecoderSetUnpremultiplyAlpha(d, JXL_TRUE) != JXL_DEC_SUCCESS ||
            JxlDecoderSubscribeEvents(d, JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FULL_IMAGE) != JXL_DEC_SUCCESS)
        {
            fail();
        }
        std::vector<uint8_t> buffer(size_t(std::min<uint64_t>(file->length, hostMiB)));
        uint64_t offset = 0;
        size_t supplied = 0;
        for (;;)
        {
            if (task.check)
            {
                task.check();
            }
            const auto status = JxlDecoderProcessInput(d);
            peak = std::max(peak.load(), uint64_t(memory.peak()));
            mapped = std::max(mapped.load(), memory.mappedBytes());
            if (out && out->error)
            {
                std::rethrow_exception(out->error);
            }
            if (status == JXL_DEC_NEED_MORE_INPUT)
            {
                const auto remain = JxlDecoderReleaseInput(d);
                if (remain > supplied || remain == buffer.size() || offset == file->length)
                {
                    fail();
                }
                std::memmove(buffer.data(), buffer.data() + supplied - remain, remain);
                const auto n = size_t(std::min<uint64_t>(buffer.size() - remain, file->length - offset));
                file->read(offset, buffer.data() + remain, n);
                offset += n;
                supplied = remain + n;
                if (JxlDecoderSetInput(d, buffer.data(), supplied) != JXL_DEC_SUCCESS)
                {
                    fail();
                }
                if (offset == file->length)
                {
                    JxlDecoderCloseInput(d);
                }
            }
            else if (status == JXL_DEC_BASIC_INFO)
            {
                JxlBasicInfo basic{};
                if (JxlDecoderGetBasicInfo(d, &basic) != JXL_DEC_SUCCESS)
                {
                    fail();
                }
                if (store)
                {
                    if (info.width != basic.xsize || info.height != basic.ysize)
                    {
                        fail();
                    }
                    continue;
                }
                // libjxl 默认已按方向元数据交换尺寸并重排行段。
                info.width = basic.xsize;
                info.height = basic.ysize;
                info.size();
                info.format = "jxl";
                info.bitDepth = basic.bits_per_sample;
                info.hasAlpha = basic.alpha_bits != 0;
                info.channels = basic.num_color_channels + info.hasAlpha;
                info.isAnimated = basic.have_animation != 0;
            }
            else if (status == JXL_DEC_COLOR_ENCODING && !store)
            {
                size_t size = 0;
                if (JxlDecoderGetICCProfileSize(d, JXL_COLOR_PROFILE_TARGET_ORIGINAL, &size) == JXL_DEC_SUCCESS && size)
                {
                    info.icc.resize(size);
                    if (JxlDecoderGetColorAsICCProfile(d, JXL_COLOR_PROFILE_TARGET_ORIGINAL,
                                                      info.icc.data(), size) != JXL_DEC_SUCCESS)
                    {
                        fail();
                    }
                    info.colorSpace = "ICC";
                }
                return;
            }
            else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER)
            {
                const JxlPixelFormat format{3, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0};
                if (!out || JxlDecoderSetImageOutCallback(d, &format, Output::receive, out.get()) != JXL_DEC_SUCCESS)
                {
                    fail();
                }
            }
            else if (status == JXL_DEC_FULL_IMAGE && out && out->completed == info.width * info.height)
            {
                task.update("jxl_pixels", out->completed, out->completed);
                return;
            }
            else if (status != JXL_DEC_COLOR_ENCODING)
            {
                fail();
            }
        }
    }

    cv::Mat read(cv::Rect rect, const ImageRead &task) override
    {
        std::lock_guard lock(mutex);
        if (!pixels)
        {
            auto next = std::make_unique<PixelStore>(info, task);
            process(next.get(), task);
            disk = next->onDisk() ? info.bytes() : 0;
            pixels = std::move(next);
        }
        return pixels->region(rect);
    }

public:
    JxlSource(ImageInput input, const ImageRead &task) : file(std::move(input))
    {
        process(nullptr, task);
    }

    uint64_t diskBytes() const override
    {
        return disk.load();
    }
    uint64_t decoderPeakBytes() const override
    {
        return peak.load();
    }
    uint64_t decoderMappedBytes() const override
    {
        return mapped.load();
    }
};
} // namespace

std::shared_ptr<ImageSource> openJxl(ImageInput file, const ImageRead &task)
{
    return std::make_shared<JxlSource>(std::move(file), task);
}
} // namespace mosaicraft
