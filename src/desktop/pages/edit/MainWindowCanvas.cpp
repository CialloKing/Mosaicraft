#include "window/MainWindow.h"
#include "canvas/CanvasImageItem.h"
#include "canvas/PreviewImage.h"
#include "app/DesktopTheme.h"
#include "ui_MainWindow.h"

#include <QApplication>
#include <QColor>
#include <QEvent>
#include <QGraphicsObject>
#include <QGraphicsScene>
#include <QGraphicsView>
#include <QImage>
#include <QLocale>
#include <QMouseEvent>
#include <QObject>
#include <QPainter>
#include <QPen>
#include <QPixmap>
#include <QPointF>
#include <QRectF>
#include <QSet>
#include <QSignalBlocker>
#include <QSize>
#include <QSizeF>
#include <QStringLiteral>
#include <QStyleOptionGraphicsItem>
#include <QTimer>
#include <QTransform>
#include <QWheelEvent>
#include <QWidget>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <memory>
#include <utility>

namespace
{
class PreviewMarkers final : public QGraphicsObject
{
public:
    PreviewMarkers(QRectF area, QSize grid, std::shared_ptr<const std::vector<int>> ids,
                   std::shared_ptr<PreviewImage> preview, QImage heatmap, QSet<int> edits, bool repeat,
                   bool empty, bool missing)
        : area(area), grid(grid), ids(std::move(ids)), preview(std::move(preview)), heatmap(std::move(heatmap)),
          edits(std::move(edits)), repeat(repeat), empty(empty), missing(missing)
    {
        setFlag(ItemUsesExtendedStyleOption);
        setAcceptedMouseButtons(Qt::NoButton);
        if (missing)
        {
            connect(this->preview.get(), &PreviewImage::tileReady, this, [this] { update(); });
        }
    }

    QRectF boundingRect() const override { return area; }

    void paint(QPainter *painter, const QStyleOptionGraphicsItem *option, QWidget *) override
    {
        if (!heatmap.isNull())
        {
            painter->drawImage(area, heatmap);
        }
        if (!repeat && !empty && !missing && edits.isEmpty())
        {
            return;
        }
        const auto visible = option->exposedRect.intersected(area);
        if (visible.isEmpty())
        {
            return;
        }
        const auto w = area.width() / grid.width(), h = area.height() / grid.height();
        const int left = int(visible.left() / w), right = qMin(grid.width() - 1, int(visible.right() / w));
        const int top = int(visible.top() / h), bottom = qMin(grid.height() - 1, int(visible.bottom() / h));
        // 同一个屏幕像素覆盖多个格子时合并取样，避免缩小画布后重绘整个超大网格。
        const auto scale = qMax(0.000001, std::abs(painter->worldTransform().m11()));
        const int stepX = qBound(1, int(qMin<double>(grid.width(), std::ceil(1 / (w * scale)))), grid.width());
        const int stepY = qBound(1, int(qMin<double>(grid.height(), std::ceil(1 / (h * scale)))), grid.height());
        const auto same = [&](int x, int y, int id)
        {
            return x >= 0 && y >= 0 && x < grid.width() && y < grid.height() &&
                   (*ids)[y * grid.width() + x] == id;
        };
        for (qint64 row = top / stepY * stepY; row <= bottom; row += stepY)
        {
            for (qint64 col = left / stepX * stepX; col <= right; col += stepX)
            {
                const auto position = row * grid.width() + col;
                const int id = (*ids)[position];
                const QRectF cell(col * w, row * h, w, h);
                if (empty && id <= 0)
                {
                    painter->fillRect(cell, QColor(237, 97, 105, 165));
                }
                if (missing && id > 0 && preview->unavailableTile(col, row))
                {
                    painter->fillRect(cell, QColor(255, 178, 77, 172));
                }
                if (repeat && id > 0 && (same(col - 1, row, id) || same(col + 1, row, id) ||
                                        same(col, row - 1, id) || same(col, row + 1, id)))
                {
                    painter->fillRect(cell, QColor(208, 111, 237, 118));
                }
            }
        }
        for (const auto position : edits)
        {
            const auto x = position % grid.width() * w, y = position / grid.width() * h;
            painter->fillRect(QRectF(x, y, qMax(w / 3, 1 / scale), qMax(h / 3, 1 / scale)), QColor(66, 226, 169));
        }
    }

private:
    QRectF area;
    QSize grid;
    std::shared_ptr<const std::vector<int>> ids;
    std::shared_ptr<PreviewImage> preview;
    QImage heatmap;
    QSet<int> edits;
    bool repeat, empty, missing;
};

void addImage(QGraphicsScene *scene, CanvasImageItem *item, const QRectF &area)
{
    scene->addItem(item);
    const auto size = item->boundingRect().size();
    item->setTransform(QTransform::fromScale(area.width() / size.width(), area.height() / size.height()));
    scene->setSceneRect(area);
}

qreal fitScale(const QSize &viewport, const QRectF &area)
{
    return qMin(qMax(1, viewport.width() - 16) / area.width(), qMax(1, viewport.height() - 16) / area.height());
}
} // namespace

