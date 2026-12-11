#include "AvifWriter.h"

#include "AvifTileEncoder.h"
#include "RuntimeContext.h"
#include "UnicodeIO.h"
#include <algorithm>
#include <array>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace mosaicraft
{
namespace
{
using Bytes = AvifBytes;

struct Boxes : std::vector<uint8_t>
{
    void number(uint64_t value, unsigned width)
    {
        for (unsigned n = width; n > 0; --n)
        {
            push_back(uint8_t(value >> ((n - 1) * 8)));
        }
    }

    void name(std::string_view value) { insert(end(), value.begin(), value.end()); }
    void append(Bytes bytes) { insert(end(), bytes.begin(), bytes.end()); }

    template<class Write>
    void box(std::string_view type, Write write)
    {
        const auto start = size();
        number(0, 4);
        name(type);
        write();
        const auto length = size() - start;
        for (unsigned n = 0; n < 4; ++n)
        {
            (*this)[start + n] = uint8_t(length >> ((3 - n) * 8));
        }
    }
};

class PartialFile
{
public:
    explicit PartialFile(const std::string &path) : destination(u8path(path))
    {
        static std::atomic<uint64_t> sequence{0};
        auto parent = destination.parent_path();
        if (parent.empty())
        {
            parent = ".";
        }
        // create_directory 占用唯一名字，保证多进程同时输出也不会截断彼此的文件。
        for (;;)
        {
            const auto time = std::chrono::steady_clock::now().time_since_epoch().count();
            work = parent / (".mosaicraft-avif-" + std::to_string(time) + "-" + std::to_string(sequence++) + ".part");
            if (std::filesystem::create_directory(work))
            {
                break;
            }
        }
    }

    ~PartialFile()
    {
        std::error_code ignored;
        std::filesystem::remove(file(), ignored);
        std::filesystem::remove(work, ignored);
    }

    std::filesystem::path file() const { return work / "image.avif"; }

    void commit()
    {
#ifdef _WIN32
        if (!MoveFileExW(file().c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            throw std::system_error(int(GetLastError()), std::system_category(), "cannot publish AVIF " + pathToUtf8(destination));
        }
#else
        std::filesystem::rename(file(), destination);
#endif
    }

private:
    std::filesystem::path destination, work;
};

class Muxer
{
public:
    Muxer(std::ofstream &file, const AvifGridPlan &plan) : file_(file), plan_(plan), items_(plan.count() + 1)
    {
        Boxes header;
        header.box("ftyp", [&]
        {
            header.name("avif");
            header.number(0, 4);
            header.name("avifmif1miaf");
        });
        append(header);
        metaStart_ = position_;
        // 每项最多使用 64 字节元数据，余量用于共享属性和完整 box 头。
        mdatStart_ = metaStart_ + 8192 + items_.size() * 64;
        seek(mdatStart_);
        append(std::array<uint8_t, 16>{});
        Boxes grid;
        grid.number(1, 2); // version 0, large output dimensions
        grid.number(plan.rows - 1, 1);
        grid.number(plan.columns - 1, 1);
        grid.number(plan.size.width, 4);
        grid.number(plan.size.height, 4);
        locate(0, grid);
    }

    void tile(unsigned index, const EncodedAvifTile &tile)
    {
        if (properties_.empty())
        {
            Boxes size;
            size.box("ispe", [&]
            {
                size.number(0, 4);
                size.number(plan_.size.width, 4);
                size.number(plan_.size.height, 4);
            });
            properties_ = {std::move(size), tile.dimensions, tile.pixels, tile.color};
        }
        if (tile.dimensions != properties_[1] || tile.pixels != properties_[2] || tile.color != properties_[3])
        {
            throw std::runtime_error("AVIF Grid tiles have inconsistent dimensions or color properties");
        }
        auto config = std::find(properties_.begin() + 4, properties_.end(), tile.config);
        if (config == properties_.end())
        {
            if (properties_.size() == 127)
            {
                throw std::runtime_error("too many distinct AVIF codec configurations");
            }
            items_.at(index + 1).config = unsigned(properties_.size() + 1);
            properties_.push_back(tile.config);
        }
        else
        {
            items_.at(index + 1).config = unsigned(config - properties_.begin() + 1);
        }
        locate(index + 1, tile.payload);
    }

    uint64_t bytes() const { return position_; }

    void finish()
    {
        Boxes b;
        const bool wide = items_.size() > 65535;
        const unsigned idWidth = wide ? 4 : 2;
        b.box("meta", [&]
        {
            b.number(0, 4);
            b.box("hdlr", [&]
            {
                b.number(0, 8);
                b.name("pict");
                b.number(0, 8);
                b.number(0, 5);
            });
            b.box("pitm", [&]
            {
                b.number(wide, 1);
                b.number(0, 3);
                b.number(1, idWidth);
            });
            b.box("iloc", [&]
            {
                b.number(wide ? 2 : 0, 1);
                b.number(0, 3);
                b.number(0x8800, 2);
                b.number(items_.size(), idWidth);
                for (size_t i = 0; i < items_.size(); ++i)
                {
                    const auto &item = items_[i];
                    if (!item.length)
                    {
                        throw std::runtime_error("missing AVIF Grid tile");
                    }
                    b.number(i + 1, idWidth);
                    b.number(0, wide ? 4 : 2);
                    b.number(1, 2);
                    b.number(item.offset, 8);
                    b.number(item.length, 8);
                }
            });
            b.box("iinf", [&]
            {
                b.number(wide, 1);
                b.number(0, 3);
                b.number(items_.size(), idWidth);
                for (size_t i = 0; i < items_.size(); ++i)
                {
                    b.box("infe", [&]
                    {
                        b.number(wide ? 3 : 2, 1);
                        b.number(i != 0, 3); // 隐藏独立编码块，只显示派生网格。
                        b.number(i + 1, idWidth);
                        b.number(0, 2);
                        b.name(i ? "av01" : "grid");
                        b.number(0, 1);
                    });
                }
            });
            b.box("iref", [&]
            {
                b.number(wide, 1);
                b.number(0, 3);
                b.box("dimg", [&]
                {
                    b.number(1, idWidth);
                    b.number(plan_.count(), 2);
                    for (size_t i = 1; i < items_.size(); ++i)
                    {
                        b.number(i + 1, idWidth);
                    }
                });
            });
            b.box("iprp", [&]
            {
                b.box("ipco", [&]
                {
                    for (const auto &property : properties_)
                    {
                        b.append(property);
                    }
                });
                b.box("ipma", [&]
                {
                    b.number(wide, 1);
                    b.number(0, 3);
                    b.number(items_.size(), 4);
                    for (size_t i = 0; i < items_.size(); ++i)
                    {
                        b.number(i + 1, idWidth);
                        b.number(i ? 4 : 3, 1);
                        b.number(i ? 2 : 1, 1);
                        b.number(3, 1);
                        b.number(4, 1);
                        if (i)
                        {
                            b.number(0x80 | items_[i].config, 1);
                        }
                    }
                });
            });
        });
        const auto spare = mdatStart_ - metaStart_;
        if (b.size() + 8 > spare)
        {
            throw std::runtime_error("AVIF Grid metadata exceeds reserved space");
        }
        const auto end = position_;
        seek(metaStart_);
        append(b);
        Boxes header;
        header.number(spare - b.size(), 4);
        header.name("free");
        append(header);
        seek(mdatStart_);
        header.clear();
        header.number(1, 4);
        header.name("mdat");
        header.number(end - mdatStart_, 8);
        append(header);
    }

private:
    struct Item
    {
        uint64_t offset = 0, length = 0;
        unsigned config = 0;
    };

    void seek(uint64_t offset)
    {
        file_.seekp(std::streamoff(offset));
        position_ = offset;
    }

    void append(Bytes data)
    {
        if (data.size() > uint64_t(INT64_MAX) - position_)
        {
            throw std::runtime_error("AVIF file exceeds 64-bit seek range");
        }
        file_.write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));
        position_ += data.size();
    }

    void locate(unsigned index, Bytes data)
    {
        items_.at(index).offset = position_;
        items_[index].length = data.size();
        append(data);
    }

    std::ofstream &file_;
    AvifGridPlan plan_;
    std::vector<Item> items_;
    std::vector<std::vector<uint8_t>> properties_;
    uint64_t position_ = 0, metaStart_ = 0, mdatStart_ = 0;
};

void encodeGrid(std::ofstream &file, const AvifGridPlan &plan, const AvifEncodingOptions &options,
                int quality, const AvifRender &render, RuntimeContext *runtime)
{
    Muxer muxer(file, plan);
    struct Slot
    {
        unsigned index = 0;
        std::optional<EncodedAvifTile> tile;
    };
    std::vector<Slot> slots(plan.workers);
    std::mutex mutex;
    std::condition_variable changed;
    bool stop = false;
    unsigned next = 0;
    std::exception_ptr error;
    std::vector<std::thread> threads;
    const auto cancel = [&]()
    {
        if (runtime)
        {
            runtime->checkCanceled();
        }
    };
    const auto join = [&]()
    {
        {
            std::lock_guard lock(mutex);
            stop = true;
        }
        changed.notify_all();
        for (auto &thread : threads)
        {
            thread.join();
        }
    };
    try
    {
        for (auto &slot : slots)
        {
            threads.emplace_back([&slot, &render, &plan, &options, &quality, &changed, &mutex, &stop, &next, &error, &cancel]()
            {
                try
                {
                    cv::Mat rgb;
                    for (;;)
                    {
                        unsigned index;
                        {
                            std::unique_lock lock(mutex);
                            changed.wait(lock, [&] { return stop || !slot.tile; });
                            if (stop || next == plan.count())
                            {
                                return;
                            }
                            index = next++;
                        }
                        cancel();
                        render(plan.region(index), plan.tile, rgb);
                        cancel();
                        auto tile = extractAvifTile(encodeAvif(rgb, plan, options, quality));
                        {
                            std::lock_guard lock(mutex);
                            slot.index = index;
                            slot.tile.emplace(std::move(tile));
                        }
                        changed.notify_all();
                    }
                }
                catch (...)
                {
                    {
                        std::lock_guard lock(mutex);
                        if (!error)
                        {
                            error = std::current_exception();
                        }
                        stop = true;
                    }
                    changed.notify_all();
                }
            });
        }
        for (unsigned written = 0; written < plan.count();)
        {
            cancel();
            std::unique_lock lock(mutex);
            if (error)
            {
                std::rethrow_exception(error);
            }
            auto ready = std::find_if(slots.begin(), slots.end(), [](const auto &slot) { return bool(slot.tile); });
            if (ready == slots.end())
            {
                changed.wait_for(lock, std::chrono::milliseconds(100));
                continue;
            }
            const auto index = ready->index;
            auto tile = std::move(*ready->tile);
            lock.unlock();
            // 持有槽位直到写盘完成，使编码中和等待落盘的项共用同一内存额度。
            muxer.tile(index, tile);
            tile.source.reset();
            lock.lock();
            ready->tile.reset();
            lock.unlock();
            changed.notify_all();
            ++written;
            if (runtime && written < plan.count())
            {
                runtime->metric("avifBytesWritten", double(muxer.bytes()));
                runtime->advance("avif_tiles", written, plan.count(), "tiles");
            }
        }
        cancel();
        if (runtime)
        {
            runtime->metric("avifBytesWritten", double(muxer.bytes()));
            runtime->stage("finishing_encoding");
        }
        muxer.finish();
    }
    catch (...)
    {
        join();
        throw;
    }
    join();
}
} // namespace

void writeAvif(const std::string &path, const AvifGridPlan &plan, const AvifEncodingOptions &options,
               int legacyQuality, const AvifRender &render, RuntimeContext *runtime)
{
    PartialFile partial(path);
    std::ofstream file;
    file.exceptions(std::ios::badbit | std::ios::failbit);
    try
    {
        file.open(partial.file(), std::ios::binary | std::ios::trunc);
        if (plan.grid)
        {
            if (runtime)
            {
                runtime->advance("avif_tiles", 0, plan.count(), "tiles", true);
            }
            encodeGrid(file, plan, options, legacyQuality, render, runtime);
        }
        else
        {
            cv::Mat rgb;
            render(plan.region(0), plan.tile, rgb);
            auto output = encodeAvif(rgb, plan, options, legacyQuality);
            const auto bytes = output->view();
            file.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
        }
        file.close();
    }
    catch (const std::ios_base::failure &error)
    {
        throw std::runtime_error("AVIF file write failed for " + path + ": " + error.what());
    }
    if (runtime)
    {
        runtime->checkCanceled();
    }
    partial.commit();
    if (runtime && plan.grid)
    {
        runtime->advance("avif_tiles", plan.count(), plan.count(), "tiles", true);
    }
}

} // namespace mosaicraft
