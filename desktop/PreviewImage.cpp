#include "PreviewImage.h"

#include "core/DeepZoomLayout.h"
#include "core/ImageCache.h"

#include <QCoreApplication>
#include <QFile>
#include <QPainter>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QXmlStreamReader>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace
{
quint64 tileJob(quint32 key, quint32 asset)
{
    return (quint64(key) << 32) | asset;
}
}

class PreviewTileLoader final : public QObject
{
public:
    static PreviewTileLoader &instance()
    {
        static auto *loader = new PreviewTileLoader(QCoreApplication::instance());
        return *loader;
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
    }

private:
    explicit PreviewTileLoader(QObject *parent) : QObject(parent)
    {
        const int cores = QThread::idealThreadCount();
        const int comparison = qEnvironmentVariableIntValue("MOSAICRAFT_PREVIEW_DECODE_THREADS");
        const int workers = comparison > 0 ? comparison : (cores > 0 ? cores / 2 : 2);
        pool.setMaxThreadCount(std::clamp(workers, 1, 4));
    }

    void schedule()
    {
        const auto image = current.lock();
        if (!image || image->requestedRect.isEmpty())
        {
            return;
        }

        const int workers = pool.maxThreadCount();
        image->fillQueue(workers * 4);
        while (active < workers && !image->queued.isEmpty())
        {
            const auto key = image->queued.takeFirst();
            start(image, key);
        }
        if (active < workers && image->walk.pending() && !scanPosted)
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
    }

    void start(const std::shared_ptr<PreviewImage> &image, quint32 key)
    {
        const auto asset = image->assetKey(key);
        const auto job = tileJob(key, asset);
        image->inFlight.insert(job);
        ++image->detailJobsStarted;
        ++active;

        const auto directory = image->directory;
        const auto raster = image->raster;
        const auto base = image->baseTiles;
        const size_t position = raster->reference ? key - 1 : 0;
        const auto span = image->spans[asset];
        pool.start([this, owner = std::weak_ptr<PreviewImage>(image), directory, raster, base, span, asset, position, key, job]
        {
            QImage pixels;
            try
            {
                // An old task must keep its immutable snapshot readable until it finishes.
                pixels = displayPixels(raster->load(span, asset, position, *base));
            }
            catch (const std::exception &)
            {
                // A failed read must still release the worker and settle the request.
            }
            QMetaObject::invokeMethod(this, [this, owner, asset, key, job, pixels = std::move(pixels)]() mutable
            {
                --active;
                const auto image = owner.lock();
                QRectF dirty;
                if (image)
                {
                    image->inFlight.remove(job);
                    // Geometry changes only affect priority. A replaced blended cell
                    // or a retired canvas cannot publish pixels into the current view.
                    if (image == current.lock() && image->viewportAttached && image->assetKey(key) == asset)
                    {
                        dirty = image->finishTile(key, std::move(pixels));
                    }
                }
                if (!dirty.isEmpty())
                {
                    image->queueRepaint(dirty);
                }
                schedule();
            }, Qt::QueuedConnection);
        });
    }

    std::weak_ptr<PreviewImage> current;
    int active = 0;
    bool scanPosted = false;
    QThreadPool pool;
};

PreviewImage::PreviewImage()
{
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

std::shared_ptr<PreviewImage> PreviewImage::openMosaic(std::shared_ptr<QTemporaryDir> directory, QSize grid,
                                                       QSize tileSize, QPixmap overview,
                                                       std::shared_ptr<const mosaicraft::EditorTileRaster> raster,
                                                       std::vector<uint32_t> keys,
                                                       std::vector<mosaicraft::EditorTileSpan> spans)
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

    auto image = std::shared_ptr<PreviewImage>(new PreviewImage);
    image->dimensions = {int(width), int(height)};
    image->grid = grid;
    image->tileCount = raster->reference ? cells : spans.size() - 1;
    image->tileSize = tileSize;
    image->overview = std::move(overview);
    image->tileKeys = std::move(keys);
    image->spans = std::move(spans);
    image->raster = std::move(raster);
    image->baseTiles = std::make_shared<mosaicraft::ImageCache>(0);
    image->directory = std::move(directory);
    return image;
}