void MainWindow::setViewMode(ViewMode mode)
{
    if (activeDocument < 0)
    {
        return;
    }
    auto &view = documents[activeDocument].view;
    const bool preserveView = view != ViewMode::Compare && mode != ViewMode::Compare;
    view = mode;
    refreshCanvas(preserveView);
}

void MainWindow::refreshCanvas(bool preserveView)
{
    ui->canvasProgress->clear();
    const auto previousArea = ui->canvasViews->currentIndex() == 1 ? canvasScene->sceneRect() : QRectF();
    canvasScene->clear();
    compareScene->clear();
    const auto document = activeDocument < 0 ? nullptr : &documents[activeDocument];
    const auto mode = document ? document->view : ViewMode::Target;
    const bool comparing = mode == ViewMode::Compare;
    const bool changing = ui->compareImageView->isHidden() == comparing;

    std::unique_ptr<CanvasImageItem> left;
    QPixmap output;
    std::shared_ptr<PreviewImage> preview;
    if (document)
    {
        if (mode != ViewMode::Target)
        {
            preview = document->preview;
            if (!preview)
            {
                output = document->resultThumbnail.isNull() ? loadPreviewImage(document->resultImage, {})
                                                            : document->resultThumbnail;
            }
        }
        if (mode == ViewMode::Target || comparing)
        {
            if (comparing && !document->reference.isNull())
            {
                left = std::make_unique<CanvasImageItem>(document->reference);
            }
            else if (const auto preview = comparing && document->referencePreview
                                              ? document->referencePreview : document->targetPreview)
            {
                left = std::make_unique<CanvasImageItem>(preview);
                auto *timer = new QTimer(left.get());
                timer->setInterval(100);
                connect(timer, &QTimer::timeout, left.get(), [this, image = preview.get(), timer]
                {
                    if (!image->sourceError.isEmpty())
                    {
                        ui->canvasProgress->setText(image->sourceError);
                        timer->stop();
                        return;
                    }
                    if (!image->detailPending() || !image->request)
                    {
                        ui->canvasProgress->clear();
                        timer->stop();
                        return;
                    }
                    const auto &request = *image->request;
                    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - request.start);
                    const bool decoding = request.total && request.done < request.total;
                    const auto total = decoding ? request.total.load() : image->visibleRegions.size();
                    const auto done = decoding ? request.done.load() : image->visibleReady;
                    ui->canvasProgress->setText(tr("加载目标图 · %1% · %2 s")
                        .arg(total ? 100.0 * done / total : 0, 0, 'f', 1).arg(elapsed.count(), 0, 'f', 1));
                });
                connect(preview.get(), &PreviewImage::detailProgressChanged, timer, [timer]
                {
                    if (!timer->isActive())
                    {
                        timer->start();
                    }
                });
                timer->start();
            }
        }
    }
    const auto resultSize = preview ? preview->size() : output.size();
    const bool ready = mode == ViewMode::Result ? !resultSize.isEmpty()
                        : left && (!comparing || !resultSize.isEmpty());
    ui->canvasViews->setCurrentIndex(ready ? 1 : 0);
    ui->compareImageView->setVisible(comparing && ready);
    ui->zoomPicker->setEnabled(ready);
    ui->targetModeButton->setChecked(mode == ViewMode::Target);
    ui->resultModeButton->setChecked(mode == ViewMode::Result);
    ui->compareModeButton->setChecked(comparing);
    if (!ready)
    {
        ui->zoomPicker->setEditText(QStringLiteral("—"));
        ui->canvasInfo->setText(document ? tr("无法预览此图片") : tr("尚未打开图像"));
        return;
    }

    const QRectF area(QPointF{}, mode == ViewMode::Target ? left->boundingRect().size() : QSizeF(resultSize));
    const auto resultItem = [&]()
    {
        if (!preview)
        {
            return new CanvasImageItem(output);
        }
        auto *item = new CanvasImageItem(preview);
        connect(preview.get(), &PreviewImage::detailProgressChanged, item, [this, image = preview.get(), item]()
        {
            if (image->requestedViewport != item || image->requestedRect.isEmpty())
            {
                ui->canvasProgress->clear();
                return;
            }
            const auto total = image->visibleRegions.size();
            const auto ready = image->visibleReady;
            if (!image->walk.pending() && total > ready)
            {
                ui->canvasProgress->setText(tr("高清贴图 · %L1 / %L2 · %3%")
                    .arg(ready).arg(total).arg(static_cast<int>(100.0 * ready / total)));
            }
            else
            {
                ui->canvasProgress->clear();
            }
        });
        return item;
    };
    addImage(canvasScene, mode == ViewMode::Result ? resultItem() : left.release(), area);
    auto resultScene = canvasScene;
    if (comparing)
    {
        addImage(compareScene, resultItem(), area);
        resultScene = compareScene;
        if (changing)
        {
            const auto half = ui->compareSplitter->width() / 2;
            ui->compareSplitter->setSizes({half, half});
        }
    }
    if (mode != ViewMode::Target && preview && document->previewIds && previewCurrent())
    {
        QSet<int> positions;
        if (editLayer->isChecked())
        {
            for (const auto &value : document->edits)
            {
                positions.insert(value.toObject()["position"].toInt());
            }
        }
        auto heatmap = heatmapLayer->isChecked() ? document->heatmap : QImage{};
        if (!heatmap.isNull() || !positions.isEmpty() || repeatLayer->isChecked() ||
            emptyLayer->isChecked() || missingLayer->isChecked())
        {
            resultScene->addItem(new PreviewMarkers(area, document->previewGrid, document->previewIds, preview,
                std::move(heatmap), std::move(positions), repeatLayer->isChecked(), emptyLayer->isChecked(),
                missingLayer->isChecked()));
        }
    }
    if (mode != ViewMode::Target && ui->candidatesTab->isVisibleTo(ui->editPage) &&
        document->selectedTile >= 0 && previewCurrent())
    {
        const auto grid = document->previewGrid;
        const auto w = area.width() / grid.width();
        const auto h = area.height() / grid.height();
        QPen pen(QColor("#e3e3e3"), 2);
        pen.setCosmetic(true);
        const int column = document->selectedTile % grid.width();
        const int row = document->selectedTile / grid.width();
        const auto x = std::ceil(column * w);
        const auto y = std::ceil(row * h);
        resultScene->addRect(QRectF(QPointF(x, y), QPointF(std::ceil((column + 1) * w), std::ceil((row + 1) * h))), pen);
    }
    ui->canvasInfo->setText(comparing ? tr("对比 · 左侧目标 / 右侧成品")
                                      : (mode == ViewMode::Result ? tr("成品图") : tr("目标图")));
    if (!preserveView || fitView || previousArea.isEmpty())
    {
        fitCanvas();
        return;
    }
    if (previousArea == area)
    {
        placeCanvas();
        return;
    }

    // The target and result use different pixel coordinates. Keep the same
    // point in the image and the same magnification relative to fitting it.
    const auto offset = canvasCenter - previousArea.topLeft();
    canvasCenter = area.topLeft() + QPointF(offset.x() / previousArea.width() * area.width(),
                                         offset.y() / previousArea.height() * area.height());
    const auto viewport = ui->editorImageView->viewport()->size();
    setZoom(zoom * (fitScale(viewport, area) / fitScale(viewport, previousArea)), false);
}

