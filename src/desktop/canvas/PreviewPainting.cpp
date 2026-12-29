#include "PreviewImage.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/image/ImageCache.h"
#include "PreviewTileKeys.h"

#include <QColor>
#include <QImage>
#include <QPainter>
#include <QPointF>
#include <QRectF>
#include <QSizeF>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <utility>

using preview_tiles::tileSide;
using preview_tiles::levelOf;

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
    if (!source && !raster)
    {
        painter->drawPixmap(bounds, overview, QRectF(overview.rect()));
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
            else if (key)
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
