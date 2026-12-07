#pragma once

#include <QGraphicsObject>
#include <QImage>
#include <QPixmap>
#include <memory>

class PreviewImage;
class QGraphicsView;

class CanvasImageItem final : public QGraphicsObject
{
public:
    explicit CanvasImageItem(const QPixmap &source, bool smooth = false);
    explicit CanvasImageItem(QImage source, bool smooth = false);
    explicit CanvasImageItem(std::shared_ptr<PreviewImage> source, bool smooth = false);
    ~CanvasImageItem() override;

    QRectF boundingRect() const override;
    bool detailPending() const;
    void releaseViewport();
    void viewportMoved(const QGraphicsView &view);
    void paint(QPainter *painter, const QStyleOptionGraphicsItem *option, QWidget *widget) override;

private:
    QRectF viewportArea(const QGraphicsView &view) const;
    void drawPixelGrid(QPainter *painter, const QRectF &visible) const;

    QImage pixels;
    QImage filtered;
    std::shared_ptr<PreviewImage> preview;
    bool smooth;
};
