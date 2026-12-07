#include "PreviewImage.h"

#include "core/DeepZoomLayout.h"
#include "core/ImageCache.h"

#include <QCoreApplication>
#include <QFile>
#include <QPainter>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QXmlStreamReader>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>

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
        pool.setMaxThreadCount(2);
    }

    struct Task
    {
        std::weak_ptr<PreviewImage> owner;
        quint64 revision = 0;
        quint32 key = 0;
    };

    void schedule()
    {
        auto image = current.lock();
        if (!image || image->interactiveOverlay)
        {
            return;
        }
        for (auto &task : active)
        {
            if (task.key)
            {
                continue;
            }
            for (const auto key : image->order)
            {
                if (std::any_of(active.begin(), active.end(), [&](const Task &entry)
                {
                    return entry.key == key && entry.owner.lock() == image;
                }))
                {
                    continue;
                }
                task = {image, image->revision, key};
                const auto slot = &task;
                const auto directory = image->directory;
                const auto raster = image->raster;
                const auto base = image->baseTiles;
                const size_t position = raster->reference ? key - 1 : 0;
                const auto asset = raster->reference ? image->tileKeys[position] : key;
                const auto span = image->spans[asset];
                pool.start([this, slot, directory, raster, base, span, asset, position]
                {
                    QImage pixels;
                    try
                    {
                        // Hold the temporary directory until every in-flight read has finished.
                        pixels = displayPixels(raster->load(span, asset, position, *base));
                    }
                    catch (const std::exception &)
                    {
                        // Failed reads leave the overview visible and release the worker slot.
                    }
                    QMetaObject::invokeMethod(this, [this, slot, pixels = std::move(pixels)]() mutable
                    {
                        const auto done = std::exchange(*slot, Task{});
                        if (const auto owner = done.owner.lock(); owner && owner->revision == done.revision)
                        {
                            owner->finishTile(done.key, std::move(pixels));
                        }
                        schedule();
                    }, Qt::QueuedConnection);
                });
                break;
            }
        }
    }

    std::weak_ptr<PreviewImage> current;
    std::array<Task, 2> active;
    QThreadPool pool;
};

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
                                                       std::vector<mosaicraft::EditorTileSpan> spans,
                                                       mosaicraft::EditorOverview layers, QImage target,
                                                       std::shared_ptr<mosaicraft::ImageCache> sharedPixels)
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
    image->overview = std::move(overview);
    image->layers = std::move(layers);
    image->target = std::move(target);
    image->tileKeys = std::move(keys);
    image->spans = std::move(spans);
    image->raster = std::move(raster);
    image->sharedBase = bool(sharedPixels);
    image->baseTiles = sharedPixels ? std::move(sharedPixels) : std::make_shared<mosaicraft::ImageCache>(0);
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

    auto image = std::make_shared<PreviewImage>();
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
    const auto baseBytes = baseTiles && !sharedBase ? baseTiles->cachedBytes() : 0;
    return tiles.totalCost() + mosaicTiles.totalCost() + qsizetype((baseBytes + 1023) / 1024);
}

uint64_t PreviewImage::fixedBytes() const
{
    if (!layers.mosaic)
    {
        return 0;
    }
    // The full-resolution reference is shared with the document and counted there.
    const auto bytes = [](const mosaicraft::EditorPixels &pixels)
    {
        return pixels ? uint64_t(pixels->total()) * pixels->elemSize() : 0;
    };
    return bytes(layers.mosaic) + bytes(layers.target) + bytes(layers.valid) +
        uint64_t(overview.width()) * overview.height() * 4 +
        uint64_t(interactiveOverview.width()) * interactiveOverview.height() * 4;
}

void PreviewImage::collectMaterials(std::vector<mosaicraft::ImageCache::Material> &used) const
{
    if (!isMosaic())
    {
        return;
    }
    std::vector<bool> seen(spans.size());
    for (const auto asset : tileKeys)
    {
        if (asset && !seen[asset])
        {
            seen[asset] = true;
            used.push_back({raster->cacheKey(spans[asset], asset), tileSize.width(), tileSize.height()});
        }
    }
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
        const auto baseLimit = !sharedBase && (raster->reference || layers.mosaic) ? limit / 4 : 0;
        if (limit - baseLimit < mosaicTiles.maxCost())
        {
            releaseViewport(requestedViewport);
        }
        if (!sharedBase)
        {
            baseTiles->setBudget(size_t(baseLimit) * 1024);
        }
        mosaicTiles.setMaxCost(limit - baseLimit);
    }
    else
    {
        tiles.setMaxCost(limit);
    }
    return limit;
}

