#include "PreviewTileLoader.h"
#include "core/image/ImageCache.h"
#include "core/runtime/ProcessResources.h"
#include "PreviewTileKeys.h"

#include <QCoreApplication>
#include <QImage>
#include <QMetaObject>
#include <QObject>
#include <QRect>
#include <QRectF>
#include <QString>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>

using preview_tiles::PreviewClock;
using preview_tiles::overviewSide;
using preview_tiles::levelOf;
using preview_tiles::tileJob;

namespace
{
struct ObsoleteScale
{
};
} // namespace

PreviewTileLoader &PreviewTileLoader::instance(bool target)
{
    static auto *loader = new PreviewTileLoader(QCoreApplication::instance());
    // 对比视图有两个同时活动的视口，不能互相撤销可见区。
    static auto *targets = new PreviewTileLoader(QCoreApplication::instance());
    return target ? *targets : *loader;
}

void PreviewTileLoader::request(const std::shared_ptr<PreviewImage> &image)
{
    if (auto previous = current.lock(); previous && previous != image)
    {
        previous->releaseViewport(previous->requestedViewport);
    }
    current = image;
    schedule();
}

PreviewTileLoader::~PreviewTileLoader()
{
    pool.waitForDone();
    spills.waitForDone();
}

bool PreviewTileLoader::reclaim(std::shared_ptr<const mosaicraft::EditorTileRaster> raster,
             std::shared_ptr<QTemporaryDir> directory, size_t bytes, std::chrono::milliseconds slice)
{
    if (!raster || !raster->canSpillMaterials())
    {
        return false;
    }
    return spills.tryStart([raster = std::move(raster), directory = std::move(directory), bytes, slice]
    {
        // 保持快照目录存活，磁盘回收无需占用视口解码线程。
        raster->spillMaterials(bytes, slice);
    });
}

PreviewTileLoader::PreviewTileLoader(QObject *parent) : QObject(parent)
{
    cpuCapacity = int(mosaicraft::cpuLimit(qEnvironmentVariableIntValue("MOSAICRAFT_PREVIEW_DECODE_THREADS")));
    pool.setMaxThreadCount(cpuCapacity);
    // 同一快照只有一个追加写入位置，不能并发回收同一批素材。
    spills.setMaxThreadCount(1);
    spills.setThreadPriority(QThread::LowPriority);
}

void PreviewTileLoader::schedule()
{
    const auto image = current.lock();
    if (!image || !image->viewportAttached)
    {
        return;
    }

    const auto memory = mosaicraft::desktopMemorySample();
    const auto spare = mosaicraft::hostMemoryHeadroom(memory.total, memory.available);
    const auto tileBytes = quint64(std::max<qsizetype>(1, image->detailTileKiB)) * 1024;
    const int workers = int(mosaicraft::cpuWorkers(spare / tileBytes, cpuCapacity));
    const bool regional = image->source && image->source->metadata().supportsEfficientRegionRead;
    if (image->source && image->sourceOverview.isNull())
    {
        // 整帧解码独占剩余配额。Grid 总览与可见区域分摊，避免后台扫描堵住视口。
        if ((!regional || workers > 1) && !image->request->overviewStarted && active < workers)
        {
            const int available = workers - active;
            const int share = regional ? std::max(1, available / 2) : available;
            image->request->overviewStarted = start(image, 0, false, true, share);
        }
        if (!regional && (!image->request->overviewStarted || image->inFlight.contains(0)))
        {
            image->waitingForDetail = true;
            image->queueDetailProgress();
            return;
        }
    }
    image->fillQueue(workers);
    if (image->sourceTimer.isActive() && image->detailPending())
    {
        image->waitingForDetail = true;
        return;
    }
    while (active < workers && !image->queued.isEmpty())
    {
        if (!start(image, image->queued.first(), false, active == 0))
        {
            break;
        }
        image->queued.removeFirst();
    }
    // 单线程的最后一轮扫描可能全命中缓存，不能依赖下一次鼠标事件启动总览。
    if (regional && workers == 1 && !image->request->overviewStarted && !active)
    {
        image->request->overviewStarted = start(image, 0, false, true);
    }
    // 为下一次视口请求留出一个可立即运行的工作单元。
    const bool prefetch = spare >= tileBytes && !image->detailPending() && image->canPrefetch();
    const auto speculative = std::max(1, workers - 1);
    bool blocked = false;
    if (prefetch)
    {
        while (active < speculative)
        {
            const auto key = image->nextPrefetch();
            if (!key)
            {
                break;
            }
            if (!start(image, key, true))
            {
                blocked = true;
                break;
            }
        }
    }
    // Directional requests get the available decode slots before whole-image warmup.
    if (!blocked && !image->detailPending() && !image->canPrefetch())
    {
        while (active < speculative && quint64(active + 1) <= spare / tileBytes && image->canWarmMaterials())
        {
            const auto asset = image->nextWarmMaterial();
            if (!asset)
            {
                break;
            }
            if (image->raster->decodedCache())
            {
                if (!warm(image, asset))
                {
                    --image->warmCursor;
                    blocked = true;
                    break;
                }
            }
            else
            {
                if (!start(image, asset, true))
                {
                    --image->warmCursor;
                    blocked = true;
                    break;
                }
            }
        }
    }
    const bool scanBackground = !blocked && active == 0 && ((prefetch && image->canPrefetch()) ||
        (spare >= tileBytes && !image->canPrefetch() && image->canWarmMaterials()));
    if (active < workers && (image->walk.pending() || scanBackground) &&
        !scanPosted)
    {
        scanPosted = true;
        QTimer::singleShot(0, this, [this]
        {
            scanPosted = false;
            schedule();
        });
    }

    const bool pending = image->detailPending();
    if (std::exchange(image->waitingForDetail, pending) && !pending)
    {
        Q_EMIT image->detailSettled();
    }
    image->queueDetailProgress();
}

