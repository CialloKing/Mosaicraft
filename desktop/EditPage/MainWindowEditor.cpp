#include "CanvasImageItem.h"
#include "Dialogs.h"
#include "DimensionEdit.h"
#include "MainWindow.h"
#include "PreviewImage.h"
#include "core/DesktopPreviewMemory.h"
#include "core/ImageCache.h"
#include "ui_MainWindow.h"

#include <QAbstractButton>
#include <QApplication>
#include <QCache>
#include <QFileInfo>
#include <QGraphicsScene>
#include <QJsonDocument>
#include <QLocale>
#include <QMessageBox>
#include <QMouseEvent>
#include <QImage>
#include "core/UnicodeIO.h"
#include <QRegularExpressionValidator>
#include <QSignalBlocker>
#include <QStyledItemDelegate>
#include <QTemporaryDir>
#include <QTimer>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace
{
const auto previewName = QStringLiteral("preview.png");

enum CandidateRole { ImageId = Qt::UserRole, AssetVersion, CurrentImage, AssetPath };

class CandidateDelegate : public QStyledItemDelegate
{
public:
    explicit CandidateDelegate(QListWidget *list) : QStyledItemDelegate(list), list(list) {}

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        auto cell = option;
        initStyleOption(&cell, index);
        cell.state.setFlag(QStyle::State_Selected, index.data(CurrentImage).toBool());
        const auto path = index.data(AssetPath).toString();
        const auto key = path + '|' + index.data(AssetVersion).toString();
        auto icon = thumbnails.object(key);
        if (!icon)
        {
            const auto pixmap = loadPreviewImage(path, list->iconSize());
            const auto fallback = list->style()->standardIcon(QStyle::SP_FileIcon);
            thumbnails.insert(key, new QIcon(pixmap.isNull() ? fallback : QIcon(pixmap)));
            icon = thumbnails.object(key);
        }
        cell.icon = *icon;
        cell.decorationSize = icon->actualSize(list->iconSize());
        cell.features |= QStyleOptionViewItem::HasDecoration;
        list->style()->drawControl(QStyle::CE_ItemViewItem, &cell, painter, list);
    }

private:
    const QListWidget *list;
    mutable QCache<QString, QIcon> thumbnails{160};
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

void markCurrentCandidate(QListWidget *list, int imageId)
{
    QListWidgetItem *current = nullptr;
    for (int row = 0; row < list->count(); ++row)
    {
        auto item = list->item(row);
        const bool matches = item->data(ImageId).toInt() == imageId;
        item->setData(CurrentImage, matches);
        if (matches) current = item;
    }
    list->setCurrentItem(current);
}

void recordRatio(DimensionEdit *width, DimensionEdit *height, QAbstractButton *lock)
{
    lock->setProperty("aspectRatio", double(width->value()) / height->value());
}

void connectRatio(DimensionEdit *width, DimensionEdit *height, QAbstractButton *lock)
{
    QObject::connect(lock, &QAbstractButton::toggled, lock, [=](bool enabled) {
        if (enabled) recordRatio(width, height, lock);
    });
    const auto link = [lock](DimensionEdit *source, DimensionEdit *other, bool fromWidth) {
        QObject::connect(source, &DimensionEdit::valueChanged, lock, [=](int value) {
            if (!lock->isChecked()) return;
            const auto ratio = lock->property("aspectRatio").toDouble();
            const double scale = fromWidth ? 1 / ratio : ratio;
            const QSignalBlocker blockSource(source);
            const QSignalBlocker blockOther(other);
            const int bounded = qMax(DimensionEdit::minimum, int(qMin(double(value), DimensionEdit::maximum / scale)));
            if (bounded != value) source->setValue(bounded);
            other->setValue(qRound(qMin(double(DimensionEdit::maximum), source->value() * scale)));
        });
    };
    recordRatio(width, height, lock);
    link(width, height, true);
    link(height, width, false);
}
}

