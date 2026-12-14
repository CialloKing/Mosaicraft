#include "AvifWriter.h"

#include "AvifTileEncoder.h"
#include "RuntimeContext.h"
#include "UnicodeIO.h"
#include <algorithm>
#include <array>
#include <condition_variable>
#include <fstream>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <thread>
#include <unordered_map>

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
using bmff::Boxes;
using Bytes = AvifBytes;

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
    Muxer(std::fstream &file, const AvifGridPlan &plan) : file_(file), plan_(plan), items_(plan.count() + 1)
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
        if (plan.payloadDedupEnabled)
        {
            payloads_.reserve(plan.count());
        }
    }

    bool writeTile(unsigned index, const EncodedAvifTile &tile, AvifOutputStats &stats)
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
            // 并发编码可能乱序完成，以首个写入的块为基准，无需等待第 0 块。
            decoderConfig_ = tile.decoderConfig;
        }
        else if (tile.decoderConfig != decoderConfig_)
        {
            // MIAF §7.3.11.4.1 要求解码配置一致，不能用首块的属性覆盖其他码流的声明。
            throw std::runtime_error("inconsistent av1C decoder configuration in AVIF Grid item " +
                                     std::to_string(index + 2));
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
        if (plan_.payloadDedupEnabled)
        {
            const auto start = std::chrono::steady_clock::now();
            const auto duplicate = findPayload(index + 1, tile.payload);
            stats.dedupMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            if (duplicate)
            {
                // 字节范围相同也保留每个 Item 自己的 av1C 属性关联。
                items_[index + 1].offset = duplicate->offset;
                items_[index + 1].length = duplicate->length;
                return true;
            }
        }
        locate(index + 1, tile.payload);
        return false;
    }

    uint64_t referenceTile(unsigned index, unsigned source)
    {
        items_.at(index + 1) = items_.at(source + 1);
        return items_[index + 1].length;
    }

    uint64_t bytes() const { return position_; }
    uint64_t metadataBytes() const { return items_[0].offset + items_[0].length; }

    void finish()
    {
        Boxes b;
        b.reserve(size_t(mdatStart_ - metaStart_));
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

    const Item *findPayload(unsigned item, Bytes payload)
    {
        const std::string_view bytes(reinterpret_cast<const char *>(payload.data()), payload.size());
        const auto hash = std::hash<std::string_view>{}(bytes);
        const auto [first, last] = payloads_.equal_range(hash);
        for (auto it = first; it != last; ++it)
        {
            const auto &stored = items_[it->second];
            if (stored.length == payload.size() && payloadMatches(stored, payload))
            {
                return &stored;
            }
        }
        payloads_.emplace(hash, item);
        return nullptr;
    }

    bool payloadMatches(const Item &stored, Bytes payload)
    {
        if (bufferedOffset_ == stored.offset)
        {
            return std::equal(payload.begin(), payload.end(), compareBuffer_.get());
        }
        constexpr size_t smallCapacity = 64 * 1024;
        constexpr size_t largeCapacity = 1024 * 1024;
        const size_t capacity = payload.size() <= smallCapacity ? smallCapacity : largeCapacity;
        if (compareCapacity_ < capacity)
        {
            compareBuffer_.reset(new uint8_t[capacity]);
            compareCapacity_ = capacity;
        }
        // 仅保留一块完整码流，连续命中同一范围时可直接从内存逐字节核对。
        bufferedOffset_.reset();
        file_.seekg(std::streamoff(stored.offset));
        // 定位读会同步先前的写入，等到确实追加数据时再切回写入位置。
        needsAppendSeek_ = true;
        const auto buffer = compareBuffer_.get();
        for (size_t offset = 0; offset < payload.size();)
        {
            const auto take = std::min(compareCapacity_, payload.size() - offset);
            file_.read(reinterpret_cast<char *>(buffer), std::streamsize(take));
            if (take == payload.size())
            {
                bufferedOffset_ = stored.offset;
            }
            if (!std::equal(buffer, buffer + take, payload.data() + offset))
            {
                return false;
            }
            offset += take;
        }
        return true;
    }

    void seek(uint64_t offset)
    {
        file_.seekp(std::streamoff(offset));
        position_ = offset;
        needsAppendSeek_ = false;
    }

    void append(Bytes data)
    {
        if (data.size() > uint64_t(INT64_MAX) - position_)
        {
            throw std::runtime_error("AVIF file exceeds 64-bit seek range");
        }
        if (needsAppendSeek_)
        {
            seek(position_);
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

    std::fstream &file_;
    AvifGridPlan plan_;
    std::vector<Item> items_;
    std::vector<std::vector<uint8_t>> properties_;
    uint16_t decoderConfig_ = 0;
    std::unordered_multimap<size_t, unsigned> payloads_;
    std::unique_ptr<uint8_t[]> compareBuffer_;
    size_t compareCapacity_ = 0;
    std::optional<uint64_t> bufferedOffset_;
    bool needsAppendSeek_ = false;
    uint64_t position_ = 0, metaStart_ = 0, mdatStart_ = 0;
};

struct GridTasks
{
    std::vector<unsigned> encode, nextBlock;
};

GridTasks groupMaterials(const AvifGridPlan &plan, const AvifMaterialId &materialAt, RuntimeContext *runtime)
{
    GridTasks tasks;
    const unsigned count = plan.count();
    tasks.nextBlock.assign(count, count);
    tasks.encode.reserve(count);
    if (!plan.materialReuseEnabled || !materialAt)
    {
        tasks.encode.resize(count);
        std::iota(tasks.encode.begin(), tasks.encode.end(), 0);
        return tasks;
    }
    const auto tileW = plan.tile.width / plan.materialsPerBlockX;
    const auto tileH = plan.tile.height / plan.materialsPerBlockY;
    const unsigned materialColumns = plan.size.width / tileW;
    const auto start = [&](cv::Rect region)
    {
        return size_t(region.y / tileH) * materialColumns + region.x / tileW;
    };
    const auto sameMaterials = [&](cv::Rect lhs, cv::Rect rhs)
    {
        if (lhs.size() != rhs.size())
        {
            return false;
        }
        const auto a = start(lhs), b = start(rhs);
        for (unsigned y = 0; y < lhs.height / tileH; ++y)
        {
            for (unsigned x = 0; x < lhs.width / tileW; ++x)
            {
                const auto offset = size_t(y) * materialColumns + x;
                if (materialAt(a + offset) != materialAt(b + offset))
                {
                    return false;
                }
            }
        }
        return true;
    };
    // 哈希只用来找候选。用原布局逐项比较，既保留顺序也无需复制素材 ID 矩阵。
    std::unordered_multimap<uint64_t, unsigned> groups;
    groups.reserve(count);
    for (unsigned index = 0; index < count; ++index)
    {
        if (runtime && index % 64 == 0)
        {
            runtime->checkCanceled();
        }
        const auto region = plan.region(index);
        const auto first = start(region);
        uint64_t key = (uint64_t(region.width) << 32) | uint32_t(region.height);
        for (unsigned y = 0; y < region.height / tileH; ++y)
        {
            for (unsigned x = 0; x < region.width / tileW; ++x)
            {
                key = (key ^ uint64_t(materialAt(first + size_t(y) * materialColumns + x))) * 1099511628211ULL;
            }
        }
        const auto [begin, end] = groups.equal_range(key);
        const auto match = std::find_if(begin, end, [&](const auto &entry)
        {
            return sameMaterials(region, plan.region(entry.second));
        });
        if (match == end)
        {
            groups.emplace(key, index);
            tasks.encode.push_back(index);
        }
        else
        {
            const auto source = match->second;
            tasks.nextBlock[index] = tasks.nextBlock[source];
            tasks.nextBlock[source] = index;
        }
    }
    return tasks;
}

EncodedAvifTile encodeGridTile(const cv::Mat &rgb, const AvifGridPlan &plan,
                               const AvifEncodingOptions &options, int quality)
{
    // 边缘块也须补齐到相同编码尺寸，否则编码器可能为其选择不同的 AV1 Level。
    if (rgb.size() != plan.tile || rgb.type() != CV_8UC3 || rgb.step > UINT32_MAX)
    {
        throw std::runtime_error("invalid padded RGB tile for AVIF Grid");
    }
    auto tile = extractAvifTile(encodeAvif(rgb, plan, options, quality));
    // 即使所有块都相同，实际位深、单色标志和色度采样也必须符合本次彩色导出计划。
    const unsigned depth = options.depth == 12 ? 0x60 : options.depth == 10 ? 0x40 : 0;
    const unsigned chroma = plan.chroma == 420 ? 0x0c : plan.chroma == 422 ? 0x08 : 0;
    if ((tile.decoderConfig & 0x7c) != (depth | chroma))
    {
        throw std::runtime_error("AVIF Grid av1C pixel format differs from the encoding plan");
    }
    return tile;
}

void encodeGrid(std::fstream &file, const AvifGridPlan &plan, const AvifEncodingOptions &options,
                int quality, const AvifRender &render, RuntimeContext *runtime, const AvifMaterialId &materialAt,
                const AvifReuseFailures &reuseFailures, AvifOutputStats &stats)
{
    using Clock = std::chrono::steady_clock;
    const auto elapsed = [](Clock::time_point start)
    {
        return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    };
    const auto groupStart = Clock::now();
    const auto tasks = groupMaterials(plan, materialAt, runtime);
    stats.dedupMs += plan.materialReuseEnabled ? elapsed(groupStart) : 0;
    stats.gridCells = plan.count();
    stats.uniqueEncodeTasks = unsigned(tasks.encode.size());
    Muxer muxer(file, plan);
    const auto report = [&](bool force)
    {
        if (runtime)
        {
            runtime->avifMetrics(stats, muxer.bytes());
            runtime->advance("avif_encodes", stats.actualEncodes, stats.uniqueEncodeTasks, "tiles", force);
            if (const auto reused = stats.gridCells - stats.uniqueEncodeTasks; reused > 0)
            {
                runtime->advance("avif_reused", stats.materialReuseHits, reused, "tiles", force);
            }
        }
    };
    report(true);
    struct Slot
    {
        unsigned index = 0;
        std::optional<EncodedAvifTile> tile;
        double encodingMs = 0;
    };
    std::vector<Slot> slots(std::min(plan.workers, stats.uniqueEncodeTasks));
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
            threads.emplace_back([&, slot = &slot]()
            {
                try
                {
                    cv::Mat rgb;
                    for (;;)
                    {
                        unsigned index;
                        {
                            std::unique_lock lock(mutex);
                            changed.wait(lock, [&] { return stop || !slot->tile; });
                            if (stop || next == tasks.encode.size())
                            {
                                return;
                            }
                            index = tasks.encode[next++];
                        }
                        cancel();
                        render(plan.region(index), plan.tile, rgb);
                        cancel();
                        const auto start = Clock::now();
                        auto tile = encodeGridTile(rgb, plan, options, quality);
                        {
                            std::lock_guard lock(mutex);
                            slot->index = index;
                            slot->encodingMs = elapsed(start);
                            slot->tile.emplace(std::move(tile));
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
            stats.encodingMs += ready->encodingMs;
            lock.unlock();
            // 持有槽位直到写盘完成，使编码中和等待落盘的项共用同一内存额度。
            const auto muxStart = Clock::now();
            const double priorDedupMs = stats.dedupMs;
            if (muxer.writeTile(index, tile, stats))
            {
                ++stats.payloadDedupHits;
                stats.dedupSavedBytes += tile.payload.size();
            }
            ++written;
            ++stats.actualEncodes;
            for (auto alias = tasks.nextBlock[index]; alias != plan.count(); alias = tasks.nextBlock[alias])
            {
                if (stats.materialReuseHits % 64 == 0)
                {
                    cancel();
                }
                stats.dedupSavedBytes += muxer.referenceTile(alias, index);
                ++stats.materialReuseHits;
                ++written;
                if (reuseFailures)
                {
                    reuseFailures(plan.region(index), plan.region(alias));
                }
            }
            stats.muxingMs += elapsed(muxStart) - (stats.dedupMs - priorDedupMs);
            tile.source.reset();
            lock.lock();
            ready->tile.reset();
            lock.unlock();
            changed.notify_all();
            if (runtime && written < plan.count())
            {
                report(false);
                runtime->advance("avif_tiles", written, plan.count(), "tiles");
            }
        }
        cancel();
        const auto bytes = muxer.bytes();
        if (runtime)
        {
            report(true);
            runtime->stage("finishing_encoding");
        }
        const auto muxStart = Clock::now();
        muxer.finish();
        stats.metadataBytes = muxer.metadataBytes();
        stats.muxingMs += elapsed(muxStart);
        if (runtime)
        {
            runtime->avifMetrics(stats, bytes);
        }
    }
    catch (...)
    {
        join();
        throw;
    }
    join();
}
} // namespace

AvifOutputStats writeAvif(const std::string &path, const AvifGridPlan &plan, const AvifEncodingOptions &options,
                          int legacyQuality, const AvifRender &render, RuntimeContext *runtime,
                          const AvifMaterialId &materialAt, const AvifReuseFailures &reuseFailures)
{
    AvifOutputStats stats;
    if (runtime)
    {
        runtime->planAvifOutput(plan);
    }
    PartialFile partial(path);
    std::fstream file;
    file.exceptions(std::ios::badbit | std::ios::failbit);
    try
    {
        file.open(partial.file(), std::ios::binary | std::ios::in | std::ios::out | std::ios::trunc);
        if (plan.grid)
        {
            if (runtime)
            {
                runtime->advance("avif_tiles", 0, plan.count(), "tiles", true);
            }
            encodeGrid(file, plan, options, legacyQuality, render, runtime, materialAt, reuseFailures, stats);
        }
        else
        {
            cv::Mat rgb;
            render(plan.region(0), plan.tile, rgb);
            const auto start = std::chrono::steady_clock::now();
            auto output = encodeAvif(rgb, plan, options, legacyQuality);
            stats.actualEncodes = stats.uniqueEncodeTasks = 1;
            stats.encodingMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            const auto bytes = output->view();
            file.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
            if (runtime)
            {
                runtime->avifMetrics(stats, bytes.size());
            }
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
    return stats;
}

} // namespace mosaicraft
