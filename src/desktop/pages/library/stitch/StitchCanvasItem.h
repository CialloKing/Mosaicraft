#pragma once

#include "core/library/LibraryStitch.h"

#include <QGraphicsItem>
#include <QImage>
#include <QPainter>

class StitchCanvasItem final : public QGraphicsItem
{
public:
    StitchCanvasItem(int width, int height) : m_bounds(0, 0, width, height) {}

    QRectF boundingRect() const override { return m_bounds; }

    void paint(QPainter *painter, const QStyleOptionGraphicsItem *, QWidget *) override
    {
        painter->setRenderHint(QPainter::SmoothPixmapTransform);
        painter->fillRect(m_bounds, QColor(mosaicraft::kLibraryStitchBackground,
                                           mosaicraft::kLibraryStitchBackground,
                                           mosaicraft::kLibraryStitchBackground));
        if (!overview.isNull())
        {
            painter->drawImage(m_bounds, overview);
        }
        if (!detail.isNull())
        {
            painter->drawImage(detailBounds, detail);
        }
    }

    QImage overview;
    QImage detail;
    QRectF detailBounds;

private:
    QRectF m_bounds;
};