void MainWindow::fitCanvas()
{
    const auto area = canvasScene->sceneRect();
    if (ui->canvasViews->currentIndex() != 1 || area.isEmpty()) return;
    auto available = ui->editorImageView->viewport()->size();
    if (!ui->compareImageView->isHidden())
    {
        available = available.boundedTo(ui->compareImageView->viewport()->size());
    }
    canvasCenter = area.center();
    setZoom(fitScale(available, area), true);
}

void MainWindow::setZoom(qreal factor, bool fit)
{
    if (ui->canvasViews->currentIndex() != 1) return;
    fitView = fit;
    zoom = qBound(0.000000001, factor, 16.0);
    const QSignalBlocker block(ui->zoomPicker);
    ui->zoomPicker->setEditText(QLocale().toString(zoom * 100, 'f', 2) + "%");
    placeCanvas();
}

void MainWindow::placeCanvas()
{
    const auto area = canvasScene->sceneRect();
    canvasCenter.setX(qBound(area.left(), canvasCenter.x(), area.right()));
    canvasCenter.setY(qBound(area.top(), canvasCenter.y(), area.bottom()));
    for (auto view : {ui->editorImageView, ui->compareImageView})
    {
        if (view->isHidden()) continue;
        const auto halfWidth = view->viewport()->width() / (2 * zoom);
        const auto halfHeight = view->viewport()->height() / (2 * zoom);
        view->setSceneRect(area.adjusted(-halfWidth, -halfHeight, halfWidth, halfHeight));
        view->setTransform(QTransform::fromScale(zoom, zoom));
        view->centerOn(canvasCenter);
    }
}

