#include "PreviewImage.h"
#include "PreviewTileLoader.h"
#include "core/image/ImageCache.h"
#include "PreviewTileKeys.h"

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
#include <utility>

using preview_tiles::PreviewClock;
using preview_tiles::tileSide;
using preview_tiles::coordinateBits;
using preview_tiles::coordinateMask;
using preview_tiles::levelOf;

quint32 PreviewImage::tileKey(int column, int row) const
{
    if (source)
    {
        // 0 保留给图片级总览任务，不随当前网格列数重新编号。
        return (quint32(sourceLevel + 1) << (2 * coordinateBits)) | (quint32(row) << coordinateBits) | quint32(column);
    }
    const auto index = size_t(row) * grid.width() + column;
    if (index >= tileKeys.size()) return 0;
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