bool PreviewImage::replaceTile(int position, quint32 key, mosaicraft::EditorTileSpan span, QPixmap newOverview,
                               mosaicraft::EditorOverview newLayers)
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
        mosaicTiles.remove(quint32(position) + 1);
    }
    else
    {
        tileCount = qMin(tileKeys.size(), spans.size() - 1);
    }
    overview = std::move(newOverview);
    layers = std::move(newLayers);
    releaseViewport(requestedViewport);
    return true;
}

bool PreviewImage::applyOverlay(std::shared_ptr<const mosaicraft::EditorTileRaster> rendering, QPixmap newOverview,
                                mosaicraft::EditorOverview newLayers)
{
    if (!raster || rendering->width != raster->width || rendering->height != raster->height || newOverview.isNull())
    {
        return false;
    }
    raster = std::move(rendering);
    overview = std::move(newOverview);
    layers = std::move(newLayers);
    tileCount = raster->reference ? tileKeys.size() : spans.size() - 1;
    mosaicTiles.clear();
    releaseViewport(requestedViewport);
    setInteractiveOverlay({});
    Q_EMIT tileReady(QRectF(QPointF(), QSizeF(dimensions)));
    return true;
}

void PreviewImage::setInteractiveOverlay(std::optional<double> strength)
{
    if (!layers.mosaic || interactiveOverlay == strength)
    {
        return;
    }
    interactiveOverlay = strength;
    interactiveOverview = {};
    if (!strength && !order.isEmpty())
    {
        PreviewTileLoader::instance().request(shared_from_this());
    }
    Q_EMIT tileReady(QRectF(QPointF(), QSizeF(dimensions)));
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

void PreviewImage::releaseViewport(const void *viewport)
{
    if (requestedViewport == viewport)
    {
        ++revision;
        requestedViewport = nullptr;
        requestedRect = {};
        allRequested = true;
        wanted.clear();
        order.clear();
        attempted.clear();
        completedTiles.clear();
        completedRegion = {};
        visibleTiles.clear();
    }
}

bool PreviewImage::detailPending() const
{
    return !allRequested || !wanted.isEmpty();
}

void PreviewImage::requestTiles(QRectF visible, const void *viewport)
{
    if (visible != requestedRect || viewport != requestedViewport)
    {
        ++revision;
        requestedRect = visible;
        requestedViewport = viewport;
        wanted.clear();
        order.clear();
        attempted.clear();
        completedTiles.clear();
        completedRegion = {};
        allRequested = false;
    }
    if (allRequested || !wanted.isEmpty())
    {
        return;
    }
    const auto tileKiB = qMax<qsizetype>(1, (quint64(tileSize.width()) * tileSize.height() * 3 + 1023) / 1024);
    const auto batchSize = std::clamp<qsizetype>(qMax(mosaicTiles.maxCost(), visibleTiles.maxCost()) / tileKiB, 1, 64);
    const int firstColumn = int(std::floor(visible.left() / tileSize.width()));
    const int lastColumn = int(std::ceil(visible.right() / tileSize.width()));
    const int firstRow = int(std::floor(visible.top() / tileSize.height()));
    const int lastRow = int(std::ceil(visible.bottom() / tileSize.height()));
    allRequested = true;
    // Walk outward from the center so a bounded batch starts with nearby cells.
    const auto centered = [](int first, int last, int index)
    {
        return first + (last - first) / 2 + (index % 2 ? -(index + 1) / 2 : index / 2);
    };
    for (int y = 0; y < lastRow - firstRow; ++y)
    {
        const auto row = centered(firstRow, lastRow, y);
        for (int x = 0; x < lastColumn - firstColumn; ++x)
        {
            const auto column = centered(firstColumn, lastColumn, x);
            const auto key = tileKey(column, row);
            if (!key || attempted.contains(key) || mosaicTiles.contains(key) || visibleTiles.contains(key))
            {
                continue;
            }
            const QRectF cell(QPointF(qreal(column) * tileSize.width(), qreal(row) * tileSize.height()), QSizeF(tileSize));
            auto entry = wanted.find(key);
            if (entry != wanted.end())
            {
                *entry = entry->united(cell);
            }
            else if (order.size() < batchSize)
            {
                order.append(key);
                wanted.insert(key, cell);
            }
            else
            {
                allRequested = false;
            }
        }
    }
    if (!order.isEmpty())
    {
        const auto center = visible.center();
        const auto distance = [&](quint32 key)
        {
            const auto delta = wanted.value(key).center() - center;
            return QPointF::dotProduct(delta, delta);
        };
        std::stable_sort(order.begin(), order.end(), [&](quint32 a, quint32 b) { return distance(a) < distance(b); });
        PreviewTileLoader::instance().request(shared_from_this());
    }
}

void PreviewImage::finishTile(quint32 key, QImage image)
{
    const auto region = wanted.take(key);
    if (region.isEmpty())
    {
        return;
    }
    order.removeOne(key);
    attempted.insert(key);
    completedTiles.insert(key, std::move(image));
    completedRegion = completedRegion.united(region);
    if (!wanted.isEmpty())
    {
        return;
    }
    // Publish complete batches together so the canvas does not repaint after each decode.
    for (auto tile = completedTiles.begin(); tile != completedTiles.end(); ++tile)
    {
        if (tile->isNull())
        {
            continue;
        }
        const auto cost = (tile->sizeInBytes() + 1023) / 1024;
        if (cost <= mosaicTiles.maxCost())
        {
            mosaicTiles.insert(tile.key(), new QImage(std::move(*tile)), cost);
        }
        else if (cost <= visibleTiles.maxCost())
        {
            visibleTiles.insert(tile.key(), new QImage(std::move(*tile)), cost);
        }
    }
    completedTiles.clear();
    const auto ready = std::exchange(completedRegion, QRectF{});
    if (!allRequested)
    {
        requestTiles(requestedRect, requestedViewport);
    }
    Q_EMIT tileReady(ready);
}

void PreviewImage::paint(QPainter *painter, QRectF visible, qreal density, const void *viewport, QRectF demand)
{
    const QRectF bounds{QPointF(), QSizeF(dimensions)};
    visible = visible.intersected(bounds);
    if (visible.isEmpty() || density <= 0) return;
    const bool mosaic = isMosaic();
    if (interactiveOverlay && interactiveOverview.isNull())
    {
        interactiveOverview = QPixmap::fromImage(displayPixels(layers.blend(*interactiveOverlay)));
    }
    const auto &fallback = interactiveOverlay ? interactiveOverview : overview;
    if (mosaic && density < qMin(qreal(overview.width()) / dimensions.width(),
                                  qreal(overview.height()) / dimensions.height()))
    {
        releaseViewport(viewport);
        painter->drawPixmap(bounds, fallback, QRectF(fallback.rect()));
        return;
    }
    if (mosaic && !interactiveOverlay)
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
                QImage native;
                if (interactiveOverlay && key)
                {
                    const auto asset = tileKeys[size_t(row) * grid.width() + column];
                    if (raster->reference || !tile)
                    {
                        native = displayPixels(baseTiles->findShared(raster->cacheKey(spans[asset], asset),
                                                                    tileSize.width(), tileSize.height()));
                        tile = native.isNull() ? nullptr : &native;
                    }
                }
                if (tile)
                {
                    painter->drawImage(cell, *tile, QRectF(tile->rect()));
                    if (interactiveOverlay && *interactiveOverlay > 0 && !target.isNull())
                    {
                        const auto sx = qreal(target.width()) / dimensions.width();
                        const auto sy = qreal(target.height()) / dimensions.height();
                        painter->save();
                        painter->setOpacity(*interactiveOverlay);
                        painter->drawImage(cell, target, QRectF(cell.x() * sx, cell.y() * sy, cell.width() * sx, cell.height() * sy));
                        painter->restore();
                    }
                }
                else if (key)
                {
                    const qreal sx = qreal(overview.width()) / dimensions.width();
                    const qreal sy = qreal(overview.height()) / dimensions.height();
                    painter->drawPixmap(cell, fallback, QRectF(cell.x() * sx, cell.y() * sy, cell.width() * sx, cell.height() * sy));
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