bool MainWindow::handleCanvasEvent(QObject *object, QEvent *event)
{
    QGraphicsView *view = nullptr;
    if (object == ui->editorImageView->viewport()) view = ui->editorImageView;
    if (object == ui->compareImageView->viewport()) view = ui->compareImageView;
    if (event->type() == QEvent::Resize)
    {
        if (view)
        {
            QTimer::singleShot(0, this, [this] {
                if (ui->canvasViews->currentIndex() != 1) return;
                if (fitView) fitCanvas();
                else placeCanvas();
            });
        }
    }
    if (!view || ui->canvasViews->currentIndex() != 1 || !view->isEnabled())
    {
        return false;
    }
    switch (event->type())
    {
    case QEvent::Wheel:
    {
        const auto wheel = static_cast<QWheelEvent *>(event);
        const auto factor = std::pow(1.25, wheel->angleDelta().y() / 120.0);
        const auto point = wheel->position().toPoint();
        const auto focus = view->mapToScene(point);
        const auto next = qBound(0.000000001, zoom * factor, 16.0);
        const auto delta = QPointF(point) - QPointF(view->viewport()->rect().center());
        canvasCenter = focus - delta / next;
        setZoom(next, false);
        return true;
    }
    case QEvent::MouseButtonPress:
    {
        const auto mouse = static_cast<QMouseEvent *>(event);
        if (mouse->button() == Qt::LeftButton)
        {
            dragView = view;
            mouseStart = mouse->position().toPoint();
            panStart = canvasCenter;
            view->viewport()->setCursor(Qt::ClosedHandCursor);
            return true;
        }
        break;
    }
    case QEvent::MouseMove:
        if (dragView == view)
        {
            const auto point = static_cast<QMouseEvent *>(event)->position().toPoint();
            if ((point - mouseStart).manhattanLength() >= QApplication::startDragDistance())
            {
                fitView = false;
                canvasCenter = panStart + QPointF(mouseStart - point) / zoom;
                placeCanvas();
            }
            return true;
        }
        break;
    case QEvent::MouseButtonRelease:
        if (dragView == view && static_cast<QMouseEvent *>(event)->button() == Qt::LeftButton)
        {
            const auto point = static_cast<QMouseEvent *>(event)->position().toPoint();
            dragView = nullptr;
            view->viewport()->setCursor(Qt::OpenHandCursor);
            if ((point - mouseStart).manhattanLength() < QApplication::startDragDistance())
            {
                selectTile(view, point);
            }
            return true;
        }
        break;
    default:
        break;
    }
    return false;
}