std::shared_ptr<PreviewImage> PreviewImage::openPyramid(std::shared_ptr<QTemporaryDir> directory)
{
    if (!directory) return {};
    QFile descriptor(directory->filePath("pyramid/index.dzi"));
    if (!descriptor.open(QIODevice::ReadOnly) || descriptor.size() > 4096) return {};
    QXmlStreamReader xml(descriptor.readAll());
    if (!xml.readNextStartElement() || xml.name() != QStringLiteral("Image")) return {};
    const auto attributes = xml.attributes();
    const int edge = attributes.value("TileSize").toInt();
    if (edge != mosaicraft::deepZoomTileSize || attributes.value("Format") != QStringLiteral("jpg") ||
        attributes.value("Overlap") != QStringLiteral("0") || !xml.readNextStartElement() ||
        xml.name() != QStringLiteral("Size")) return {};
    const QSize size(xml.attributes().value("Width").toInt(), xml.attributes().value("Height").toInt());
    if (size.isEmpty()) return {};

    auto image = std::shared_ptr<PreviewImage>(new PreviewImage);
    image->dimensions = size;
    image->tileSize = {edge, edge};
    const auto levels = mosaicraft::deepZoomLevels(size.width(), size.height());
    image->topLevel = int(levels.size()) - 1;
    for (const auto &level : levels)
    {
        image->tileCount += level.files();
    }
    image->directory = std::move(directory);
    return image;
}

qsizetype PreviewImage::cachedKiB() const
{
    const auto baseBytes = baseTiles ? baseTiles->cachedBytes() : 0;
    return tiles.totalCost() + mosaicTiles.totalCost() + qsizetype((baseBytes + 1023) / 1024);
}

qsizetype PreviewImage::setCacheLimitKiB(qsizetype limit)
{
    // 素材重复引用不会增加解码工作集；金字塔边缘块按完整块估算上界。
    const quint64 tileKiB = (quint64(tileSize.width()) * tileSize.height() + 255) / 256;
    if (tileKiB && tileCount <= quint64(limit) / tileKiB)
    {
        limit = qsizetype(tileCount * tileKiB);
    }
    if (isMosaic())
    {
        const auto baseLimit = raster->reference ? limit / 4 : 0;
        if (limit - baseLimit < mosaicTiles.maxCost())
        {
            releaseViewport(requestedViewport);
        }
        baseTiles->setBudget(size_t(baseLimit) * 1024);
        mosaicTiles.setMaxCost(limit - baseLimit);
    }
    else
    {
        tiles.setMaxCost(limit);
    }
    return limit;
}

bool PreviewImage::replaceTile(int position, quint32 key, mosaicraft::EditorTileSpan span, QPixmap newOverview)
{
    if (!isMosaic() || position < 0 || size_t(position) >= tileKeys.size() || !key || key > spans.size() || newOverview.isNull())
    {
        return false;
    }
    if (key == spans.size())
    {
        spans.push_back(span);
    }
    tileKeys[size_t(position)] = key;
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
    // Rebuild the demand index on the next paint without invalidating unrelated cached pixels.
    walk = TileWalk();
    queued.clear();
    return true;
}

QImage PreviewImage::loadTile(const QString &name) const
{
    if (const auto cached = tiles.object(name)) return *cached;
    QImage tile(directory->filePath(name));
    if (!tile.isNull())
    {
        const auto bytes = tile.sizeInBytes();
        const auto cost = bytes / 1024 + (bytes % 1024 != 0);
        if (cost <= tiles.maxCost())
        {
            tiles.insert(name, new QImage(tile), cost);
        }
    }
    return tile;
}

quint32 PreviewImage::tileKey(int column, int row) const
{
    const auto index = size_t(row) * grid.width() + column;
    const auto asset = tileKeys[index];
    return asset && raster->reference ? quint32(index) + 1 : asset;
}

quint32 PreviewImage::assetKey(quint32 key) const
{
    return raster->reference ? tileKeys[key - 1] : key;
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
        requestedViewport = nullptr;
        requestedRect = {};
        walk = TileWalk();
        queued.clear();
        visibleRegions.clear();
        failed.clear();
        visibleTiles.clear();
        waitingForDetail = false;
        viewportAttached = false;
        repaintTimer.stop();
        dirtyRegion = {};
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

void PreviewImage::requestTiles(QRectF visible, const void *viewport)
{
    const auto bounds = tileBounds(visible);
    if (viewportAttached && viewport == requestedViewport && bounds == walk.bounds)
    {
        requestedRect = visible;
        return;
    }

    requestedRect = visible;
    requestedViewport = viewport;
    viewportAttached = true;
    walk = TileWalk(bounds);
    queued.clear();
    visibleRegions.clear();
    failed.clear();
    if (visible.isEmpty())
    {
        waitingForDetail = false;
        repaintTimer.stop();
        dirtyRegion = {};
    }
    PreviewTileLoader::instance().request(shared_from_this());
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
        if (!mosaicTiles.contains(key) && !visibleTiles.contains(key) && !failed.contains(key) &&
            !inFlight.contains(tileJob(key, assetKey(key))))
        {
            queued.append(key);
        }
    }
}

