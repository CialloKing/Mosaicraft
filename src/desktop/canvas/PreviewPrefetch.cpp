#include "PreviewImage.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/image/ImageCache.h"
#include "PreviewTileKeys.h"

#include <QImage>
#include <QPoint>
#include <QPointF>
#include <QRect>
#include <QRectF>
#include <QSizeF>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include <numeric>
#include <utility>

using preview_tiles::tileJob;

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