std::shared_ptr<mosaicraft::HostAllocation> PreviewTileLoader::reserve(const PreviewImage &image, quint32 asset, bool display)
{
    const auto spanBytes = image.source ? 0 : image.spans[asset].bytes;
    const auto tileBytes = image.source && !asset ? quint64(overviewSide) * overviewSide * 3
                                                 : quint64(image.detailTileKiB) * 1024;
    const auto demand = spanBytes + tileBytes * (display ? (image.raster && image.raster->reference ? 4 : 2) : 1);
    auto allocation = std::make_shared<mosaicraft::HostAllocation>();
    return allocation->grow(demand) ? allocation : nullptr;
}

bool PreviewTileLoader::warm(const std::shared_ptr<PreviewImage> &image, quint32 asset)
{
    const auto allocation = reserve(*image, asset, false);
    if (!allocation)
    {
        return false;
    }
    image->warming.insert(asset);
    ++active;
    pool.start([this, owner = std::weak_ptr<PreviewImage>(image), directory = image->directory,
                raster = image->raster, span = image->spans[asset], asset, allocation]
    {
        try
        {
            const mosaicraft::CpuActivity cpu;
            raster->original(span, asset, false);
        }
        catch (const std::exception &)
        {
            // A failed speculative read must release its slot without failing the viewport.
        }
        allocation->release();
        QMetaObject::invokeMethod(this, [this, owner, asset]
        {
            --active;
            if (const auto image = owner.lock())
            {
                image->warming.remove(asset);
            }
            schedule();
        }, Qt::QueuedConnection);
    }, -1);
    return true;
}