QRectF PreviewImage::finishTile(quint32 key, QImage image)
{
    // An unfinished index may not yet contain every visible use of this asset.
    const auto dirty = (walk.pending() ? requestedRect : visibleRegions.value(key)).intersected(requestedRect);
    if (image.isNull())
    {
        if (!dirty.isEmpty())
        {
            failed.insert(key);
        }
        return dirty;
    }

    const auto cost = (image.sizeInBytes() + 1023) / 1024;
    if (cost <= mosaicTiles.maxCost())
    {
        mosaicTiles.insert(key, new QImage(std::move(image)), cost);
    }
    else if (!dirty.isEmpty() && cost <= visibleTiles.maxCost())
    {
        visibleTiles.insert(key, new QImage(std::move(image)), cost);
    }
    else
    {
        return {};
    }
    return dirty;
}

void PreviewImage::paint(QPainter *painter, QRectF visible, qreal density, const void *viewport, QRectF demand)
{
    const QRectF bounds{QPointF(), QSizeF(dimensions)};
    visible = visible.intersected(bounds);
    if (visible.isEmpty() || density <= 0) return;
    const bool mosaic = isMosaic();
    if (mosaic && density < qMin(qreal(overview.width()) / dimensions.width(),
                                  qreal(overview.height()) / dimensions.height()))
    {
        requestTiles({}, viewport);
        painter->drawPixmap(bounds, overview, QRectF(overview.rect()));
        return;
    }
    if (mosaic)
    {
        requestTiles(demand.isEmpty() ? visible : demand.intersected(bounds), viewport);
    }

    // Deep Zoom levels are powers of two. The highest level is always the native raster.
    const int reduction = mosaic || density >= 1 ? 0 : qMin(topLevel, int(std::floor(std::log2(1 / density))));
    const qreal scale = std::ldexp(1.0, reduction);
    const QSizeF span(tileSize.width() * scale, tileSize.height() * scale);
    const int firstColumn = int(std::floor(visible.left() / span.width()));
    const int lastColumn = int(std::ceil(visible.right() / span.width()));
    const int firstRow = int(std::floor(visible.top() / span.height()));
    const int lastRow = int(std::ceil(visible.bottom() / span.height()));
    painter->save();
    painter->setClipRect(bounds, Qt::IntersectClip);
    for (int row = firstRow; row < lastRow; ++row)
    {
        for (int column = firstColumn; column < lastColumn; ++column)
        {
            const QPointF origin(column * span.width(), row * span.height());
            if (mosaic)
            {
                const auto key = tileKey(column, row);
                const auto *tile = mosaicTiles.object(key);
                if (!tile)
                {
                    tile = visibleTiles.object(key);
                }
                const QRectF cell(origin, span);
                if (tile)
                {
                    painter->drawImage(cell, *tile, QRectF(tile->rect()));
                }
                else if (key && !failed.contains(key))
                {
                    const qreal sx = qreal(overview.width()) / dimensions.width();
                    const qreal sy = qreal(overview.height()) / dimensions.height();
                    painter->drawPixmap(cell, overview, QRectF(cell.x() * sx, cell.y() * sy, cell.width() * sx, cell.height() * sy));
                }
                else
                {
                    painter->fillRect(cell, Qt::black);
                }
                continue;
            }
            const auto tile = loadTile(QString("pyramid/index_files/%1/%2_%3.jpg").arg(topLevel - reduction).arg(column).arg(row));
            if (tile.isNull())
            {
                painter->fillRect(QRectF(origin, span), Qt::black);
            }
            else
            {
                painter->drawImage(QRectF(origin, QSizeF(tile.width() * scale, tile.height() * scale)),
                                   tile, QRectF(tile.rect()));
            }
        }
    }
    painter->restore();
}
