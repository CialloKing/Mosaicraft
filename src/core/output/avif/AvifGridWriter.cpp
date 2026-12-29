#include "AvifGridWriter.h"
#include "AvifContainer.h"
#include "core/runtime/RuntimeContext.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <unordered_map>

namespace mosaicraft::avifWriter
{
// 逻辑格位即使共享码流也各占一个 Item。抽样和正式封装共用同一个 mdat 起点。
uint64_t gridDataStart(size_t items)
{
    // 固定头、共享属性和 free 共预留 256 字节。逐项按最宽 iloc、infe、dimg、常规 ipma 计费。
    const bool wide = items > UINT16_MAX;
    const unsigned idWidth = wide ? 4 : 2;
    const unsigned location = idWidth + (wide ? 4 : 2) + 2 + 8 + 8;
    const unsigned perItem = location + (19 + idWidth) + idWidth + (idWidth + 1 + 4);
    return 32 + 256 + items * perItem + 16;
}

namespace
{
using avifContainer::Item;
using bmff::Boxes;
using Bytes = AvifBytes;

class Muxer
{
public:
    Muxer(std::fstream &file, const AvifGridPlan &plan) : file_(file), plan_(plan), items_(plan.count() + 1)
    {
        // 可变长的额外 av1C 无法预知；超出预留时只将 meta 后置，不移动已经写入的 AV1 数据。
        seek(gridDataStart(items_.size()));
        locate(0, avifContainer::gridPayload(plan));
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
            if (properties_.size() >= avifContainer::maxPropertyIndex)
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

    uint64_t finish()
    {
        Boxes b;
        const auto dataStart = items_[0].offset;
        b.reserve(size_t(dataStart));
        const bool wide = items_.size() > UINT16_MAX;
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
                // 主图 ID 恒为 1，不需要随其他图块升级 pitm 版本。
                b.number(0, 4);
                b.number(1, 2);
            });
            avifContainer::writeLocations(b, items_, dataStart, position_);
            b.box("iinf", [&]
            {
                b.number(wide, 1);
                b.number(0, 3);
                b.number(items_.size(), idWidth);
                for (size_t i = 0; i < items_.size(); ++i)
                {
                    b.box("infe", [&]
                    {
                        const bool wideId = i + 1 > UINT16_MAX;
                        b.number(wideId ? 3 : 2, 1);
                        b.number(i != 0, 3); // 隐藏独立编码块，只显示派生网格。
                        b.number(i + 1, wideId ? 4 : 2);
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
                avifContainer::writeAssociations(b, items_, properties_.size());
            });
        });
        // 按真实数据长度选择 mdat 头。普通头多出的 8 字节并入 free，码流起点不变。
        const auto end = position_;
        const auto header = avifContainer::mediaHeader(end - dataStart);
        const auto mdatStart = dataStart - header.size();
        seek(0);
        append(avifContainer::fileType(decoderConfig_, plan_.tile));
        const bool front = b.size() + 8 <= mdatStart - position_;
        if (front)
        {
            append(b);
        }
        Boxes padding;
        padding.number(mdatStart - position_, 4);
        padding.name("free");
        append(padding);
        seek(mdatStart);
        append(header);
        seek(end);
        if (!front)
        {
            append(b);
        }
        return dataStart + items_[0].length + (position_ - end);
    }

private:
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
    uint64_t position_ = 0;
};
} // namespace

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
    const auto tasks = plan.grouped ? plan.grouped : groupMaterials(plan, materialAt, runtime);
    stats.dedupMs += plan.materialReuseEnabled ? elapsed(groupStart) : 0;
    stats.gridCells = plan.count();
    stats.uniqueEncodeTasks = unsigned(tasks->encode.size());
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
                            if (stop || next == tasks->encode.size())
                            {
                                return;
                            }
                            index = tasks->encode[next++];
                        }
                        cancel();
                        render(plan.region(index), plan.tile, rgb);
                        cancel();
                        const auto start = Clock::now();
                        auto tile = encodeItem(rgb, plan, options, quality);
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
            for (auto alias = tasks->nextBlock[index]; alias != plan.count(); alias = tasks->nextBlock[alias])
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
        if (runtime)
        {
            report(true);
            runtime->stage("finishing_encoding");
        }
        const auto muxStart = Clock::now();
        stats.metadataBytes = muxer.finish();
        stats.muxingMs += elapsed(muxStart);
        if (runtime)
        {
            runtime->avifMetrics(stats, muxer.bytes());
        }
    }
    catch (...)
    {
        join();
        throw;
    }
    join();
}
} // namespace mosaicraft::avifWriter
