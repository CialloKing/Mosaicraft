#include "EditorFrame.h"
#include "core/library/storage/Database.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/image/ImageFile.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/output/TileCompositor.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "core/runtime/WorkerPool.h"

#include <opencv2/imgproc.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>
#include <future>
#include <mutex>
#include <thread>

namespace mosaicraft::editor_detail
{
void EditorFrame::capture(const MosaicSelection &selection, PreviewMaterialWriter &output, RuntimeContext &runtime,
             int requestedThreads, int memoryPercent, cv::Size viewport)
{
    const auto captureStartedAt = Clock::now();
    // 首次发布只保留中心工作集，后台高清有自己的调度时机。
    const auto view = viewport.empty() ? image.size() : viewport;
    const auto seedCols = std::min<int64_t>(raster->columns, 1 + int64_t(view.width) / raster->width);
    const auto seedRows = std::min<int64_t>(raster->rows, 1 + int64_t(view.height) / raster->height);
    const auto startCol = (raster->columns - seedCols) / 2;
    const auto startRow = (raster->rows - seedRows) / 2;
    const uint64_t featureBytes = uint64_t(selection.featureWidth) * selection.featureHeight * 3;
    const auto decodedBytes = [&](const PreviewAsset &asset)
    {
        return asset.verifyContent
            ? uint64_t(asset.expectedWidth) * asset.expectedHeight * 3
            : featureBytes;
    };
    struct Material
    {
        const PreviewAsset *source;
        uint32_t key = 0;
        std::vector<size_t> display, seed;
    };
    std::vector<Material> materials;
    std::unordered_map<int, size_t> indices;
    const auto count = selection.imageIds.size();
    for (size_t position = 0; position < count; ++position)
    {
        runtime.checkCanceled();
        const auto id = selection.imageIds[position];
        const auto asset = selection.assets.find(id);
        if (asset == selection.assets.end())
        {
            continue;
        }
        if (indices.try_emplace(id, materials.size()).second)
        {
            materials.push_back({&asset->second, 0, {}, {}});
        }
        const auto column = int(position % raster->columns), row = int(position / raster->columns);
        const auto area = overviewRegion(column, row);
        if (!area.empty())
        {
            materials[indices.at(id)].display.push_back(position);
        }
        if (column >= startCol && column < startCol + seedCols && row >= startRow && row < startRow + seedRows)
        {
            materials[indices.at(id)].seed.push_back(position);
        }
    }

    runtime.stage("writing_preview");
    runtime.checkCanceled();
    runtime.stage("composing_preview");
    const auto total = size_t(std::min(raster->columns, image.cols)) * std::min(raster->rows, image.rows);
    auto composed = total;
    for (const auto &material : materials)
    {
        composed -= material.display.size();
    }
    runtime.advance("tiles", 0, total, "tiles", true);
    const auto workers = cpuWorkers(materials.size(), requestedThreads);
    WorkerPool pool(workers);
    const auto tileBytes = uint64_t(raster->width) * raster->height * 3;
    detailTiles = raster->decodedCache();
    std::vector<size_t> centerMaterials;
    for (size_t i = 0; i < materials.size(); ++i)
    {
        if (!materials[i].seed.empty())
        {
            centerMaterials.push_back(i);
        }
    }
    uint64_t seedBytes = 0;
    for (const auto index : centerMaterials)
    {
        const auto demand = tileBytes + decodedBytes(*materials[index].source);
        seedBytes += std::min(demand, UINT64_MAX - seedBytes);
    }
    seedBytes = std::min<uint64_t>(overviewCacheBudget(memoryPercent, 0), seedBytes);
    detailTiles->setBudget(static_cast<size_t>(seedBytes));
    bool centerReady = centerMaterials.empty();
    bool overviewReady = composed == total;
    if (overviewReady)
    {
        runtime.metric("editorPreviewOverviewReadyMs", 0);
    }
    if (centerReady)
    {
        runtime.metric("editorPreviewCenterReadyMs", 0);
    }
    std::atomic<uint64_t> materialReadMicros{0};
    std::atomic<uint64_t> snapshotAppendMicros{0};
    std::atomic<uint64_t> overviewComposeMicros{0};

    size_t concurrency = 1;
    size_t bestConcurrency = 1;
    double bestRate = 0;
    double sampledSeconds = 0;
    size_t sampledWork = 0;
    auto sampleStart = Clock::now();
    for (size_t first = 0; first < materials.size();)
    {
        runtime.checkCanceled();
        const auto started = Clock::now();
        const auto budget = overviewCacheBudget(memoryPercent, detailTiles->cachedBytes()) / 2;
        HostAllocation allocation;
        size_t last = first, reserved = 0;
        for (; last < materials.size() && last - first < concurrency; ++last)
        {
            const auto &asset = *materials[last].source;
            const auto decoded = decodedBytes(asset);
            const auto compressed = needsFileDecoder(asset.bytes) ? decoded : asset.bytes;
            const auto demand = compressed + tileBytes + decoded;
            if (last > first && demand > budget - reserved)
            {
                break;
            }
            if (!allocation.grow(demand) && last > first)
            {
                break;
            }
            reserved += static_cast<size_t>(std::min<uint64_t>(demand, budget - reserved));
        }
        struct Read
        {
            std::promise<MaterialBytes> bytes;
            cv::Mat seed;
            std::exception_ptr error;
        };
        std::vector<Read> reads(last - first);
        std::vector<std::future<MaterialBytes>> ready;
        ready.reserve(reads.size());
        for (auto &read : reads)
        {
            ready.push_back(read.bytes.get_future());
        }
        std::atomic_bool stopped{false};
        pool.start(reads.size(), [&](size_t index)
        {
            auto &read = reads[index];
            const auto &material = materials[first + index];
            bool delivered = false;
            try
            {
                runtime.checkCanceled();
                if (stopped.load(std::memory_order_relaxed))
                {
                    read.bytes.set_value({});
                    return;
                }
                const auto readStarted = Clock::now();
                auto captured = captureMaterial(*material.source);
                materialReadMicros.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<
                    std::chrono::microseconds>(Clock::now() - readStarted).count()), std::memory_order_relaxed);
                const auto bytes = std::make_shared<const std::vector<uint8_t>>(std::move(captured));
                // 写入和合成各自持有压缩字节，磁盘素材不需要从快照重读。
                read.bytes.set_value(bytes);
                delivered = true;
                if ((!material.display.empty() || !material.seed.empty() || material.source->verifyContent) &&
                    !bytes->empty())
                {
                    const auto composeStarted = Clock::now();
                    auto pixels = decodeSnapshot(*bytes, {});
                    if (material.source->verifyContent &&
                        (pixels.empty() || pixels.cols != material.source->expectedWidth ||
                         pixels.rows != material.source->expectedHeight))
                    {
                        throw std::runtime_error("project material decode or dimension mismatch: " +
                                                 material.source->path);
                    }
                    for (const auto position : material.display)
                    {
                        if (stopped.load(std::memory_order_relaxed))
                        {
                            return;
                        }
                        runtime.checkCanceled();
                        paintPixels(position, pixels);
                    }
                    if (!pixels.empty() && !material.seed.empty())
                    {
                        read.seed = std::move(pixels);
                    }
                    overviewComposeMicros.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<
                        std::chrono::microseconds>(Clock::now() - composeStarted).count()),
                        std::memory_order_relaxed);
                }
            }
            catch (...)
            {
                read.error = std::current_exception();
                if (!delivered)
                {
                    read.bytes.set_exception(read.error);
                }
            }
        });
        std::exception_ptr writeError;
        try
        {
            for (size_t index = 0; index < reads.size(); ++index)
            {
                runtime.checkCanceled();
                auto bytes = ready[index].get();
                if (bytes)
                {
                    const auto appendStarted = Clock::now();
                    materials[first + index].key = appendTile(bytes, output);
                    snapshotAppendMicros.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<
                        std::chrono::microseconds>(Clock::now() - appendStarted).count()),
                        std::memory_order_relaxed);
                }
            }
        }
        catch (...)
        {
            writeError = std::current_exception();
            stopped.store(true, std::memory_order_relaxed);
        }
        pool.wait();
        if (writeError)
        {
            std::rethrow_exception(writeError);
        }
        for (size_t index = 0; index < reads.size(); ++index)
        {
            const auto &read = reads[index];
            if (read.error)
            {
                std::rethrow_exception(read.error);
            }
            const auto key = materials[first + index].key;
            if (key)
            {
                detailTiles->insertIfSpace(static_cast<int>(key), read.seed, true);
                if (!raster->reference && !read.seed.empty() && read.seed.size() != tileSize)
                {
                    const auto resized = ImageCache::resizeTile(read.seed, tileSize);
                    detailTiles->insertIfSpace(static_cast<int>(key), resized);
                }
            }
            composed += materials[first + index].display.size();
        }
        if (!overviewReady && composed >= total)
        {
            overviewReady = true;
            runtime.metric("editorPreviewOverviewReadyMs", std::chrono::duration<double, std::milli>(
                Clock::now() - captureStartedAt).count());
        }
        if (!centerReady)
        {
            centerReady = std::all_of(centerMaterials.begin(), centerMaterials.end(), [&](size_t index)
            {
                const auto key = materials[index].key;
                return key && (detailTiles->find(static_cast<int>(key), 0, 0) ||
                               detailTiles->find(static_cast<int>(key), tileSize.width, tileSize.height));
            });
            if (centerReady)
            {
                runtime.metric("editorPreviewCenterReadyMs", std::chrono::duration<double, std::milli>(
                    Clock::now() - captureStartedAt).count());
            }
        }
        // 合并多批样本再试探，避免单张素材的尺寸或文件缓存扰动使并发在最低档反复跳动。
        if (reads.size() == concurrency && workers > 1)
        {
            const auto elapsed = std::chrono::duration<double>(Clock::now() - started).count();
            sampledSeconds += elapsed;
            sampledWork += reads.size();
            if (Clock::now() - sampleStart >= std::chrono::milliseconds(20) && sampledSeconds > 0)
            {
                const auto rate = sampledWork / sampledSeconds;
                if (rate >= bestRate)
                {
                    bestConcurrency = concurrency;
                    bestRate = rate;
                    concurrency += std::min<size_t>(workers - concurrency, concurrency);
                }
                else
                {
                    concurrency = bestConcurrency;
                    bestRate = 0;
                }
                sampledSeconds = 0;
                sampledWork = 0;
                sampleStart = Clock::now();
            }
        }
        else if (reads.size() < concurrency)
        {
            concurrency = reads.size();
            bestRate = 0;
            sampledWork = 0;
            sampledSeconds = 0;
            sampleStart = Clock::now();
        }
        first = last;
        runtime.advance("tiles", composed, total, "tiles");
    }

    runtime.metric("editorPreviewMaterialReadVerifyMs",
                   double(materialReadMicros.load(std::memory_order_relaxed)) / 1000);
    runtime.metric("editorPreviewSnapshotAppendMs",
                   double(snapshotAppendMicros.load(std::memory_order_relaxed)) / 1000);
    runtime.metric("editorPreviewMaterialComposeMs",
                   double(overviewComposeMicros.load(std::memory_order_relaxed)) / 1000);
    if (!centerReady)
    {
        runtime.metric("editorPreviewCenterReadyMs", -1);
    }

    sharedTiles.reserve(indices.size());
    for (const auto &[id, index] : indices)
    {
        sharedTiles.emplace(id, materials[index].key);
    }
    cells.reserve(count);
    for (const auto id : selection.imageIds)
    {
        const auto key = sharedTiles.find(id);
        cells.push_back(key != sharedTiles.end() ? key->second : 0);
    }
    runtime.advance("tiles", total, total, "tiles", true);
}
} // namespace mosaicraft::editor_detail
