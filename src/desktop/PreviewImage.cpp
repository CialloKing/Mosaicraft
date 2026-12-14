#include "PreviewImage.h"

#include "core/ImageCache.h"
#include "core/DesktopPreviewMemory.h"
#include "core/ProcessResources.h"

#include <QCoreApplication>
#include <QPainter>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>
#include <QTimer>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <utility>

namespace
{
using PreviewClock = std::chrono::steady_clock;
constexpr int tileSide = 512;
constexpr int overviewSide = 2048;
struct ObsoleteScale
{
};

// 每张图有独立缓存。源图每轴最多一百万像素，14 位格坐标还留有补边余量。
constexpr int coordinateBits = 14;
constexpr quint32 coordinateMask = (1u << coordinateBits) - 1;
int levelOf(quint32 key)
{
    return int(key >> (2 * coordinateBits)) - 1;
}

quint64 tileJob(quint32 key, quint32 asset)
{
    return (quint64(key) << 32) | asset;
}
}

class PreviewTileLoader final : public QObject
{
public:
    static PreviewTileLoader &instance(bool target = false)
    {
        static auto *loader = new PreviewTileLoader(QCoreApplication::instance());
        // 对比视图有两个同时活动的视口，不能互相撤销可见区。
        static auto *targets = new PreviewTileLoader(QCoreApplication::instance());
        return target ? *targets : *loader;
    }

    void request(const std::shared_ptr<PreviewImage> &image)
    {
        if (auto previous = current.lock(); previous && previous != image)
        {
            previous->releaseViewport(previous->requestedViewport);
        }
        current = image;
        schedule();
    }

    ~PreviewTileLoader() override
    {
        pool.waitForDone();
        spills.waitForDone();
    }