bool PreviewTileLoader::start(const std::shared_ptr<PreviewImage> &image, quint32 key, bool background, bool required,
           int share)
{
    const auto asset = image->assetKey(key);
    const auto allocation = reserve(*image, asset, true);
    if (!allocation && !required)
    {
        return false;
    }
    const auto job = tileJob(key, asset);
    image->inFlight.insert(job);
    if (key)
    {
        ++image->detailJobsStarted;
    }
    active += share;
    const auto started = PreviewClock::now();

    const auto directory = image->directory;
    const auto raster = image->raster;
    const auto base = image->baseTiles;
    const size_t position = raster && raster->reference ? key - 1 : 0;
    const auto source = image->source;
    const auto request = image->request;
    const auto span = source ? mosaicraft::EditorTileSpan{} : image->spans[asset];
    const auto cell = source && key ? image->sourceCell(key) : QRect{};
    const int factor = source && key ? 1 << levelOf(key) : 1;
    pool.start([this, owner = std::weak_ptr<PreviewImage>(image), directory, raster, base, span, asset,
                position, key, job, background, started, allocation, source, request, cell, factor, share]
    {
        QImage pixels;
        QString error;
        bool obsolete = false;
        try
        {
            // 总览由图像源在真正解码时领取配额；外层重复领取会把内部并行降为串行。
            std::optional<mosaicraft::CpuActivity> cpu;
            if (share == 1)
            {
                cpu.emplace();
            }
            if (source)
            {
                mosaicraft::ImageRead task;
                task.threads = share;
                task.check = [request, key, factor]
                {
                    if (request->canceled)
                    {
                        throw std::runtime_error("preview closed");
                    }
                    // 总览和小块继续完成。大倍率缩小可能跨数千个 Grid 项，切层后
                    // 在已解码项或分带的边界停止，及时让出工作线程。
                    if (factor >= 4 && request->level != levelOf(key))
                    {
                        throw ObsoleteScale();
                    }
                };
                task.progress = [request](std::string_view phase, uint64_t done, uint64_t total)
                {
                    if (phase == "jxl_pixels")
                    {
                        request->done = done;
                        request->total = total;
                    }
                };
                if (source->metadata().supportsEfficientRegionRead)
                {
                    // Grid 原始项与 Qt 分辨率缓存各占一份，不能各自吃掉全部预算。
                    task.cacheLimit = mosaicraft::hostBufferBudget(16);
                }
                const cv::Size output((cell.width() + factor - 1) / factor, (cell.height() + factor - 1) / factor);
                auto block = key ? source->readScaledRegion({cell.x(), cell.y(), cell.width(), cell.height()}, output, task)
                                 : source->readOverview({overviewSide, overviewSide}, task);
                // 原尺寸 ROI 的步长可能是整张原图的宽度，避免按整行给每块重复计费。
                if (block.step != size_t(block.cols) * block.elemSize())
                {
                    block = block.clone();
                }
                pixels = displayPixels(std::make_shared<const cv::Mat>(std::move(block)));
            }
            else
            {
                pixels = displayPixels(raster->load(span, asset, position, *base));
            }
        }
        catch (const ObsoleteScale &)
        {
            obsolete = true;
        }
        catch (const std::exception &exception)
        {
            error = QString::fromUtf8(exception.what());
        }
        QMetaObject::invokeMethod(this, [this, owner, asset, key, job, background, started, allocation, request,
                                         error, obsolete, share, pixels = std::move(pixels)]() mutable
        {
            active -= share;
            const auto image = owner.lock();
            QRectF dirty;
            if (image && image->request == request)
            {
                image->inFlight.remove(job);
                if (request && !error.isEmpty() && image->visibleRegions.contains(key))
                {
                    image->sourceError = error;
                }
                if (key && !pixels.isNull())
                {
                    const auto now = PreviewClock::now();
                    image->decodeLatency.emplace_back(now, std::chrono::duration<qreal>(now - started).count());
                    while (!image->decodeLatency.empty() &&
                           now - image->decodeLatency.front().first > std::chrono::seconds(2))
                    {
                        image->decodeLatency.pop_front();
                    }
                }
                // Geometry changes only affect priority. A replaced blended cell
                // or a retired canvas cannot publish pixels into the current view.
                if (image == current.lock() && image->viewportAttached && image->assetKey(key) == asset &&
                    (!background || !image->prefetchPaused || image->visibleRegions.contains(key)))
                {
                    if (obsolete)
                    {
                        // GUI 收到取消前可能已经缩回原层，不能把它标记为解码失败。
                        if (image->visibleRegions.contains(key) && image->missingTile(key))
                        {
                            image->queued.append(key);
                        }
                    }
                    else if (key)
                    {
                        dirty = image->finishTile(key, std::move(pixels));
                    }
                    else if (!pixels.isNull())
                    {
                        image->sourceOverview = std::move(pixels);
                        dirty = image->requestedRect;
                    }
                }
            }
            if (!dirty.isEmpty())
            {
                image->queueRepaint(dirty);
            }
            if (allocation)
            {
                allocation->release();
            }
            schedule();
        }, Qt::QueuedConnection);
    });
    return true;
}
