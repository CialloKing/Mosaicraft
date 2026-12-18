#include "AvifWriter.h"

#include "AvifContainer.h"
#include "AvifTileEncoder.h"
#include "RuntimeContext.h"
#include "UnicodeIO.h"
#include <algorithm>
#include <condition_variable>
#include <cmath>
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
using avifContainer::Item;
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

EncodedAvifTile encodeItem(const cv::Mat &rgb, const AvifGridPlan &plan,
                           const AvifEncodingOptions &options, int quality)
{
    // 边缘块也须补齐到相同编码尺寸，否则编码器可能为其选择不同的 AV1 Level。
    if (rgb.size() != plan.tile || rgb.type() != CV_8UC3 || rgb.step > UINT32_MAX)
    {
        throw std::runtime_error("invalid RGB dimensions or format for AVIF encoding");
    }
    auto tile = extractAvifTile(encodeAvif(rgb, plan, options, quality));
    // 即使所有块都相同，实际位深、单色标志和色度采样也必须符合本次彩色导出计划。
    const unsigned depth = options.depth == 12 ? 0x60 : options.depth == 10 ? 0x40 : 0;
    const unsigned chroma = plan.chroma == 420 ? 0x0c : plan.chroma == 422 ? 0x08 : 0;
    if ((tile.decoderConfig & 0x7c) != (depth | chroma))
    {
        throw std::runtime_error("AVIF av1C pixel format differs from the encoding plan");
    }
    return tile;
}

void writeSingle(std::fstream &file, const EncodedAvifTile &image, cv::Size size)
{
    const auto write = [&](Bytes bytes)
    {
        file.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
    };
    const auto input = image.source->view();
    auto header = avifContainer::fileType(image.decoderConfig, size);
    if (input.size() >= header.size() && std::equal(header.begin(), header.end(), input.begin()))
    {
        write(input);
        return;
    }
    // libavif 1.4.2 仅按位深和采样声明 Profile，可能给 Level 6.0 的单图标上 MA1B。
    // 品牌数量变化时只重建单图头和绝对偏移，保留原属性及 AV1 码流，避免复制大块像素数据。
    const auto meta = bmff::findBox(input, "meta");
    bmff::Reader fields{meta};
    bmff::require(fields.number(4) == 0);
    const auto mdat = avifContainer::mediaHeader(image.payload.size());
    const auto offset = header.size() + 8 + meta.size() + mdat.size();
    header.box("meta", [&]
    {
        header.number(0, 4);
        while (!fields.bytes.empty())
        {
            const auto field = bmff::readBox(fields);
            if (field.type == "iloc")
            {
                // 仅接收 avifEncoderWrite 的单项布局，不能遗漏其他项或外部引用。
                bmff::Reader entry{field.payload};
                const auto version = entry.number(1);
                entry.take(5); // flags 和字段宽度由原始 extent 解析器读取，写出时重新选择。
                const unsigned width = version == 2 ? 4 : 2;
                bmff::require(version <= 2 && entry.number(width) == 1 && entry.number(width) == 1);
                avifContainer::writeLocations(header, {{offset, image.payload.size()}}, offset,
                                              offset + image.payload.size());
            }
            else
            {
                header.append(field.full);
            }
        }
    });
    header.append(mdat);
    bmff::require(header.size() == offset);
    write(header);
    write(image.payload);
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
} // namespace

AvifGridSample measureAvifGrid(const AvifGridPlan &plan, const AvifEncodingOptions &options, int quality,
                               const AvifRender &render, RuntimeContext *runtime, const AvifMaterialId &materialAt,
                               unsigned maxPixels)
{
    const auto tasks = groupMaterials(plan, materialAt, runtime);
    const unsigned total = unsigned(tasks.encode.size());
    auto size = plan.tile;
    // 超大编码块只取局部纹理。局部相同不能证明整块相同，不能据此扣减码流。
    if (unsigned(size.area()) > maxPixels)
    {
        const int side = int(std::sqrt(maxPixels / 4)) & ~1;
        size = {std::min(side, size.width), std::min(side, size.height)};
    }
    if (size.empty() || !total)
    {
        throw std::invalid_argument("invalid AVIF Grid sample size");
    }
    const unsigned count = std::min({total, 16U, maxPixels / size.area()});
    if (runtime)
    {
        runtime->advance("sample_regions", 0, count, "regions", true);
    }
    std::vector<EncodedAvifTile> payloads;
    uint64_t bytes = 0, saved = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        if (runtime)
        {
            runtime->checkCanceled();
        }
        // 在独立编码任务上分层抽样，边缘块按正式输出的方式补齐。
        const auto index = tasks.encode[(uint64_t(2 * i + 1) * total) / (2 * count)];
        auto region = plan.region(index);
        if (size != plan.tile)
        {
            region.x += std::max(0, region.width - size.width) / 2;
            region.y += std::max(0, region.height - size.height) / 2;
            region.width = std::min(region.width, size.width);
            region.height = std::min(region.height, size.height);
        }
        cv::Mat rgb;
        render(region, size, rgb);
        auto tile = size == plan.tile ? encodeItem(rgb, plan, options, quality)
                                      : extractAvifTile(encodeAvif(rgb, plan, options, quality));
        bytes += tile.payload.size();
        if (plan.payloadDedupEnabled && size == plan.tile)
        {
            const auto duplicate = std::any_of(payloads.begin(), payloads.end(), [&](const auto &prior)
            {
                return std::equal(tile.payload.begin(), tile.payload.end(), prior.payload.begin(), prior.payload.end());
            });
            if (duplicate)
            {
                saved += tile.payload.size();
            }
            else
            {
                payloads.push_back(std::move(tile));
            }
        }
        if (runtime)
        {
            runtime->advance("sample_regions", i + 1, count, "regions", i + 1 == count);
        }
    }
    const auto pixels = uint64_t(count) * size.area();
    const auto payload = uint64_t(static_cast<long double>(bytes) * total * plan.tile.area() / pixels);
    // 仅减去已按字节确认相同的 AV1 数据，不把偶然重复率外推给未抽中的块。
    const auto metadata = gridDataStart(plan.count() + 1) + avifContainer::gridPayload(plan).size();
    return {metadata + payload - saved, pixels, count, count == total && size == plan.tile};
}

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
            auto output = encodeItem(rgb, plan, options, legacyQuality);
            stats.actualEncodes = stats.uniqueEncodeTasks = 1;
            stats.encodingMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            writeSingle(file, output, plan.tile);
            if (runtime)
            {
                runtime->avifMetrics(stats, uint64_t(file.tellp()));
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