void MainWindow::setupEditor()
{
    ui->editorSplitter->setStretchFactor(0, 1);
    ui->editorSplitter->setSizes({1060, 370});
    ui->editorImageView->setScene(canvasScene);
    ui->compareImageView->setScene(compareScene);
    ui->compareSplitter->setStretchFactor(0, 1);
    ui->compareSplitter->setStretchFactor(1, 1);
    for (auto view : {ui->editorImageView, ui->compareImageView})
    {
        view->viewport()->installEventFilter(this);
        view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        view->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        view->setTransformationAnchor(QGraphicsView::NoAnchor);
        view->setResizeAnchor(QGraphicsView::NoAnchor);
        view->setViewportUpdateMode(QGraphicsView::FullViewportUpdate);
        view->viewport()->setCursor(Qt::OpenHandCursor);
    }
    ui->seedEdit->setValidator(new QRegularExpressionValidator(QRegularExpression("[0-9]{0,10}"), ui->seedEdit));
    ui->scoreMode->setItemData(0, QStringLiteral("fast"));
    ui->scoreMode->setItemData(1, QStringLiteral("compatible"));

    connectRatio(ui->targetWidth, ui->targetHeight, ui->targetLock);
    connectRatio(ui->matchWidth, ui->matchHeight, ui->matchLock);
    connectRatio(ui->tileWidth, ui->tileHeight, ui->tileLock);
    fields = {ui->matchWidth, ui->matchHeight, ui->matchLock, ui->targetWidth, ui->targetHeight, ui->targetLock,
              ui->tileWidth, ui->tileHeight, ui->tileLock, ui->candidates, ui->randomTop, ui->lightnessRange,
              ui->scoreMode, ui->seedEdit, ui->labWeight, ui->gridWeight, ui->tinyWeight, ui->edgeWeight,
              ui->neighborWindow, ui->neighborPenalty, ui->reusePenalty, ui->adaptiveWeights};

    connect(ui->projectTabs, &QTabBar::currentChanged, this, &MainWindow::showDocument);
    connect(ui->projectTabs, &QTabBar::tabCloseRequested, this, &MainWindow::closeDocument);
    connect(ui->newTabButton, &QToolButton::clicked, this, &MainWindow::newDocument);
    connect(ui->generatePreviewButton, &QPushButton::clicked, this, &MainWindow::generatePreview);
    connect(ui->targetModeButton, &QToolButton::clicked, this, [this] { setViewMode(ViewMode::Target); });
    connect(ui->resultModeButton, &QToolButton::clicked, this, [this] { setViewMode(ViewMode::Result); });
    connect(ui->compareModeButton, &QToolButton::clicked, this, [this] { setViewMode(ViewMode::Compare); });
    connect(ui->inspectorTabs, &QTabWidget::currentChanged, this, [this] {
        if (activeDocument >= 0 && ui->inspectorTabs->currentWidget() == ui->candidatesTab &&
            documents[activeDocument].view == ViewMode::Target && ui->resultModeButton->isEnabled())
        {
            setViewMode(ViewMode::Result);
        }
        updateCanvasSelection();
    });
    connect(ui->candidateList, &QListWidget::itemClicked, this, &MainWindow::replaceTile);
    connect(ui->zoomPicker, &QComboBox::activated, this, [this](int index) {
        if (index == 0)
        {
            fitCanvas();
        }
        else
        {
            setZoom(ui->zoomPicker->itemText(index).chopped(1).toDouble() / 100, false);
        }
    });
    connect(ui->zoomPicker->lineEdit(), &QLineEdit::returnPressed, this, [this] {
        auto value = ui->zoomPicker->currentText().trimmed();
        if (value.endsWith('%')) value.chop(1);
        bool ok = false;
        const auto percent = QLocale().toDouble(value, &ok);
        if (ok && percent > 0) setZoom(percent / 100, false);
        else fitCanvas();
    });
}

void MainWindow::updateEditorAspectRatios()
{
    recordRatio(ui->targetWidth, ui->targetHeight, ui->targetLock);
    recordRatio(ui->matchWidth, ui->matchHeight, ui->matchLock);
    recordRatio(ui->tileWidth, ui->tileHeight, ui->tileLock);
}

bool MainWindow::previewCurrent() const
{
    if (activeDocument < 0)
    {
        return false;
    }
    const auto &document = documents[activeDocument];
    return document.manifest.isEmpty() && document.id == editorOwner && document.previewRequest &&
           matchesPreview(buildMosaicRequest(document, previewName, true), *document.previewRequest);
}

bool MainWindow::matchesPreview(const mosaicraft::MosaicRequest &request,
                                const mosaicraft::MosaicRequest &previous) const
{
    const auto &a = request.config;
    const auto &b = previous.config;
    return request.inputPath == previous.inputPath && request.dbPath == previous.dbPath && a.seed == b.seed &&
           a.nativeTileW == b.nativeTileW && a.nativeTileH == b.nativeTileH && a.overlayStrength == b.overlayStrength &&
           a.threads == b.threads && mosaicraft::MosaicEngine::matchingKey(a) == mosaicraft::MosaicEngine::matchingKey(b);
}

bool MainWindow::canRefreshRendering() const
{
    if (activeDocument < 0 || (busy() && !automaticPreview))
    {
        return false;
    }
    const auto &document = documents[activeDocument];
    if (!document.preview || !document.previewRequest || document.id != editorOwner || !document.manifest.isEmpty())
    {
        return false;
    }
    auto request = buildMosaicRequest(document, previewName, true);
    const auto &previous = *document.previewRequest;
    request.config.nativeTileW = previous.config.nativeTileW;
    request.config.nativeTileH = previous.config.nativeTileH;
    request.config.overlayStrength = previous.config.overlayStrength;
    return matchesPreview(request, previous);
}