    bool reclaim(std::shared_ptr<const mosaicraft::EditorTileRaster> raster,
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

private:
    explicit PreviewTileLoader(QObject *parent) : QObject(parent)
    {
        cpuCapacity = int(mosaicraft::cpuLimit(qEnvironmentVariableIntValue("MOSAICRAFT_PREVIEW_DECODE_THREADS")));
        pool.setMaxThreadCount(cpuCapacity);
        // 同一快照只有一个追加写入位置，不能并发回收同一批素材。
        spills.setMaxThreadCount(1);
        spills.setThreadPriority(QThread::LowPriority);
    }

    void schedule()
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

    std::shared_ptr<mosaicraft::HostAllocation> reserve(const PreviewImage &image, quint32 asset, bool display)
    {
        const auto spanBytes = image.source ? 0 : image.spans[asset].bytes;
        const auto tileBytes = image.source && !asset ? quint64(overviewSide) * overviewSide * 3
                                                     : quint64(image.detailTileKiB) * 1024;
        const auto demand = spanBytes + tileBytes * (display ? (image.raster && image.raster->reference ? 4 : 2) : 1);
        auto allocation = std::make_shared<mosaicraft::HostAllocation>();
        return allocation->grow(demand) ? allocation : nullptr;
    }

    bool warm(const std::shared_ptr<PreviewImage> &image, quint32 asset)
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

    bool start(const std::shared_ptr<PreviewImage> &image, quint32 key, bool background, bool required = false,
               int share = 1)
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
                if (!source || key)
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

    std::weak_ptr<PreviewImage> current;
    int active = 0;
    bool scanPosted = false;
    int cpuCapacity = 1;
    QThreadPool pool;
    QThreadPool spills;
};

PreviewImage::PreviewImage()
{
    bool comparison = false;
    const int prefetch = qEnvironmentVariableIntValue("MOSAICRAFT_PREVIEW_PREFETCH", &comparison);
    // 回放中预测虽提高首帧命中率，但交互 P95 超过容差。先只默认调度可见区域。
    prefetchEnabled = comparison && prefetch > 0;
    idleTimer.setSingleShot(true);
    idleTimer.setTimerType(Qt::PreciseTimer);
    idleTimer.setInterval(150);
    connect(&idleTimer, &QTimer::timeout, this, [this]
    {
        warmAllowed = !prefetchPaused;
        if (warmAllowed && viewportAttached)
        {
            PreviewTileLoader::instance(bool(source)).request(shared_from_this());
        }
    });

    // 合并连续滚轮的高清需求，不延迟当前帧的缓存绘制和首次整图解码。
    sourceTimer.setSingleShot(true);
    sourceTimer.setInterval(24);
    connect(&sourceTimer, &QTimer::timeout, this, [this]
    {
        PreviewTileLoader::instance(true).request(shared_from_this());
    });

    // A non-restarting timer bounds latency even if workers keep completing tiles.
    repaintTimer.setSingleShot(true);
    repaintTimer.setTimerType(Qt::PreciseTimer);
    repaintTimer.setInterval(8);
    connect(&repaintTimer, &QTimer::timeout, this, [this]
    {
        const auto dirty = std::exchange(dirtyRegion, {}).intersected(requestedRect);
        if (!dirty.isEmpty())
        {
            Q_EMIT tileReady(dirty);
        }
    });
    detailProgressTimer.setSingleShot(true);
    detailProgressTimer.setInterval(125);
    connect(&detailProgressTimer, &QTimer::timeout, this, &PreviewImage::detailProgressChanged);
}

void PreviewImage::queueDetailProgress()
{
    if (!detailProgressTimer.isActive())
    {
        detailProgressTimer.start();
    }
}

void PreviewImage::queueRepaint(QRectF dirty)
{
    dirtyRegion = dirtyRegion.united(dirty);
    if (!repaintTimer.isActive())
    {
        repaintTimer.start();
    }
}

QImage displayPixels(const mosaicraft::EditorPixels &pixels)
{
    if (!pixels || pixels->empty())
    {
        return {};
    }
    // Qt copies the image handle while Core owns the original read-only BGR buffer.
    auto owner = std::make_unique<mosaicraft::EditorPixels>(pixels);
    const QImage image(pixels->ptr(), pixels->cols, pixels->rows, qsizetype(pixels->step), QImage::Format_BGR888,
        [](void *item) { delete static_cast<mosaicraft::EditorPixels *>(item); }, owner.get());
    if (!image.isNull())
    {
        owner.release();
    }
    return image;
}

std::shared_ptr<PreviewImage> PreviewImage::openImageSource(std::shared_ptr<mosaicraft::ImageSource> source)
{
    auto image = std::make_shared<PreviewImage>();
    const auto size = source->metadata().size();
    image->source = std::move(source);
    image->dimensions = {size.width, size.height};
    image->detailTileKiB = tileSide * tileSide * 3 / 1024;
    image->prefetchEnabled = true;
    return image;
}

std::shared_ptr<PreviewImage> PreviewImage::openMosaic(std::shared_ptr<QTemporaryDir> directory, QSize grid,
                                                       QSize tileSize, QPixmap overview,
                                                       std::shared_ptr<const mosaicraft::EditorTileRaster> raster,
                                                       std::vector<uint32_t> keys,
                                                       std::vector<mosaicraft::EditorTileSpan> spans,
                                                       std::shared_ptr<mosaicraft::ImageCache> detail)
{
    const qint64 width = qint64(grid.width()) * tileSize.width();
    const qint64 height = qint64(grid.height()) * tileSize.height();
    const qint64 cells = qint64(grid.width()) * grid.height();
    if (!directory || !raster || spans.empty() || grid.isEmpty() || tileSize.isEmpty() || overview.isNull() ||
        width > std::numeric_limits<int>::max() || height > std::numeric_limits<int>::max() ||
        cells > std::numeric_limits<int>::max() || size_t(cells) != keys.size())
    {
        return {};
    }

    auto image = std::make_shared<PreviewImage>();
    image->dimensions = {int(width), int(height)};
    image->grid = grid;
    image->tileCount = raster->reference ? cells : spans.size() - 1;
    image->tileSize = tileSize;
    image->detailTileKiB = qsizetype((quint64(tileSize.width()) * tileSize.height() * 3 + 1023) / 1024);
    image->overview = std::move(overview);
    image->tileKeys = std::move(keys);
    image->spans = std::move(spans);
    image->raster = std::move(raster);
    image->baseTiles = image->raster->decodedCache();
    if (!image->baseTiles && detail && !image->raster->reference)
    {
        // 无叠加时 QImage 直接持有素材像素，移交所有权后只计入显示缓存。
        const auto decoded = detail->takeImages();
        image->mosaicTiles.setMaxCost(image->detailTileKiB * qsizetype(decoded.size()));
        for (const auto &[key, pixels] : decoded)
        {
            image->mosaicTiles.insert(quint32(key), new QImage(displayPixels(pixels)), image->detailTileKiB);
        }
    }
    if (!image->baseTiles)
    {
        image->baseTiles = detail && image->raster->reference ? std::move(detail) : std::make_shared<mosaicraft::ImageCache>(0);
    }
    image->directory = std::move(directory);
    return image;
}

qsizetype PreviewImage::cachedKiB() const
{
    const auto baseBytes = baseTiles ? baseTiles->cachedBytes() : 0;
    qsizetype shared = 0;
    if (raster && !raster->reference && baseBytes)
    {
        const auto countShared = [&](const auto &cache)
        {
            for (const auto key : cache.keys())
            {
                auto pixels = baseTiles->find(int(key), tileSize.width(), tileSize.height());
                if (!pixels)
                {
                    pixels = baseTiles->find(int(key), 0, 0);
                }
                const auto *display = cache.object(key);
                if (pixels && pixels->data == display->constBits())
                {
                    shared += (display->sizeInBytes() + 1023) / 1024;
                }
            }
        };
        countShared(mosaicTiles);
        countShared(visibleTiles);
    }
    return visibleTiles.totalCost() + mosaicTiles.totalCost() - shared + qsizetype((baseBytes + 1023) / 1024)
           + (sourceOverview.sizeInBytes() + 1023) / 1024;
}

qsizetype PreviewImage::setCacheLimitKiB(qsizetype limit)
{
    // 素材重复引用不会增加解码工作集，边缘格按完整格估算上界。
    const quint64 tileKiB = (quint64(tileSize.width()) * tileSize.height() + 255) / 256;
    const auto baseCount = raster && raster->reference && baseTiles ? spans.size() - 1 : 0;
    const auto displayCount = tileCount + baseCount;
    if (tileKiB && displayCount <= quint64(limit) / tileKiB)
    {
        limit = qsizetype(displayCount * tileKiB);
    }
    const auto demand = [limit, tile = detailTileKiB](quint64 count)
    {
        return count > quint64(limit / tile) ? limit : qsizetype(count * tile);
    };
    const auto baseDemand = demand(spans.size() - 1);
    const auto displayDemand = demand(tileCount);
    // 全部工作集放得下时给原尺寸素材留足空间。只放得下部分时给当前视口和方向预取留出大头。
    const auto baseLimit = raster->decodedCache() ? std::min(baseDemand, std::max(limit / 4, limit - displayDemand)) : 0;
    const auto detailLimit = limit - baseLimit;
    const auto previous = mosaicTiles.maxCost();
    if (detailLimit < mosaicTiles.totalCost())
    {
        keepVisibleRecent();
    }
    baseTiles->setBudget(size_t(baseLimit) * 1024);
    mosaicTiles.setMaxCost(detailLimit);
    if (previous != detailLimit)
    {
        warmCursor = 0;
        if (viewportAttached && !requestedRect.isEmpty())
        {
            // Reconsider demand after eviction or after the temporary cache gains space.
            walk = TileWalk();
            requestTiles(requestedRect, requestedViewport, requestedDensity);
        }
        else if (viewportAttached && (canPrefetch() || canWarmMaterials()))
        {
            PreviewTileLoader::instance(bool(source)).request(shared_from_this());
        }
    }
    return limit;
}

bool PreviewImage::replaceTile(int position, quint32 key, mosaicraft::EditorTileSpan span, QPixmap newOverview)
{
    if (position < 0 || size_t(position) >= tileKeys.size() || !key || key > spans.size() || newOverview.isNull())
    {
        return false;
    }
    if (key == spans.size())
    {
        spans.push_back(span);
    }
    tileKeys[size_t(position)] = key;
    warmOrder.clear();
    warmCursor = 0;
    warmOrderReady = false;
    if (raster->reference)
    {
        const auto cell = quint32(position) + 1;
        mosaicTiles.remove(cell);
        visibleTiles.remove(cell);
        failed.remove(cell);
    }
    else
    {
        tileCount = qMin(tileKeys.size(), spans.size() - 1);
    }
    overview = std::move(newOverview);
    // Rebuild the demand index without invalidating unrelated cached pixels.
    walk = TileWalk();
    outskirtsBounds = {};
    if (viewportAttached && !requestedRect.isEmpty())
    {
        requestTiles(requestedRect, requestedViewport, requestedDensity);
    }
    return true;
}

quint32 PreviewImage::tileKey(int column, int row) const
{
    if (source)
    {
        // 0 保留给图片级总览任务，不随当前网格列数重新编号。
        return (quint32(sourceLevel + 1) << (2 * coordinateBits)) | (quint32(row) << coordinateBits) | quint32(column);
    }
    const auto index = size_t(row) * grid.width() + column;
    const auto asset = tileKeys[index];
    return asset && raster->reference ? quint32(index) + 1 : asset;
}

QRect PreviewImage::sourceCell(quint32 key) const
{
    const int side = tileSide << levelOf(key);
    const int left = int(key & coordinateMask) * side;
    const int top = int((key >> coordinateBits) & coordinateMask) * side;
    return {left, top, std::min(side, dimensions.width() - left), std::min(side, dimensions.height() - top)};
}

quint32 PreviewImage::assetKey(quint32 key) const
{
    return raster && raster->reference ? tileKeys[key - 1] : key;
}

QRect PreviewImage::tileBounds(QRectF area) const
{
    if (area.isEmpty())
    {
        return {};
    }
    const int left = int(std::floor(area.left() / tileSize.width()));
    const int top = int(std::floor(area.top() / tileSize.height()));
    const int right = int(std::ceil(area.right() / tileSize.width()));
    const int bottom = int(std::ceil(area.bottom() / tileSize.height()));
    return {left, top, right - left, bottom - top};
}

QRectF PreviewImage::tileRect(QPoint position) const
{
    return {QPointF(qreal(position.x()) * tileSize.width(), qreal(position.y()) * tileSize.height()), QSizeF(tileSize)};
}

PreviewImage::TileWalk::TileWalk(QRect area) : bounds(area)
{
    if (!area.isEmpty())
    {
        center = {area.x() + (area.width() - 1) / 2, area.y() + (area.height() - 1) / 2};
        lastRadius = qMax(area.right() - center.x(), area.bottom() - center.y());
    }
}

bool PreviewImage::TileWalk::next(QPoint &position)
{
    while (band.isEmpty() && pending())
    {
        // Build just one clipped edge of the ring. Wide or narrow viewports can skip empty edges.
        const qint64 left = qint64(center.x()) - radius;
        const qint64 right = qint64(center.x()) + radius;
        const qint64 top = qint64(center.y()) - radius;
        const qint64 bottom = qint64(center.y()) + radius;
        const int x0 = int(qMax<qint64>(bounds.left(), left));
        const int x1 = int(qMin<qint64>(bounds.right(), right));
        const int y0 = int(qMax<qint64>(bounds.top(), top + 1));
        const int y1 = int(qMin<qint64>(bounds.bottom(), bottom - 1));
        switch (side++)
        {
        case 0:
            if (top >= bounds.top())
            {
                band = QRect(QPoint(x0, int(top)), QPoint(x1, int(top)));
            }
            break;
        case 1:
            if (radius && bottom <= bounds.bottom())
            {
                band = QRect(QPoint(x0, int(bottom)), QPoint(x1, int(bottom)));
            }
            break;
        case 2:
            if (left >= bounds.left() && y0 <= y1)
            {
                band = QRect(QPoint(int(left), y0), QPoint(int(left), y1));
            }
            break;
        case 3:
            if (right <= bounds.right() && y0 <= y1)
            {
                band = QRect(QPoint(int(right), y0), QPoint(int(right), y1));
            }
            break;
        }
        if (side == 4)
        {
            side = 0;
            ++radius;
        }
        cursor = band.topLeft();
    }
    if (band.isEmpty())
    {
        return false;
    }
    position = cursor;
    if (cursor.x() < band.right())
    {
        cursor.rx()++;
    }
    else if (cursor.y() < band.bottom())
    {
        cursor.ry()++;
    }
    else
    {
        band = {};
    }
    return true;
}

void PreviewImage::releaseViewport(const void *viewport)
{
    if (viewportAttached && requestedViewport == viewport)
    {
        if (request)
        {
            request->canceled = true;
            request.reset();
            inFlight.clear();
            mosaicTiles.clear();
            sourceOverview = {};
            sourceTimer.stop();
        }
        requestedViewport = nullptr;
        requestedRect = {};
        viewportArea = {};
        walk = TileWalk();
        queued.clear();
        visibleRegions.clear();
        visibleReady = 0;
        failed.clear();
        visibleTiles.clear();
        waitingForDetail = false;
        viewportAttached = false;
        outskirts.clear();
        outskirtsBounds = {};
        panDirection = {};
        panVelocity = zoomVelocity = {};
        lastMotion = {};
        warmCursor = 0;
        unseenReady.clear();
        warmAllowed = false;
        idleTimer.stop();
        repaintTimer.stop();
        dirtyRegion = {};
        queueDetailProgress();
    }
}

bool PreviewImage::detailPending() const
{
    if (requestedRect.isEmpty())
    {
        return false;
    }
    return walk.pending() || !queued.isEmpty() || std::any_of(inFlight.cbegin(), inFlight.cend(), [this](quint64 job)
    {
        const auto key = quint32(job >> 32);
        return visibleRegions.contains(key) && assetKey(key) == quint32(job);
    });
}

void PreviewImage::requestTiles(QRectF area, const void *viewport, qreal density, bool detail)
{
    const auto visible = detail ? area : QRectF();
    const auto bounds = tileBounds(visible);
    const bool sameViewport = viewportAttached && viewport == requestedViewport;
    const bool geometryChanged = !sameViewport || area != viewportArea || !qFuzzyCompare(density, requestedDensity);
    const bool newDemand = !sameViewport || bounds != walk.bounds;
    if (prefetchEnabled && (geometryChanged || newDemand))
    {
        QPoint direction;
        const auto now = PreviewClock::now();
        const auto elapsed = std::chrono::duration<qreal>(now - lastMotion).count();
        if (geometryChanged)
        {
            panVelocity = zoomVelocity = {};
            if (sameViewport && !visible.isEmpty() && !requestedRect.isEmpty() &&
                lastMotion != PreviewClock::time_point{} && elapsed > 0)
            {
                const auto delta = visible.center() - requestedRect.center();
                const auto sign = [](qreal value)
                {
                    return int(value > 0) - int(value < 0);
                };
                direction = QPoint(sign(delta.x()), sign(delta.y()));
                panVelocity = delta / elapsed;
                zoomVelocity = QPointF(visible.width() - requestedRect.width(),
                                       visible.height() - requestedRect.height()) / elapsed;
            }
            lastMotion = now;
        }
        else
        {
            direction = panDirection;
        }
        updatePrefetch(visible, direction);
        if (geometryChanged)
        {
            warmAllowed = false;
            if (!prefetchPaused)
            {
                idleTimer.start();
            }
        }
    }

    requestedRect = visible;
    viewportArea = area;
    requestedDensity = density;
    requestedViewport = viewport;
    viewportAttached = true;
    const auto visibleCells = quint64(bounds.width()) * bounds.height();
    visibleTiles.setMaxCost(qsizetype(std::min<quint64>(quint64(std::numeric_limits<qsizetype>::max()),
        visibleCells * quint64(detailTileKiB))));
    if (newDemand)
    {
        if (source)
        {
            if (!request)
            {
                request = std::make_shared<SourceRequest>();
            }
            else if (!waitingForDetail)
            {
                request->start = PreviewClock::now();
            }
            request->level = sourceLevel;
            if (sameViewport)
            {
                sourceTimer.start();
            }
            sourceError.clear();
        }
        walk = TileWalk(bounds);
        queued.clear();
        visibleRegions.clear();
        visibleReady = 0;
        unseenReady.clear();
        failed.clear();
    }
    if (visible.isEmpty())
    {
        waitingForDetail = false;
        repaintTimer.stop();
        dirtyRegion = {};
    }
    if (newDemand || (prefetchEnabled && geometryChanged))
    {
        PreviewTileLoader::instance(bool(source)).request(shared_from_this());
    }
}

void PreviewImage::setPrefetchPaused(bool paused)
{
    if (prefetchPaused == paused)
    {
        return;
    }
    prefetchPaused = paused;
    warmAllowed = false;
    idleTimer.stop();
    if (prefetchEnabled && !paused && viewportAttached)
    {
        // A job already running when we paused may have finished without being admitted.
        outskirtsBounds = {};
        warmCursor = 0;
        updatePrefetch(requestedRect, panDirection);
        idleTimer.start();
        PreviewTileLoader::instance(bool(source)).request(shared_from_this());
    }
}

void PreviewImage::suspendFullWarmup(bool suspended)
{
    if (fullWarmupSuspended == suspended)
    {
        return;
    }
    fullWarmupSuspended = suspended;
    if (!suspended && viewportAttached && canWarmMaterials())
    {
        PreviewTileLoader::instance(bool(source)).request(shared_from_this());
    }
}

bool PreviewImage::reclaimSnapshot(size_t bytes)
{
    return raster && PreviewTileLoader::instance().reclaim(raster, directory, bytes,
                                                          std::chrono::milliseconds(repaintTimer.interval()));
}

qreal PreviewImage::detailLatency() const
{
    std::vector<qreal> values;
    values.reserve(decodeLatency.size());
    const auto recent = PreviewClock::now() - std::chrono::seconds(2);
    for (const auto &[time, latency] : decodeLatency)
    {
        if (time >= recent)
        {
            values.push_back(latency);
        }
    }
    if (values.empty())
    {
        return 0;
    }
    const auto index = static_cast<size_t>(std::ceil(0.95 * values.size())) - 1;
    std::nth_element(values.begin(), values.begin() + index, values.end());
    return values[index];
}

void PreviewImage::updatePrefetch(QRectF visible, QPoint direction)
{
    const auto time = detailLatency();
    const auto memory = mosaicraft::desktopMemorySample();
    const auto spare = mosaicraft::hostMemoryHeadroom(memory.total, memory.available);
    const auto cellBytes = quint64(std::max<qsizetype>(1, detailTileKiB)) * 1024;
    const auto cells = std::min(spare / cellBytes, quint64(mosaicTiles.maxCost()) / std::max<quint64>(1, detailTileKiB));
    const auto range = std::sqrt(qreal(cells));
    const auto limitX = std::min(visible.width(), range * tileSize.width());
    const auto limitY = std::min(visible.height(), range * tileSize.height());
    const auto zoomX = std::max(qreal(0), zoomVelocity.x() * time / 2);
    const auto zoomY = std::max(qreal(0), zoomVelocity.y() * time / 2);
    const auto x = panVelocity.x() * time, y = panVelocity.y() * time;
    const auto left = std::min(limitX, tileSize.width() + zoomX + std::max(qreal(0), -x));
    const auto right = std::min(limitX, tileSize.width() + zoomX + std::max(qreal(0), x));
    const auto top = std::min(limitY, tileSize.height() + zoomY + std::max(qreal(0), -y));
    const auto bottom = std::min(limitY, tileSize.height() + zoomY + std::max(qreal(0), y));
    const auto expanded = visible.adjusted(-left, -top, right, bottom);
    const auto area = tileBounds(expanded.intersected(QRectF(QPointF(), QSizeF(dimensions))));
    const auto inner = tileBounds(visible);
    if (area == outskirtsBounds && inner == walk.bounds && direction == panDirection)
    {
        return;
    }
    panDirection = direction;
    outskirtsBounds = area;
    outskirts.clear();
    if (inner.isEmpty())
    {
        return;
    }

    // The strips are disjoint. Scan the leading edge first without walking the already visible cells.
    std::array<QRect, 4> strips
    {
        QRect(area.left(), inner.top(), inner.left() - area.left(), inner.height()),
        QRect(inner.right() + 1, inner.top(), area.right() - inner.right(), inner.height()),
        QRect(area.left(), area.top(), area.width(), inner.top() - area.top()),
        QRect(area.left(), inner.bottom() + 1, area.width(), area.bottom() - inner.bottom())
    };
    if (direction.x() > 0)
    {
        std::swap(strips[0], strips[1]);
    }
    else if (!direction.x() && direction.y())
    {
        std::swap(strips[0], strips[direction.y() < 0 ? 2 : 3]);
    }
    for (const auto &strip : strips)
    {
        if (!strip.isEmpty())
        {
            outskirts.append(TileWalk(strip));
        }
    }
}

bool PreviewImage::canWarmMaterials() const
{
    if (!prefetchEnabled || prefetchPaused || !warmAllowed || fullWarmupSuspended || viewportArea.isEmpty() ||
        !raster || (warmOrderReady && warmCursor >= warmOrder.size()))
    {
        return false;
    }
    if (!raster->decodedCache())
    {
        return !raster->reference && mosaicTiles.maxCost() - mosaicTiles.totalCost() >= detailTileKiB;
    }
    return baseTiles->spareBytes() / (size_t(detailTileKiB) * 1024) > size_t(warming.size());
}

qsizetype PreviewImage::keepVisibleRecent()
{
    qsizetype resident = 0;
    for (auto it = visibleRegions.cbegin(); it != visibleRegions.cend(); ++it)
    {
        if (mosaicTiles.object(it.key()))
        {
            resident += detailTileKiB;
        }
    }
    return resident;
}

bool PreviewImage::canPrefetch()
{
    if (!prefetchEnabled || prefetchPaused || outskirts.isEmpty() || (source && !warmAllowed))
    {
        return false;
    }
    const auto spare = mosaicTiles.maxCost() - detailTileKiB;
    return spare >= 0 && (mosaicTiles.totalCost() <= spare || keepVisibleRecent() <= spare);
}

bool PreviewImage::missingTile(quint32 key) const
{
    return key && !mosaicTiles.contains(key) && !visibleTiles.contains(key) && !failed.contains(key) &&
           !inFlight.contains(tileJob(key, assetKey(key)));
}

quint32 PreviewImage::nextPrefetch()
{
    for (int visited = 0; visited < 256; ++visited)
    {
        QPoint cell;
        while (!outskirts.isEmpty() && !outskirts.first().next(cell))
        {
            outskirts.removeFirst();
        }
        if (!outskirts.isEmpty())
        {
            const auto key = tileKey(cell.x(), cell.y());
            if (!visibleRegions.contains(key) && missingTile(key))
            {
                return key;
            }
            continue;
        }
        break;
    }
    return 0;
}

quint32 PreviewImage::nextWarmMaterial()
{
    if (!warmOrderReady)
    {
        std::vector<size_t> counts(spans.size());
        for (const auto key : tileKeys)
        {
            ++counts[key];
        }
        for (size_t key = 1; key < counts.size(); ++key)
        {
            if (counts[key])
            {
                warmOrder.push_back(static_cast<quint32>(key));
            }
        }
        // Equal counts keep snapshot order, which also preserves locality when reading disk spans.
        std::stable_sort(warmOrder.begin(), warmOrder.end(), [&](quint32 a, quint32 b)
        {
            return counts[a] > counts[b];
        });
        warmOrderReady = true;
    }
    const auto end = std::min(warmOrder.size(), warmCursor + 256);
    const bool shared = bool(raster->decodedCache());
    while (warmCursor < end)
    {
        const auto key = warmOrder[warmCursor++];
        if (shared ? (!warming.contains(key) && !baseTiles->find(int(key), 0, 0)) : missingTile(key))
        {
            return key;
        }
    }
    return 0;
}

void PreviewImage::fillQueue(qsizetype limit)
{
    // Bound the scan as well as the queue when a viewport contains many repeated or cached assets.
    QPoint position;
    for (int visited = 0; visited < 256 && queued.size() < limit && walk.next(position); ++visited)
    {
        const auto key = tileKey(position.x(), position.y());
        if (!key)
        {
            continue;
        }
        const auto cell = tileRect(position);
        auto region = visibleRegions.find(key);
        if (region != visibleRegions.end())
        {
            *region = region->united(cell);
            continue;
        }
        visibleRegions.insert(key, cell);
        if (unseenReady.remove(key))
        {
            queueRepaint(source ? cell.intersected(requestedRect) : requestedRect);
        }
        if (mosaicTiles.contains(key) || visibleTiles.contains(key))
        {
            ++visibleReady;
            continue;
        }
        if (raster && !raster->reference && baseTiles && missingTile(key))
        {
            auto cached = baseTiles->find(int(key), tileSize.width(), tileSize.height());
            if (!cached)
            {
                cached = baseTiles->find(int(key), 0, 0);
            }
            if (cached && cached->cols == tileSize.width() && cached->rows == tileSize.height())
            {
                queueRepaint(finishTile(key, displayPixels(cached)));
                continue;
            }
        }
        if (missingTile(key))
        {
            queued.append(key);
        }
    }
}

QRectF PreviewImage::finishTile(quint32 key, QImage image)
{
    const bool visible = visibleRegions.contains(key);
    // 源图键对应唯一矩形，不必等可见区扫描完，也不用整屏重画。
    const auto dirty = source ? QRectF(sourceCell(key)).intersected(requestedRect)
                              : visible ? (walk.pending() ? requestedRect : visibleRegions.value(key).intersected(requestedRect)) : QRectF();
    if (image.isNull())
    {
        failed.insert(key);
        if (!visible && walk.pending())
        {
            unseenReady.insert(key);
        }
        return dirty;
    }

    const auto cost = (image.sizeInBytes() + 1023) / 1024;
    const auto limit = mosaicTiles.maxCost();
    bool admit = cost <= limit;
    if (admit && cost > limit - mosaicTiles.totalCost())
    {
        // Make offscreen tiles the first eviction candidates. If the visible index is
        // incomplete, speculative work may only use free space.
        const auto visibleCost = visible || !walk.pending() ? keepVisibleRecent() : limit;
        admit = visible || cost <= limit - visibleCost;
    }
    if (admit)
    {
        mosaicTiles.insert(key, new QImage(std::move(image)), cost);
    }
    else if ((visible || walk.pending()) && cost > limit && cost <= visibleTiles.maxCost())
    {
        visibleTiles.insert(key, new QImage(std::move(image)), cost);
    }
    else
    {
        return {};
    }
    if (!visible && walk.pending())
    {
        // This key may occur later in the new viewport's incremental scan.
        unseenReady.insert(key);
    }
    if (visible)
    {
        // 只计当前需求表里实际就绪的唯一贴图，平移和缩放会重建需求表。
        ++visibleReady;
    }
    return dirty;
}

void PreviewImage::paintSourceFallback(QPainter *painter, QRectF visible)
{
    const auto draw = [&](const QImage &image, QRectF cell)
    {
        // 只向 Qt 提交可见部分，避免高倍率下整幅底图超出光栅画笔的坐标范围。
        const auto part = cell.intersected(visible);
        const auto sx = image.width() / cell.width(), sy = image.height() / cell.height();
        painter->drawImage(part, image, QRectF((part.x() - cell.x()) * sx, (part.y() - cell.y()) * sy,
                                              part.width() * sx, part.height() * sy));
    };
    if (sourceOverview.isNull())
    {
        painter->fillRect(visible, QColor(96, 96, 96));
    }
    else
    {
        draw(sourceOverview, QRectF(QPointF(), QSizeF(dimensions)));
    }

    // 只遍历实际驻留的旧块，避免大幅缩小时枚举整幅原图的细网格。粗层先画，细层覆盖。
    auto keys = mosaicTiles.keys() + visibleTiles.keys();
    keys.removeIf([&](quint32 key)
    {
        return levelOf(key) == sourceLevel || !visible.intersects(sourceCell(key));
    });
    std::sort(keys.begin(), keys.end(), std::greater<quint32>());
    for (const auto key : keys)
    {
        const auto *tile = mosaicTiles.object(key);
        draw(tile ? *tile : *visibleTiles.object(key), sourceCell(key));
    }
}

void PreviewImage::paint(QPainter *painter, QRectF visible, qreal density, const void *viewport, QRectF demand)
{
    const QRectF bounds{QPointF(), QSizeF(dimensions)};
    visible = visible.intersected(bounds);
    if (visible.isEmpty() || density <= 0)
    {
        return;
    }
    if (source)
    {
        // 按当前物理像素密度选择二次幂层级。只为视口及方向预取区创建 512 像素块。
        int level = 0;
        while (level < 11 && density * (1 << level) <= 0.5)
        {
            ++level;
        }
        if (level != sourceLevel)
        {
            // 同一格坐标在不同层可以覆盖完全不同的像素。只重建需求，保留解码和 LRU。
            sourceLevel = level;
            const int side = tileSide << level;
            tileSize = {side, side};
            walk = TileWalk();
            outskirtsBounds = {};
        }
        const auto limit = qsizetype(mosaicraft::hostBufferBudget(16) / 1024);
        mosaicTiles.setMaxCost(std::max<qsizetype>(0, limit - (sourceOverview.sizeInBytes() + 1023) / 1024));
    }
    if (!source && density < qMin(qreal(overview.width()) / dimensions.width(), qreal(overview.height()) / dimensions.height()))
    {
        requestTiles(demand.isEmpty() ? visible : demand.intersected(bounds), viewport, density, false);
        painter->drawPixmap(bounds, overview, QRectF(overview.rect()));
        return;
    }
    requestTiles(demand.isEmpty() ? visible : demand.intersected(bounds), viewport, density);

    const QSizeF span(tileSize);
    const int firstColumn = int(std::floor(visible.left() / span.width()));
    const int lastColumn = int(std::ceil(visible.right() / span.width()));
    const int firstRow = int(std::floor(visible.top() / span.height()));
    const int lastRow = int(std::ceil(visible.bottom() / span.height()));
    painter->save();
    painter->setClipRect(bounds, Qt::IntersectClip);
    if (source)
    {
        bool missing = false;
        for (int row = firstRow; row < lastRow && !missing; ++row)
        {
            for (int column = firstColumn; column < lastColumn; ++column)
            {
                const auto key = tileKey(column, row);
                if (!mosaicTiles.contains(key) && !visibleTiles.contains(key))
                {
                    missing = true;
                    break;
                }
            }
        }
        if (missing)
        {
            paintSourceFallback(painter, visible);
        }
    }
    for (int row = firstRow; row < lastRow; ++row)
    {
        for (int column = firstColumn; column < lastColumn; ++column)
        {
            const QPointF origin(column * span.width(), row * span.height());
            const auto key = tileKey(column, row);
            const auto *tile = mosaicTiles.object(key);
            if (!tile)
            {
                tile = visibleTiles.object(key);
            }
            const auto cell = source ? QRectF(origin, span).intersected(bounds) : QRectF(origin, span);
            if (tile)
            {
                painter->drawImage(cell, *tile, QRectF(tile->rect()));
            }
            else if (source)
            {
                continue;
            }
            else if (key && !failed.contains(key))
            {
                const qreal sx = qreal(overview.width()) / dimensions.width();
                const qreal sy = qreal(overview.height()) / dimensions.height();
                painter->drawPixmap(cell, overview,
                    QRectF(cell.x() * sx, cell.y() * sy, cell.width() * sx, cell.height() * sy));
            }
            else
            {
                painter->fillRect(cell, Qt::black);
            }
        }
    }
    painter->restore();
}