bool MainWindow::canRefreshMatching() const
{
    if (activeDocument < 0)
    {
        return false;
    }
    const auto &document = documents[activeDocument];
    if (!document.preview || !document.previewRequest || !document.manifest.isEmpty() ||
        (!ui->seedEdit->text().isEmpty() && ui->seedEdit->text().toULongLong() > UINT32_MAX))
    {
        return false;
    }
    auto request = buildMosaicRequest(document, previewName, true);
    const auto &previous = *document.previewRequest;
    auto &current = request.config;
    const auto &old = previous.config;
    current.seed = old.seed;
    current.topNRandom = old.topNRandom;
    current.neighborWindow = old.neighborWindow;
    current.neighborPenalty = old.neighborPenalty;
    current.labWeight = old.labWeight;
    current.gridWeight = old.gridWeight;
    current.tinyWeight = old.tinyWeight;
    current.edgeWeight = old.edgeWeight;
    current.lbpWeight = old.lbpWeight;
    current.nativeTileW = old.nativeTileW;
    current.nativeTileH = old.nativeTileH;
    current.overlayStrength = old.overlayStrength;
    return matchesPreview(request, previous);
}

void MainWindow::queueMatchingPreview(const QObject *field)
{
    const bool rematch = field == ui->seedEdit || field == ui->randomTop || field == ui->neighborWindow ||
        field == ui->neighborPenalty || field == ui->labWeight || field == ui->gridWeight ||
        field == ui->tinyWeight || field == ui->edgeWeight;
    const bool rendering = field == ui->targetBlend || field == ui->tileWidth || field == ui->tileHeight;
    if (rendering)
    {
        if (automaticPreview && canRefreshMatching() && !canRefreshRendering())
        {
            queuedRematch = true;
        }
        return;
    }
    if (automaticPreview)
    {
        tasks.cancel(editorTask);
    }
    if (rematch && canRefreshMatching())
    {
        queuedRematch = true;
        queuedPreview = true;
        renderCommit->start(field == ui->seedEdit || field == ui->randomTop ? 180 : 350);
    }
    else
    {
        renderCommit->stop();
        queuedPreview = false;
        queuedRematch = false;
    }
}

void MainWindow::updateEditorControls()
{
    const auto document = activeDocument < 0 ? nullptr : &documents[activeDocument];
    const bool open = document && QFileInfo(document->target).isFile();
    const bool available = !busy();
    const bool hasResult = open && (document->preview || !document->resultImage.isEmpty());
    const bool portable = document && !document->manifest.isEmpty();
    const bool canReplace = open && !portable && previewCurrent();
    ui->actionNew->setEnabled(available);
    ui->actionOpen->setEnabled(available);
    ui->actionSave->setEnabled(available && document);
    ui->actionSaveAs->setEnabled(available && document);
    ui->actionExport->setEnabled(open && available);
    ui->newTabButton->setEnabled(available);
    ui->projectTabs->setEnabled(available);
    ui->canvasViews->setEnabled(open);
    ui->canvasFooter->setEnabled(open);
    ui->targetModeButton->setEnabled(open);
    ui->resultModeButton->setEnabled(hasResult);
    ui->compareModeButton->setEnabled(hasResult);
    ui->inspectorTabs->setEnabled(open);
    ui->generatePreviewButton->setEnabled(open && available);
    ui->generatePreviewButton->setText(editorOperation == "preview" || job.type == Job::PortablePreview
                                          ? tr("正在生成预览图…") : tr("生成预览图"));
    ui->parameterContent->setEnabled(open && (available || automaticPreview));
    ui->matchingCard->setEnabled(!portable);
    ui->targetBlendSlider->setEnabled(!portable);
    ui->advancedMatchingCard->setEnabled(!portable);
    for (QWidget *widget : QList<QWidget *>{ui->targetSizeLabel, ui->targetWidth, ui->targetHeight, ui->targetLock,
                                          ui->matchSizeLabel, ui->matchWidth, ui->matchHeight, ui->matchLock})
    {
        widget->setEnabled(!portable);
    }
    const bool manual = !ui->adaptiveWeights->isChecked();
    for (QWidget *widget : QList<QWidget *>{ui->labWeight, ui->gridWeight, ui->tinyWeight, ui->edgeWeight,
                                          ui->neighborWindow, ui->neighborPenalty, ui->reusePenalty,
                                          ui->labLabel, ui->gridLabel, ui->tinyLabel, ui->edgeLabel,
                                          ui->neighborWindowLabel, ui->neighborPenaltyLabel, ui->reusePenaltyLabel})
    {
        widget->setEnabled(manual);
    }
    ui->candidateList->setEnabled(canReplace && available);
    if (portable)
    {
        ui->candidateHint->setText(tr("便携工程使用已固定的素材排列。"));
    }
    else if (!canReplace)
    {
        ui->candidateHint->setText(tr("生成预览图后，点击成品中的子图查看并更换候选素材。"));
    }
    else
    {
        ui->candidateHint->setText(tr("点击成品中的子图，再选择要使用的候选素材。"));
    }
    const int tile = canReplace ? document->selectedTile : -1;
    ui->candidateTitle->setText(tile < 0 ? tr("当前选格")
        : tr("第 %1 行 · 第 %2 列").arg(tile / document->previewGrid.width() + 1)
                                  .arg(tile % document->previewGrid.width() + 1));
}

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
    const auto previousArea = ui->canvasViews->currentIndex() == 1 ? canvasScene->sceneRect() : QRectF();
    canvasScene->clear();
    compareScene->clear();
    canvasSelection = nullptr;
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
            if (!preview) output = loadPreviewImage(document->resultImage, {});
        }
        if (mode == ViewMode::Target || comparing)
        {
            if (comparing && !document->reference.isNull())
            {
                left = std::make_unique<CanvasImageItem>(document->reference);
            }
            else
            {
                const auto target = loadPreviewImage(document->target, {4096, 4096});
                if (!target.isNull())
                {
                    left = std::make_unique<CanvasImageItem>(target);
                }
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
    const auto resultItem = [&] { return preview ? new CanvasImageItem(preview) : new CanvasImageItem(output); };
    addImage(canvasScene, mode == ViewMode::Result ? resultItem() : left.release(), area);
    const bool atomicViewport = preview && preview->isMosaic();
    ui->editorImageView->setViewportUpdateMode(atomicViewport && !comparing ? QGraphicsView::FullViewportUpdate
                                                                            : QGraphicsView::MinimalViewportUpdate);
    ui->compareImageView->setViewportUpdateMode(atomicViewport ? QGraphicsView::FullViewportUpdate
                                                                : QGraphicsView::MinimalViewportUpdate);
    if (comparing)
    {
        auto *result = resultItem();
        addImage(compareScene, result, area);
        if (atomicViewport)
        {
            connect(preview.get(), &PreviewImage::frameChanged, result, [this, result](const void *viewport)
            {
                if (viewport == result && !result->detailPending())
                {
                    placeCanvasView(ui->editorImageView);
                }
            });
        }
        if (changing)
        {
            const auto half = ui->compareSplitter->width() / 2;
            ui->compareSplitter->setSizes({half, half});
        }
    }
    updateCanvasSelection();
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
    const auto preview = activeDocument >= 0 ? documents[activeDocument].preview : nullptr;
    const bool comparingMosaic = !ui->compareImageView->isHidden() && preview && preview->isMosaic();
    if (!ui->compareImageView->isHidden())
    {
        placeCanvasView(ui->compareImageView);
        if (comparingMosaic)
        {
            ui->compareImageView->viewport()->update();
        }
    }
    if (!comparingMosaic)
    {
        placeCanvasView(ui->editorImageView);
    }
}

void MainWindow::placeCanvasView(QGraphicsView *view)
{
    const auto area = canvasScene->sceneRect();
    const auto halfWidth = view->viewport()->width() / (2 * zoom);
    const auto halfHeight = view->viewport()->height() / (2 * zoom);
    view->setSceneRect(area.adjusted(-halfWidth, -halfHeight, halfWidth, halfHeight));
    view->setTransform(QTransform::fromScale(zoom, zoom));
    view->centerOn(canvasCenter);
    for (auto *item : view->scene()->items())
    {
        if (auto *canvas = dynamic_cast<CanvasImageItem *>(item))
        {
            canvas->viewportMoved(*view);
        }
    }
}

void MainWindow::updateCanvasSelection()
{
    if (canvasSelection)
    {
        delete std::exchange(canvasSelection, nullptr);
    }
    if (activeDocument < 0 || ui->inspectorTabs->currentWidget() != ui->candidatesTab || !previewCurrent())
    {
        return;
    }
    const auto &document = documents[activeDocument];
    if (document.view == ViewMode::Target || document.selectedTile < 0)
    {
        return;
    }
    const auto grid = document.previewGrid;
    const auto area = canvasScene->sceneRect();
    const auto w = area.width() / grid.width();
    const auto h = area.height() / grid.height();
    const int column = document.selectedTile % grid.width();
    const int row = document.selectedTile / grid.width();
    QPen pen(QColor("#e3e3e3"), 2);
    pen.setCosmetic(true);
    auto *scene = document.view == ViewMode::Compare ? compareScene : canvasScene;
    canvasSelection = scene->addRect(QRectF(QPointF(std::ceil(column * w), std::ceil(row * h)),
        QPointF(std::ceil((column + 1) * w), std::ceil((row + 1) * h))), pen);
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

void MainWindow::selectTile(QGraphicsView *view, const QPoint &point)
{
    if (busy() || !previewCurrent() || ui->inspectorTabs->currentWidget() != ui->candidatesTab) return;
    auto &document = documents[activeDocument];
    if (document.view == ViewMode::Target || (document.view == ViewMode::Compare && view != ui->compareImageView)) return;
    const auto pixel = view->mapToScene(point);
    if (!document.preview)
    {
        return;
    }
    for (auto *item : view->scene()->items(pixel))
    {
        const auto *canvas = dynamic_cast<const CanvasImageItem *>(item);
        if (canvas && canvas->detailPending())
        {
            return;
        }
    }
    const auto size = document.preview->size();
    if (pixel.x() < 0 || pixel.y() < 0 || pixel.x() >= size.width() || pixel.y() >= size.height()) return;
    const auto grid = document.previewGrid;
    const int column = int(qint64(pixel.x()) * grid.width() / size.width());
    const int row = int(qint64(pixel.y()) * grid.height() / size.height());
    document.selectedTile = row * grid.width() + column;
    ui->candidateList->clear();
    updateCanvasSelection();
    startEditorTask("candidates", [position = size_t(document.selectedTile)](auto &session, auto &runtime)
    {
        return session.candidates(position, runtime);
    });
}

void MainWindow::replaceTile(QListWidgetItem *item)
{
    if (busy() || !previewCurrent()) return;
    const auto &document = documents[activeDocument];
    const auto id = item->data(ImageId).toInt();
    markCurrentCandidate(ui->candidateList, currentCandidate);
    const auto version = item->data(AssetVersion).toString();
    if (document.selectedTile < 0 || id == currentCandidate || version.isEmpty()) return;
    const mosaicraft::EditorEdit edit{size_t(document.selectedTile), id, version.toStdString()};
    startEditorTask("replace", [edit](auto &session, auto &runtime)
    {
        return session.replace(edit, runtime);
    }, {}, edit);
}

void MainWindow::generatePreview()
{
    startPreview(false);
}

void MainWindow::startPreview(bool automatic)
{
    if (busy() || activeDocument < 0) return;
    renderCommit->stop();
    queuedPreview = false;
    queuedRematch = false;
    auto &document = documents[activeDocument];
    if (!QFileInfo(document.target).isFile() || !ensureDocumentLibrary(document))
    {
        return;
    }
    const auto seed = ui->seedEdit->text();
    if (document.manifest.isEmpty() && !seed.isEmpty() && seed.toULongLong() > 4294967295ULL)
    {
        QMessageBox::warning(this, windowTitle(), tr("随机种子需在 0 到 4294967295 之间。"));
        return;
    }
    if (!previewFiles) previewFiles = std::make_unique<QTemporaryDir>();
    if (previewFiles->isValid())
    {
        pendingPreview = std::make_shared<QTemporaryDir>(previewFiles->filePath("preview-XXXXXX"));
    }
    if (!pendingPreview || !pendingPreview->isValid())
    {
        pendingPreview.reset();
        QMessageBox::warning(this, windowTitle(), tr("无法创建预览文件目录。"));
        return;
    }
    if (!document.manifest.isEmpty())
    {
        const auto path = pendingPreview->filePath("pyramid");
        runJob(Job::PortablePreview, path);
        if (!busy()) pendingPreview.reset();
        return;
    }
    mosaicraft::EditorPreviewRequest input;
    input.mosaic = buildMosaicRequest(document, previewName, true);
    input.snapshot = mosaicraft::u8path(pendingPreview->path().toStdString());
    input.snapshotOwner = pendingPreview;
    input.pixels = sharedPreviewPixels;
    input.layout = document.layout.toStdString();
    input.document = document.id;
    for (const auto value : document.edits)
    {
        const auto edit = value.toObject();
        input.edits.push_back({size_t(edit["position"].toInteger(-1)), edit["imageId"].toInt(-1),
                               edit["version"].toString().toStdString()});
    }
    const auto request = input.mosaic;
    const int memoryPercent = previewMemoryPercent(settings);
    automaticPreview = automatic;
    automaticDocument = automatic ? document.id : -1;
    refreshPreviewMemory();
    startEditorTask("preview", [input = std::move(input), memoryPercent](auto &session, auto &runtime) mutable
    {
        return session.preview(std::move(input), runtime, memoryPercent);
    }, request);
}

bool MainWindow::finishPortablePreview(const JobState &completed, bool ok, QString &message)
{
    auto files = std::exchange(pendingPreview, {});
    auto preview = ok ? PreviewImage::openPyramid(std::move(files)) : nullptr;
    if (!preview)
    {
        if (ok) message = tr("无法读取生成的预览图。");
        return false;
    }

    auto &document = documents[completed.documentIndex];
    document.preview = std::move(preview);
    refreshPreviewMemory();
    document.view = ViewMode::Result;
    refreshCanvas();
    refreshExportPreview();
    return true;
}

void MainWindow::refreshPreviewMemory()
{
    uint64_t cachedKiB = sharedPreviewPixels ? sharedPreviewPixels->residentBytes() / 1024 : 0, referenceBytes = 0;
    for (const auto &document : std::as_const(documents))
    {
        if (document.preview)
        {
            cachedKiB += document.preview->cachedKiB();
            referenceBytes += document.reference.sizeInBytes();
        }
    }
    const uint64_t allowance = mosaicraft::desktopPixelBudget(mosaicraft::PreviewPixels::Shared,
        previewMemoryPercent(settings), cachedKiB * 1024 + referenceBytes);
    // 已发布的原尺寸参考图要继续可用，先从预算里扣除，再给可重读的贴图分配空间。
    qsizetype budget = (allowance - std::min(allowance, referenceBytes)) / 1024;
    if (job.type == Job::Export || editorOperation == QStringLiteral("export"))
    {
        // 输出工作区不包含在预览预算内，导出前先主动让出大部分贴图。
        budget = qMin<qsizetype>(budget, 64 * 1024);
    }
    distributePreviewMemory(budget);
    for (const auto &document : std::as_const(documents))
    {
        if (document.preview)
        {
            document.preview->retryViewports();
        }
    }
}

void MainWindow::updatePreviewMaterials()
{
    std::vector<mosaicraft::ImageCache::Material> used, active;
    for (qsizetype index = 0; index < documents.size(); ++index)
    {
        if (documents[index].preview)
        {
            documents[index].preview->collectMaterials(index == activeDocument ? active : used);
        }
    }
    used.insert(used.end(), active.begin(), active.end());
    sharedPreviewPixels->keepMaterials(used, active);
}

void MainWindow::distributePreviewMemory(qsizetype budget)
{
    const auto active = activeDocument >= 0 ? documents[activeDocument].preview.get() : nullptr;
    const auto sharedBudget = activeDocument >= 0 && sharedPreviewPixels ? budget : 0;
    const auto inactive = std::count_if(documents.cbegin(), documents.cend(), [active](const Document &document)
    {
        return document.preview && document.preview.get() != active;
    });
    // 后台项目只保留已有热块，不给每个标签页都分配一份可增长的额度。
    const auto idleShare = inactive ? budget / 4 / inactive : 0;
    auto remaining = budget;
    qsizetype retained = 0;
    for (const auto &document : std::as_const(documents))
    {
        if (document.preview && document.preview.get() != active)
        {
            remaining -= document.preview->setCacheLimitKiB(qMin(idleShare, document.preview->cachedKiB()));
            retained += document.preview->cachedKiB();
        }
    }
    if (active)
    {
        remaining -= active->setCacheLimitKiB(remaining);
        retained += active->cachedKiB();
    }
    if (sharedPreviewPixels)
    {
        sharedPreviewPixels->setBudget(size_t(qMin(remaining, sharedBudget)) * 1024);
        retained += sharedPreviewPixels->cachedBytes() / 1024;
    }
    ui->canvasInfo->setToolTip(tr("所有工程的贴图缓存：%1 MiB / 自动预算 %2 MiB")
        .arg(QLocale().toString(retained / 1024.0, 'f', 1))
        .arg(QLocale().toString(budget / 1024.0, 'f', 1)));
}

void MainWindow::setupPreviewSession()
{
    sharedPreviewPixels = std::make_shared<mosaicraft::ImageCache>(0);
    renderCommit = new QTimer(this);
    renderCommit->setSingleShot(true);
    connect(renderCommit, &QTimer::timeout, this, [this]
    {
        if (busy() || ui->targetBlendSlider->isSliderDown())
        {
            return;
        }
        const auto refresh = queuedRematch ? canRefreshMatching() : canRefreshRendering();
        const bool requested = std::exchange(queuedPreview, false);
        queuedRematch = false;
        if (requested && refresh && !previewCurrent())
        {
            startPreview(true);
        }
    });
    connect(ui->targetBlendSlider, &QSlider::valueChanged, this, [this](int value)
    {
        ui->targetBlend->setValue(value / 100.0);
    });
    connect(ui->targetBlendSlider, &QSlider::sliderPressed, renderCommit, &QTimer::stop);
    connect(ui->targetBlendSlider, &QSlider::sliderReleased, this, [this]
    {
        if (canRefreshRendering() || (queuedRematch && canRefreshMatching()))
        {
            queuedPreview = true;
            renderCommit->start(0);
        }
    });
    connect(ui->targetBlend, &QDoubleSpinBox::valueChanged, this, [this](double strength)
    {
        const QSignalBlocker block(ui->targetBlendSlider);
        ui->targetBlendSlider->setValue(qRound(strength * 100));
        if (canRefreshRendering() || (queuedRematch && canRefreshMatching()))
        {
            auto &document = documents[activeDocument];
            document.preview->setInteractiveOverlay(strength == document.previewRequest->config.overlayStrength
                ? std::nullopt : std::optional<double>{strength});
            if (!ui->targetBlendSlider->isSliderDown())
            {
                queuedPreview = true;
                renderCommit->start(180);
            }
        }
    });
    for (auto *dimension : {ui->tileWidth, ui->tileHeight})
    {
        connect(dimension, &QLineEdit::editingFinished, this, [this]
        {
            if (canRefreshRendering() || (queuedRematch && canRefreshMatching()))
            {
                queuedPreview = true;
                renderCommit->start(0);
            }
        });
    }
    // 即使用户停在当前视图，也要能因其他应用占用内存而回收缓存；不在 paint() 中查询系统。
    auto memoryTimer = new QTimer(this);
    connect(memoryTimer, &QTimer::timeout, this, &MainWindow::refreshPreviewMemory);
    memoryTimer->start(1000);
    ui->candidateList->setLayoutMode(QListView::Batched);
    ui->candidateList->setItemDelegate(new CandidateDelegate(ui->candidateList));
    connect(ui->candidateList, &QListWidget::itemActivated, this, &MainWindow::replaceTile);
}

void MainWindow::startEditorTask(const QString &operation, DesktopTasks::Work work,
                                std::optional<mosaicraft::MosaicRequest> request,
                                std::optional<mosaicraft::EditorEdit> edit)
{
    editorOperation = operation;
    if (operation == "export")
    {
        refreshPreviewMemory();
    }
    QString message = tr("正在更新预览图…");
    if (operation == "preview")
    {
        message = tr("正在生成预览图…");
    }
    else if (operation == "candidates")
    {
        message = tr("正在加载候选素材…");
    }
    else if (operation == "export")
    {
        message = tr("正在导出作品…");
    }
    if (!automaticPreview)
    {
        setTaskMessage(message);
    }
    updateEditorControls();
    updateOutputControls();
    auto done = [this, request = std::move(request), edit = std::move(edit)]
        (quint64 id, DesktopTaskResult result) mutable
    {
        finishEditorTask(id, std::move(result), std::move(request), std::move(edit));
    };
    if (automaticPreview)
    {
        yieldStartupCheck();
        editorTask = tasks.submit(std::move(work), std::move(done));
    }
    else
    {
        editorTask = submitTask(std::move(work), std::move(done));
    }
}

void MainWindow::finishEditorTask(quint64 id, DesktopTaskResult result,
                                  std::optional<mosaicraft::MosaicRequest> request,
                                  std::optional<mosaicraft::EditorEdit> edit)
{
    using namespace mosaicraft;
    if (id != editorTask)
    {
        return;
    }
    editorTask = 0;
    const auto operation = std::exchange(editorOperation, QString{});
    const bool automatic = std::exchange(automaticPreview, false);
    const auto owner = std::exchange(automaticDocument, -1);
    if (closing)
    {
        finishClosing();
        return;
    }
    auto *preview = std::get_if<EditorPreviewResult>(&result);
    const auto *replacement = std::get_if<EditorReplaceResult>(&result);
    const auto *candidates = std::get_if<EditorCandidatesResult>(&result);
    const auto &status = preview ? preview->status : replacement ? replacement->status :
        candidates ? candidates->status : std::get<ServiceResult>(result);
    const auto &diagnostic = status.runtime.diagnostic.code;
    if (automatic && (activeDocument < 0 || documents[activeDocument].id != owner ||
        !matchesPreview(buildMosaicRequest(documents[activeDocument], previewName, true), *request)))
    {
        pendingPreview.reset();
        updatePreviewMaterials();
        if (preview && preview->status.ok)
        {
            // The worker may have completed just before cancellation. Its selection is no longer the visible one.
            editorOwner = -1;
            tasks.resetEditor();
            queuedRematch = queuedPreview;
        }
        updateEditorControls();
        updateOutputControls();
        if (queuedPreview && !renderCommit->isActive())
        {
            renderCommit->start(0);
        }
        return;
    }
    auto &document = documents[activeDocument];
    if (diagnostic == "preview_stale")
    {
        document.previewRequest.reset();
    }
    if (operation == "export")
    {
        if (status.ok && ui->reusePenalty->value() > 0)
        {
            document.previewRequest.reset();
        }
        job = {Job::Export, activeDocument, QString::fromStdString(request->outputPath)};
        jobTask = id;
        finishJob(id, std::move(result));
        return;
    }
    if (!automatic)
    {
        dismissTaskDialog();
    }

    auto message = QString::fromStdString(status.message);
    bool ok = status.ok;
    auto files = operation == "preview" ? std::exchange(pendingPreview, {}) : nullptr;
    bool keepCanvas = false;
    if (ok && preview)
    {
        const QSize grid(preview->columns, preview->rows);
        const QSize tile(preview->tileWidth, preview->tileHeight);
        if (preview->reusedSelection && document.preview)
        {
            // The new rendering shares the same append-only material snapshot.
            files = document.preview->snapshotDirectory();
        }
        auto target = displayPixels(preview->reference);
        if (document.preview && preview->reusedSelection &&
            document.preview->size() == QSize(grid.width() * tile.width(), grid.height() * tile.height()))
        {
            keepCanvas = document.preview->applyOverlay(preview->raster->overlay);
        }
        auto image = keepCanvas ? document.preview : PreviewImage::openMosaic(std::move(files), grid, tile,
            std::move(preview->raster), std::move(preview->cells), std::move(preview->tiles), target, std::move(preview->pixels));
        ok = bool(image);
        if (ok)
        {
            document.preview = std::move(image);
            editorOwner = document.id;
            document.reference = std::move(target);
            refreshPreviewMemory();
            document.previewGrid = grid;
            document.layout = QString::fromStdString(preview->layout);
            if (!preview->reusedSelection)
            {
                document.selectedTile = -1;
                ui->candidateList->clear();
                document.view = ViewMode::Result;
            }
            if (ui->seedEdit->text().isEmpty())
            {
                const QSignalBlocker block(ui->seedEdit);
                ui->seedEdit->setText(QString::number(preview->seed));
                document.options = captureOptions();
                document.dirty = true;
            }
            // Record the effective seed so later edits and exports use this selection.
            request->config.seed = preview->seed;
            document.previewRequest = std::move(request);
            appendLog(tr("预览图已生成"));
            const auto deferred = status.runtime.metrics.find("editorPreviewDeferredMaterials");
            if (deferred != status.runtime.metrics.end() && deferred->second > 0)
            {
                appendLog(tr("%L1 张素材将在浏览时按需解码。").arg(qulonglong(deferred->second)));
            }
        }
        else
        {
            closePreviewSession();
            message = tr("无法读取生成的预览图。");
        }
    }
    else if (ok && replacement)
    {
        ok = document.preview && document.preview->replaceTile(int(edit->position), replacement->tileKey, replacement->tile);
        if (ok)
        {
            keepCanvas = true;
            for (qsizetype index = document.edits.size(); index-- > 0;)
            {
                if (document.edits[index].toObject()["position"].toInteger(-1) == qint64(edit->position))
                {
                    document.edits.removeAt(index);
                }
            }
            document.edits.append(QJsonObject{{"position", qint64(edit->position)}, {"imageId", edit->imageId},
                                               {"version", QString::fromStdString(edit->version)}});
            currentCandidate = replacement->imageId;
            markCurrentCandidate(ui->candidateList, currentCandidate);
            document.dirty = true;
        }
        else
        {
            closePreviewSession();
            message = tr("无法读取生成的预览图。");
        }
    }
    if (ok && (preview || replacement))
    {
        updatePreviewMaterials();
        updateTab();
        if (!keepCanvas)
        {
            refreshCanvas(bool(replacement) || (preview && preview->reusedSelection));
        }
        refreshExportPreview();
    }
    if (ok && candidates)
    {
        for (const auto &candidate : candidates->items)
        {
            const auto path = QString::fromStdString(candidate.path);
            const auto name = QString::fromStdString(candidate.name);
            const auto weight = candidate.weight ? QLocale().toString(*candidate.weight, 'f', 5) : tr("当前素材");
            auto item = new QListWidgetItem(weight, ui->candidateList);
            item->setSizeHint(QSize(92, 88));
            item->setData(ImageId, candidate.imageId);
            item->setData(AssetVersion, QString::fromStdString(candidate.version));
            item->setData(AssetPath, path);
            item->setToolTip(candidate.weight ? tr("%1 · 匹配权重 %2").arg(name, weight) : name);
            if (path.isEmpty())
            {
                item->setFlags(item->flags() & ~Qt::ItemIsEnabled);
            }
        }
        currentCandidate = candidates->imageId;
        markCurrentCandidate(ui->candidateList, currentCandidate);
        if (!ui->candidateList->count())
        {
            const auto hint = tr("该子图没有候选素材。");
            ui->candidateHint->setText(hint);
            appendLog(hint);
        }
    }
    updateEditorControls();
    updateOutputControls();
    if (!ok)
    {
        updatePreviewMaterials();
        if (document.preview)
        {
            document.preview->setInteractiveOverlay({});
        }
        if (diagnostic == "preview_stale")
        {
            refreshCanvas(true);
        }
        appendLog(tr("任务失败") + '\n' + message);
        if (diagnostic == "saved_edits_stale" &&
            QMessageBox::question(this, windowTitle(), tr("目标图、切块或素材库已变更。清除以前的换图记录并重新生成预览？"),
                                  QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes)
        {
            document.edits = {};
            document.layout.clear();
            document.dirty = true;
            updateTab();
            generatePreview();
            if (!busy())
            {
                pendingExport.clear();
            }
            return;
        }
        pendingExport.clear();
        if (!automatic)
        {
            QMessageBox::warning(this, windowTitle(), message);
        }
    }
    else if (preview && !pendingExport.isEmpty())
    {
        runExport(std::exchange(pendingExport, QString{}));
    }
    if (queuedPreview && !renderCommit->isActive())
    {
        renderCommit->start(0);
    }
}

void MainWindow::closePreviewSession()
{
    if (editorOwner >= 0)
    {
        editorOwner = -1;
        tasks.resetEditor();
    }
}
