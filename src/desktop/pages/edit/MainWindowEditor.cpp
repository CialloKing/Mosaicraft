#include "canvas/CanvasImageItem.h"
#include "dialogs/Dialogs.h"
#include "DimensionEdit.h"
#include "libraries/LibraryLocation.h"
#include "window/MainWindow.h"
#include "app/DesktopTheme.h"
#include "core/ApiJson.h"
#include "canvas/PreviewImage.h"
#include "core/DesktopPreviewMemory.h"
#include "core/MosaicPlanning.h"
#include "core/NumericParsing.h"
#include "ui_MainWindow.h"

#include <QAbstractButton>
#include <QApplication>
#include <QCache>
#include <QFileInfo>
#include <QGraphicsScene>
#include <QIcon>
#include <QInputDialog>
#include <QJsonDocument>
#include <QLocale>
#include <QMessageBox>
#include <QMenu>
#include <QMouseEvent>
#include <QImage>
#include <QPainter>
#include <QPen>
#include <QStyleOptionGraphicsItem>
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

QIcon aspectLockIcon(bool locked)
{
    QIcon icon;
    const auto &scheme = desktopTheme().scheme();
    const QColor color = locked ? scheme.heading : scheme.muted;
    for (const int scale : {1, 2})
    {
        constexpr int size = 15;
        QPixmap pixmap(size * scale, size * scale);
        pixmap.setDevicePixelRatio(scale);
        pixmap.fill(Qt::transparent);
        QPainter painter(&pixmap);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.scale(size / 24.0, size / 24.0);
        painter.setPen(QPen(color, 2.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.setBrush(Qt::NoBrush);
        painter.save();
        painter.translate(12, 12);
        painter.rotate(-45);
        painter.translate(-12, -12);
        painter.drawRoundedRect(QRectF(2.5, 8.2, 9.8, 7.6), 3.8, 3.8);
        painter.drawRoundedRect(QRectF(11.7, 8.2, 9.8, 7.6), 3.8, 3.8);
        painter.restore();
        if (!locked)
        {
            painter.setPen(QPen(color, 2.0, Qt::SolidLine, Qt::RoundCap));
            painter.drawLine(QPointF(4.5, 4.5), QPointF(19.5, 19.5));
        }
        icon.addPixmap(pixmap);
    }
    return icon;
}

QIcon panelChevronIcon(bool collapse)
{
    QIcon icon;
    const auto render = [&](const QColor &color, QIcon::Mode mode)
    {
        for (const int scale : {1, 2})
        {
            constexpr int size = 12;
            QPixmap pixmap(size * scale, size * scale);
            pixmap.setDevicePixelRatio(scale);
            pixmap.fill(Qt::transparent);
            QPainter painter(&pixmap);
            painter.setRenderHint(QPainter::Antialiasing, true);
            painter.setPen(QPen(color, 1.35, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            const auto drawChevron = [&](qreal x)
            {
                const qreal dx = collapse ? 2.6 : -2.6;
                const QPointF points[] = {{x, 3.2}, {x + dx, 6.0}, {x, 8.8}};
                painter.drawPolyline(points, 3);
            };
            if (collapse)
            {
                drawChevron(2.6);
                drawChevron(6.4);
            }
            else
            {
                drawChevron(9.4);
                drawChevron(5.6);
            }
            icon.addPixmap(pixmap, mode);
        }
    };
    const auto &scheme = desktopTheme().scheme();
    render(scheme.muted, QIcon::Normal);
    render(scheme.heading, QIcon::Active);
    render(scheme.disabled, QIcon::Disabled);
    return icon;
}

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
    auto &theme = desktopTheme();
    theme.bindIcon(ui->targetModeButton, QStringLiteral(":/icons/view-modes/target.png"));
    theme.bindIcon(ui->resultModeButton, QStringLiteral(":/icons/view-modes/result.png"));
    theme.bindIcon(ui->compareModeButton, QStringLiteral(":/icons/view-modes/compare.png"));
    theme.bindIcon(ui->libraryManagementButton, QStringLiteral(":/icons/library.png"));
    theme.bindIcon(ui->normalizeImagesButton, QStringLiteral(":/icons/normalize.png"));
    ui->editorSplitter->setStretchFactor(0, 1);
    ui->editorSplitter->setSizes({1080, 360});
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
        view->viewport()->setCursor(Qt::OpenHandCursor);
    }
    ui->seedEdit->setValidator(new QRegularExpressionValidator(QRegularExpression("[0-9]{0,10}"), ui->seedEdit));
    ui->adaptiveWeights->setToolTip(tr("平滑、边缘和纹理图块自动调整权重，普通图块沿用下方权重。"));
    for (int i = 0; i < ui->scoreMode->count(); ++i)
    {
        ui->scoreMode->setItemData(i, ui->scoreMode->itemText(i));
    }

    connectRatio(ui->targetWidth, ui->targetHeight, ui->targetLock);
    connectRatio(ui->matchWidth, ui->matchHeight, ui->matchLock);
    connectRatio(ui->tileWidth, ui->tileHeight, ui->tileLock);
    for (auto *lock : {ui->targetLock, ui->matchLock, ui->tileLock})
    {
        const auto updateIcon = [lock]
        {
            lock->setIcon(aspectLockIcon(lock->isChecked()));
        };
        theme.bind(lock, updateIcon);
        connect(lock, &QToolButton::toggled, lock, updateIcon);
    }
    connect(ui->documentLibraryCombo, &QComboBox::activated, this, [this](int index)
    {
        const auto id = ui->documentLibraryCombo->itemData(index).toString();
        if (id.isEmpty())
        {
            refreshDocumentLibrarySelector();
            return;
        }
        const auto *entry = libraries.find(id);
        if (!entry || libraryDatabaseAt(entry->root, entry->managed).isEmpty())
        {
            refreshDocumentLibrarySelector();
            return;
        }
        applyDocumentLibrary(*entry);
    });
    connect(ui->chooseLibraryButton, &QToolButton::clicked, this, [this]
    {
        if (busy() || activeDocument < 0 || !documents[activeDocument].manifest.isEmpty())
        {
            return;
        }
        const auto &doc = documents[activeDocument];
        LibraryEntry chosen;
        if (chooseProjectLibrary(chosen, false, doc.libraryId.isEmpty() ? libraries.defaultId() : doc.libraryId))
        {
            applyDocumentLibrary(chosen);
        }
    });
    fields = {ui->matchWidth, ui->matchHeight, ui->matchLock, ui->targetWidth, ui->targetHeight, ui->targetLock,
              ui->tileWidth, ui->tileHeight, ui->tileLock, ui->candidates, ui->randomTop, ui->lightnessRange,
              ui->scoreMode, ui->seedEdit, ui->labWeight, ui->gridWeight, ui->tinyWeight, ui->edgeWeight, ui->lbpWeight,
              ui->neighborWindow, ui->neighborPenalty, ui->reusePenalty, ui->adaptiveWeights};

    connect(ui->projectTabs, &QTabBar::currentChanged, this, &MainWindow::showDocument);
    connect(ui->projectTabs, &QTabBar::tabCloseRequested, this, &MainWindow::closeDocument);
    connect(ui->newTabButton, &QToolButton::clicked, this, &MainWindow::newDocument);
    const auto updateInspectorToggle = [this](bool expanded)
    {
        const auto label = expanded ? tr("收起面板") : tr("展开面板");
        ui->toggleInspectorButton->setIcon(panelChevronIcon(expanded));
        ui->toggleInspectorButton->setToolTip(label);
        ui->toggleInspectorButton->setAccessibleName(label);
    };
    theme.bind(this, [this, updateInspectorToggle]
    {
        updateInspectorToggle(!ui->inspectorTabs->isHidden());
    });
    connect(ui->toggleInspectorButton, &QToolButton::clicked, this, [this, updateInspectorToggle]
    {
        // 只隐藏分栏，让 QSplitter 保留用户拖出的宽度，画布沿用原有的缩放和定位逻辑。
        const bool expand = ui->inspectorTabs->isHidden();
        if (expand)
        {
            ui->inspectorTabs->setVisible(true);
            ui->inspectorPanel->setVisible(true);
            ui->inspectorHeaderLayout->addWidget(ui->toggleInspectorButton);
            ui->toggleInspectorButton->show();
        }
        else
        {
            ui->tabsRow->addWidget(ui->toggleInspectorButton, 0, Qt::AlignVCenter);
            ui->inspectorTabs->setVisible(false);
            ui->inspectorPanel->setVisible(false);
            ui->toggleInspectorButton->show();
        }
        updateInspectorToggle(expand);
        if (ui->inspectorTabs->currentWidget() == ui->candidatesTab && activeDocument >= 0 &&
            documents[activeDocument].selectedTile >= 0)
        {
            refreshCanvas(true);
        }
    });
    connect(ui->generatePreviewButton, &QPushButton::clicked, this, &MainWindow::generatePreview);
    connect(ui->targetScale, &QToolButton::clicked, this, [this]
    {
        const auto source = documents[activeDocument].sourceSize;
        bool accepted = false;
        const auto input = QInputDialog::getText(this, tr("调整目标图尺寸"),
            tr("输入百分比或尺寸，例如 50%、1920xauto 或 autox1080。"),
            QLineEdit::Normal, QStringLiteral("100%"), &accepted);
        if (!accepted)
        {
            return;
        }
        mosaicraft::MosaicEngine::Config config;
        mosaicraft::TargetGeometry geometry;
        std::string error;
        if (!mosaicraft::parseTargetSize(input.trimmed().toStdString(), config.outW, config.outH, config.targetPercentMilli) ||
            !mosaicraft::resolveTargetGeometry(source.width(), source.height(), config, geometry, error))
        {
            QMessageBox::warning(this, windowTitle(), tr("目标图尺寸无效或超出范围。"));
            return;
        }
        // 成对更新尺寸，避免宽高锁在更新期间重算另一边。
        {
            const QSignalBlocker width(ui->targetWidth), height(ui->targetHeight);
            ui->targetWidth->setValue(geometry.width);
            ui->targetHeight->setValue(geometry.height);
        }
        updateEditorAspectRatios();
        formChanged();
    });
    connect(ui->targetModeButton, &QToolButton::clicked, this, [this] { setViewMode(ViewMode::Target); });
    connect(ui->resultModeButton, &QToolButton::clicked, this, [this] { setViewMode(ViewMode::Result); });
    connect(ui->compareModeButton, &QToolButton::clicked, this, [this] { setViewMode(ViewMode::Compare); });
    connect(ui->inspectorTabs, &QTabWidget::currentChanged, this, [this] {
        if (activeDocument >= 0 && ui->inspectorTabs->currentWidget() == ui->candidatesTab &&
            documents[activeDocument].view == ViewMode::Target && ui->resultModeButton->isEnabled())
        {
            setViewMode(ViewMode::Result);
        }
        refreshCanvas(true);
    });
    connect(ui->candidateList, &QListWidget::itemClicked, this, &MainWindow::replaceTile);
    auto *layers = new QMenu(ui->previewLayers);
    ui->previewLayers->setMenu(layers);
    const auto layer = [&](const QString &name)
    {
        auto *action = layers->addAction(name);
        action->setCheckable(true);
        connect(action, &QAction::toggled, this, [this] { refreshCanvas(true); });
        return action;
    };
    heatmapLayer = layer(tr("匹配误差（蓝色低 · 橙色高）"));
    repeatLayer = layer(tr("相邻重复（紫色）"));
    editLayer = layer(tr("手动替换（绿色）"));
    emptyLayer = layer(tr("无候选（红色）"));
    missingLayer = layer(tr("素材缺失（橙色）"));
    connect(heatmapLayer, &QAction::toggled, this, [this](bool enabled)
    {
        if (enabled)
        {
            generateHeatmap();
        }
    });
    auto *edits = new QMenu(ui->tileEditMenu);
    ui->tileEditMenu->setMenu(edits);
    restoreTileAction = edits->addAction(tr("恢复当前格自动选图"), this, [this] { restoreEdits(0); });
    clearEditsAction = edits->addAction(tr("清除全部替换"), this, [this] { restoreEdits(0, true); });
    undoEditAction = edits->addAction(tr("撤销换图"), this, [this] { restoreEdits(-1); }, QKeySequence::Undo);
    redoEditAction = edits->addAction(tr("重做换图"), this, [this] { restoreEdits(1); }, QKeySequence("Ctrl+Y"));
    addAction(undoEditAction);
    addAction(redoEditAction);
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

void MainWindow::updateEditorControls()
{
    updatePreviewPrefetch();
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
    ui->actionInspectTarget->setEnabled(open && available && !portable);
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
    ui->parameterContent->setEnabled(open && available);
    ui->libraryCard->setEnabled(!portable);
    refreshDocumentLibrarySelector();
    ui->matchingCard->setEnabled(!portable);
    ui->seedEdit->setReadOnly(portable);
    ui->seedEdit->setPlaceholderText(portable ? QString{} : tr("自动生成"));
    ui->seedEdit->setToolTip(portable ? tr("重渲始终沿用原工程种子。") : QString{});
    ui->advancedMatchingCard->setEnabled(!portable);
    for (QWidget *widget : QList<QWidget *>{ui->targetSizeLabel, ui->targetWidth, ui->targetHeight, ui->targetLock,
                                          ui->targetScale, ui->matchSizeLabel, ui->matchWidth, ui->matchHeight, ui->matchLock})
    {
        widget->setEnabled(!portable);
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
    ui->previewLayers->setEnabled(canReplace && available);
    const bool editAvailable = canReplace && available;
    const auto hasEdit = tile >= 0 && std::any_of(document->edits.begin(), document->edits.end(), [tile](const QJsonValue &entry)
    {
        return entry.toObject()["position"].toInteger(-1) == tile;
    });
    restoreTileAction->setEnabled(editAvailable && hasEdit);
    clearEditsAction->setEnabled(editAvailable && !document->edits.isEmpty());
    undoEditAction->setEnabled(editAvailable && !document->undoEdits.isEmpty());
    redoEditAction->setEnabled(editAvailable && !document->redoEdits.isEmpty());
    ui->tileEditMenu->setEnabled(editAvailable);
    if (tile < 0)
    {
        updateTileInspection();
    }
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

void MainWindow::selectTile(QGraphicsView *view, const QPoint &point)
{
    if (busy() || !ui->candidatesTab->isVisibleTo(ui->editPage) || !previewCurrent())
    {
        return;
    }
    auto &document = documents[activeDocument];
    if (document.view == ViewMode::Target || (document.view == ViewMode::Compare && view != ui->compareImageView)) return;
    const auto pixel = view->mapToScene(point);
    if (!document.preview) return;
    const auto size = document.preview->size();
    if (pixel.x() < 0 || pixel.y() < 0 || pixel.x() >= size.width() || pixel.y() >= size.height()) return;
    const auto grid = document.previewGrid;
    const int column = int(qint64(pixel.x()) * grid.width() / size.width());
    const int row = int(qint64(pixel.y()) * grid.height() / size.height());
    document.selectedTile = row * grid.width() + column;
    refreshCanvas(true);
    loadSelectedTile();
}

void MainWindow::loadSelectedTile()
{
    ui->candidateList->clear();
    updateTileInspection();
    startEditorTask("candidates", [position = size_t(documents[activeDocument].selectedTile)](auto &session, auto &runtime)
    {
        return session.candidates(position, runtime);
    });
}

void MainWindow::updateTileInspection(const mosaicraft::EditorCandidatesResult *result)
{
    ui->tileTarget->clear();
    ui->tileMaterial->clear();
    ui->tileDetails->clear();
    if (!result)
    {
        return;
    }
    const auto &doc = documents[activeDocument];
    const auto position = doc.selectedTile;
    const auto column = position % doc.previewGrid.width(), row = position / doc.previewGrid.width();
    auto tile = displayPixels(result->targetTile);
    if (!doc.reference.isNull())
    {
        const auto w = doc.reference.width() / doc.previewGrid.width();
        const auto h = doc.reference.height() / doc.previewGrid.height();
        tile = doc.reference.copy(column * w, row * h, w, h);
    }
    if (!tile.isNull())
    {
        ui->tileTarget->setPixmap(QPixmap::fromImage(tile.scaled(68, 68, Qt::KeepAspectRatio, Qt::SmoothTransformation)));
        ui->tileTarget->setToolTip(tr("目标裁块"));
    }
    QStringList lines;
    const auto selected = std::find_if(result->items.begin(), result->items.end(), [result](const auto &candidate)
    {
        return candidate.imageId == result->imageId;
    });
    if (selected != result->items.end())
    {
        const auto name = QString::fromStdString(selected->name);
        ui->tileMaterial->setPixmap(loadPreviewImage(QString::fromStdString(selected->path), {68, 68}));
        ui->tileMaterial->setToolTip(name);
        lines << name;
        if (selected->weight)
        {
            lines << tr("候选第 %L1 名").arg(selected - result->items.begin() + 1);
        }
    }
    const auto edited = std::any_of(doc.edits.begin(), doc.edits.end(), [position](const QJsonValue &entry)
    {
        return entry.toObject()["position"].toInteger() == position;
    });
    if (result->imageId <= 0)
    {
        lines << tr("无候选素材");
    }
    else if (edited)
    {
        lines << tr("手动替换");
    }
    else if (result->automaticRank > 0)
    {
        lines << tr("自动选图 · 第 %L1 / %L2 名").arg(result->automaticRank).arg(result->automaticTopN);
    }
    else
    {
        lines << tr("自动选图");
    }
    if (result->error)
    {
        lines << tr("匹配误差 %L1").arg(*result->error, 0, 'f', 5);
    }
    ui->tileDetails->setTextFormat(Qt::PlainText);
    ui->tileDetails->setText(lines.join('\n'));
}

void MainWindow::generateHeatmap()
{
    if (busy() || !previewCurrent() || !documents[activeDocument].heatmap.isNull())
    {
        return;
    }
    startEditorTask("heatmap", [](auto &session, auto &runtime)
    {
        return session.heatmap(runtime);
    });
}

void MainWindow::restoreEdits(int direction, bool clearAll)
{
    if (busy() || !previewCurrent())
    {
        return;
    }
    const auto &doc = documents[activeDocument];
    auto nextEdits = doc.edits;
    if (direction)
    {
        const auto &history = direction < 0 ? doc.undoEdits : doc.redoEdits;
        if (history.isEmpty())
        {
            return;
        }
        nextEdits = history.back();
    }
    else if (clearAll)
    {
        nextEdits = {};
    }
    else
    {
        for (qsizetype i = nextEdits.size(); i-- > 0;)
        {
            if (nextEdits[i].toObject()["position"].toInteger(-1) == doc.selectedTile)
            {
                nextEdits.removeAt(i);
            }
        }
    }
    if (nextEdits == doc.edits)
    {
        return;
    }
    pendingPreview = std::make_shared<QTemporaryDir>(previewFiles->filePath("preview-XXXXXX"));
    if (!pendingPreview->isValid())
    {
        pendingPreview.reset();
        QMessageBox::warning(this, windowTitle(), tr("无法创建预览文件目录。"));
        return;
    }
    mosaicraft::EditorPreviewRequest input;
    input.snapshot = mosaicraft::u8path(pendingPreview->path().toStdString());
    input.layout = doc.layout.toStdString();
    input.document = doc.id;
    const auto viewport = ui->editorImageView->viewport();
    const auto pixels = viewport->size() * viewport->devicePixelRatioF();
    input.viewportPixels = {pixels.width(), pixels.height()};
    for (const auto &value : nextEdits)
    {
        const auto edit = value.toObject();
        input.edits.push_back({size_t(edit["position"].toInteger(-1)), edit["imageId"].toInt(-1),
                               edit["version"].toString().toStdString()});
    }
    startEditorTask("restore", [input = std::move(input), memory = programMemoryPercent(settings)](auto &session, auto &runtime) mutable
    {
        return session.applyEdits(std::move(input), runtime, memory);
    }, doc.previewRequest, {}, std::move(nextEdits), direction);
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
    const int memoryPercent = programMemoryPercent(settings);
    startEditorTask("replace", [edit, memoryPercent](auto &session, auto &runtime)
    {
        return session.replace(edit, runtime, memoryPercent);
    }, {}, edit);
}

void MainWindow::generatePreview()
{
    if (busy() || activeDocument < 0) return;
    auto &document = documents[activeDocument];
    if (!QFileInfo(document.target).isFile() || !ensureDocumentLibrary(document))
    {
        return;
    }
    const auto seed = ui->seedEdit->text();
    if (document.manifest.isEmpty() && (!ui->seedEdit->hasAcceptableInput() || seed.toULongLong() > 4294967295ULL))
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
        const auto path = pendingPreview->path();
        runJob(Job::PortablePreview, path);
        if (!busy()) pendingPreview.reset();
        return;
    }
    mosaicraft::EditorPreviewRequest input;
    input.mosaic = buildMosaicRequest(document, previewName, true);
    input.snapshot = mosaicraft::u8path(pendingPreview->path().toStdString());
    input.layout = document.layout.toStdString();
    input.document = document.id;
    // 成品首次居中显示。传入实际视口尺寸，为随后的原尺寸绘制保留贴图。
    const auto viewport = ui->editorImageView->viewport();
    const auto pixels = viewport->size() * viewport->devicePixelRatioF();
    input.viewportPixels = {pixels.width(), pixels.height()};
    for (const auto value : document.edits)
    {
        const auto edit = value.toObject();
        input.edits.push_back({size_t(edit["position"].toInteger(-1)), edit["imageId"].toInt(-1),
                               edit["version"].toString().toStdString()});
    }
    const auto request = input.mosaic;
    const int memoryPercent = programMemoryPercent(settings);
    startEditorTask("preview", [input = std::move(input), memoryPercent](auto &session, auto &runtime) mutable
    {
        return session.preview(std::move(input), runtime, memoryPercent);
    }, request);
}

bool MainWindow::finishPortablePreview(const JobState &completed, mosaicraft::EditorPreviewResult &result,
                                       QString &message)
{
    auto files = std::exchange(pendingPreview, {});
    const auto preview = result.status.ok ? PreviewImage::openMosaic(std::move(files),
        {result.columns, result.rows}, {result.tileWidth, result.tileHeight},
        QPixmap::fromImage(displayPixels(result.overview)), std::move(result.raster), std::move(result.cells),
        std::move(result.tiles), std::move(result.detailTiles)) : nullptr;
    if (!preview)
    {
        if (result.status.ok) message = tr("无法读取生成的预览图。");
        return false;
    }

    auto &document = documents[completed.documentIndex];
    document.preview = std::move(preview);
    document.previewIds = std::make_shared<std::vector<int>>(std::move(result.imageIds));
    refreshPreviewMemory();
    document.view = ViewMode::Result;
    refreshCanvas();
    refreshExportPreview();
    return true;
}

void MainWindow::updatePreviewPrefetch()
{
    if (activeDocument >= 0)
    {
        if (const auto &preview = documents[activeDocument].preview)
        {
            const auto sample = mosaicraft::desktopMemorySample();
            const bool pressure = mosaicraft::hostMemoryHeadroom(sample.total, sample.available) == 0;
            const bool exporting = job.type == Job::Export || editorOperation == QStringLiteral("export");
            preview->suspendFullWarmup(exporting);
            preview->setPrefetchPaused(pressure || (busy() && !exporting) ||
                QGuiApplication::applicationState() != Qt::ApplicationActive);
        }
    }
}

void MainWindow::refreshPreviewMemory()
{
    uint64_t cachedKiB = 0, referenceBytes = 0;
    bool hasPreview = false;
    for (const auto &document : std::as_const(documents))
    {
        if (document.preview)
        {
            cachedKiB += document.preview->cachedKiB();
            referenceBytes += document.reference.sizeInBytes();
            hasPreview = true;
        }
    }
    if (!hasPreview)
    {
        ui->canvasInfo->setToolTip({});
        return;
    }
    const auto percent = programMemoryPercent(settings);
    const auto sample = mosaicraft::desktopMemorySample();
    const uint64_t allowance = mosaicraft::desktopPixelBudget(mosaicraft::PreviewPixels::Canvas, percent,
        sample, cachedKiB * 1024 + referenceBytes);
    // 已发布的原尺寸参考图要继续可用，先从预算里扣除，再给可重读的贴图分配空间。
    qsizetype budget = (allowance - std::min(allowance, referenceBytes)) / 1024;
    updatePreviewPrefetch();
    distributePreviewMemory(budget);
    const auto resident = mosaicraft::editorSnapshotResidentBytes();
    const auto snapshotLimit = mosaicraft::desktopPixelBudget(mosaicraft::PreviewPixels::Snapshot, percent,
        sample, resident);
    if (!sample.total || resident <= snapshotLimit)
    {
        return;
    }
    const auto spill = resident - snapshotLimit;
    const auto active = activeDocument >= 0 ? documents[activeDocument].preview : nullptr;
    for (const auto &document : std::as_const(documents))
    {
        if (document.preview && document.preview != active && document.preview->reclaimSnapshot(spill))
        {
            return;
        }
    }
    if (active)
    {
        active->reclaimSnapshot(spill);
    }
}

void MainWindow::distributePreviewMemory(qsizetype budget)
{
    const auto active = activeDocument >= 0 ? documents[activeDocument].preview.get() : nullptr;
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
            document.preview->setPrefetchPaused(true);
            remaining -= document.preview->setCacheLimitKiB(qMin(idleShare, document.preview->cachedKiB()));
            retained += document.preview->cachedKiB();
        }
    }
    if (active)
    {
        remaining -= active->setCacheLimitKiB(remaining);
        retained += active->cachedKiB();
    }
    ui->canvasInfo->setToolTip(tr("所有工程的贴图缓存：%1 MiB / 当前预算 %2 MiB")
        .arg(QLocale().toString(retained / 1024.0, 'f', 1))
        .arg(QLocale().toString((budget - remaining) / 1024.0, 'f', 1)));
}

void MainWindow::setupPreviewSession()
{
    connect(qApp, &QGuiApplication::applicationStateChanged, this, &MainWindow::updatePreviewPrefetch);
    // 即使用户停在当前视图，也要能因其他应用占用内存而回收缓存；不在 paint() 中查询系统。
    auto memoryTimer = new QTimer(this);
    memoryTimer->setObjectName("previewMemoryTimer");
    connect(memoryTimer, &QTimer::timeout, this, &MainWindow::refreshPreviewMemory);
    memoryTimer->start(1000);
    ui->candidateList->setLayoutMode(QListView::Batched);
    ui->candidateList->setItemDelegate(new CandidateDelegate(ui->candidateList));
    connect(ui->candidateList, &QListWidget::itemActivated, this, &MainWindow::replaceTile);
}

void MainWindow::startEditorTask(const QString &operation, DesktopTasks::Work work,
                                std::optional<mosaicraft::MosaicRequest> request,
                                std::optional<mosaicraft::EditorEdit> edit,
                                std::optional<QJsonArray> nextEdits, int direction)
{
    editorOperation = operation;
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
    else if (operation == "heatmap")
    {
        message = tr("正在计算匹配误差…");
    }
    setTaskMessage(message);
    taskCancel->setVisible(operation != "candidates" && operation != "replace");
    taskCancel->setEnabled(true);
    updateEditorControls();
    updateOutputControls();
    std::optional<DesktopTaskRecord> record;
    if (request && (operation == "preview" || operation == "export"))
    {
        const auto destination = operation == "export" ? QString::fromStdString(request->outputPath) : QString{};
        record = documentTaskRecord(operation == "export" ? "mosaic-export" : "mosaic-preview", destination,
                                    mosaicraft::mosaicRequestToJson(*request), ui->monitorExport->isChecked());
    }
    editorTask = submitTask(std::move(work), [this, request = std::move(request), edit = std::move(edit),
                                            nextEdits = std::move(nextEdits), direction]
        (quint64 id, DesktopTaskResult result) mutable
    {
        finishEditorTask(id, std::move(result), std::move(request), std::move(edit), std::move(nextEdits), direction);
    }, false, std::move(record));
}

void MainWindow::finishEditorTask(quint64 id, DesktopTaskResult result,
                                  std::optional<mosaicraft::MosaicRequest> request,
                                  std::optional<mosaicraft::EditorEdit> edit,
                                  std::optional<QJsonArray> nextEdits, int direction)
{
    using namespace mosaicraft;
    if (id != editorTask)
    {
        return;
    }
    editorTask = 0;
    const auto operation = std::exchange(editorOperation, QString{});
    if (closing)
    {
        finishClosing();
        return;
    }
    auto &document = documents[activeDocument];
    auto *preview = std::get_if<EditorPreviewResult>(&result);
    const auto *replacement = std::get_if<EditorReplaceResult>(&result);
    const auto *candidates = std::get_if<EditorCandidatesResult>(&result);
    const auto *heatmap = std::get_if<EditorHeatmapResult>(&result);
    const auto &status = preview ? preview->status : replacement ? replacement->status :
        candidates ? candidates->status : heatmap ? heatmap->status : std::get<ServiceResult>(result);
    const auto &diagnostic = status.runtime.diagnostic.code;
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
    dismissTaskDialog();

    auto message = QString::fromStdString(status.message);
    bool ok = status.ok;
    auto files = operation == "preview" || nextEdits ? std::exchange(pendingPreview, {}) : nullptr;
    const auto rememberEdits = [](QList<QJsonArray> &history, const QJsonArray &edits)
    {
        if (history.size() == 50)
        {
            history.removeFirst();
        }
        history.append(edits);
    };
    if (ok && preview)
    {
        const QSize grid(preview->columns, preview->rows);
        const QSize tile(preview->tileWidth, preview->tileHeight);
        if (preview->reusedSelection && document.preview)
        {
            // The new rendering shares the same append-only material snapshot.
            files = document.preview->snapshotDirectory();
        }
        auto image = PreviewImage::openMosaic(std::move(files), grid, tile, QPixmap::fromImage(displayPixels(preview->overview)),
                                              std::move(preview->raster), std::move(preview->cells), std::move(preview->tiles),
                                              std::move(preview->detailTiles));
        ok = bool(image);
        if (ok)
        {
            document.preview = std::move(image);
            document.previewIds = std::make_shared<std::vector<int>>(std::move(preview->imageIds));
            if (nextEdits)
            {
                if (direction < 0)
                {
                    document.undoEdits.removeLast();
                    rememberEdits(document.redoEdits, document.edits);
                }
                else
                {
                    if (direction > 0)
                    {
                        document.redoEdits.removeLast();
                    }
                    else
                    {
                        document.redoEdits.clear();
                    }
                    rememberEdits(document.undoEdits, document.edits);
                }
                document.edits = std::move(*nextEdits);
                document.dirty = true;
            }
            else if (!preview->reusedSelection)
            {
                document.undoEdits.clear();
                document.redoEdits.clear();
            }
            editorOwner = document.id;
            document.reference = displayPixels(preview->reference);
            // 对比视图与选图共用缩放和补边坐标，原图视图仍按文件的实际尺寸显示。
            document.referencePreview = preview->referenceSource
                ? PreviewImage::openImageSource(preview->referenceSource) : nullptr;
            refreshPreviewMemory();
            document.previewGrid = grid;
            document.layout = QString::fromStdString(preview->layout);
            if (!nextEdits)
            {
                document.selectedTile = -1;
            }
            ui->candidateList->clear();
            if (!nextEdits)
            {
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
        }
        else
        {
            closePreviewSession();
            message = tr("无法读取生成的预览图。");
        }
    }
    else if (ok && replacement)
    {
        ok = document.preview && document.preview->replaceTile(int(edit->position), replacement->tileKey,
                                                               replacement->tile,
                                                               QPixmap::fromImage(displayPixels(replacement->overview)));
        if (ok)
        {
            rememberEdits(document.undoEdits, document.edits);
            document.redoEdits.clear();
            (*document.previewIds)[edit->position] = replacement->imageId;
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
        document.heatmap = {};
        {
            const QSignalBlocker blocker(heatmapLayer);
            heatmapLayer->setChecked(false);
        }
        updateTab();
        refreshCanvas(bool(replacement) || nextEdits.has_value());
        refreshExportPreview();
    }
    if (ok && heatmap)
    {
        document.heatmap = QImage(heatmap->columns, heatmap->rows, QImage::Format_ARGB32);
        for (int row = 0; row < heatmap->rows; ++row)
        {
            for (int col = 0; col < heatmap->columns; ++col)
            {
                const auto error = heatmap->scores[row * heatmap->columns + col];
                document.heatmap.setPixelColor(col, row, error >= 0 && std::isfinite(error)
                    ? QColor::fromHslF((215 - 190 * qMin(1.0f, error)) / 360, 0.85, 0.55, 0.46)
                    : QColor(Qt::transparent));
            }
        }
        refreshCanvas(true);
    }
    if (ok && candidates)
    {
        int rank = 0;
        for (const auto &candidate : candidates->items)
        {
            const auto path = QString::fromStdString(candidate.path);
            const auto name = QString::fromStdString(candidate.name);
            const auto weight = candidate.weight ? QLocale().toString(*candidate.weight, 'f', 5) : tr("当前素材");
            auto item = new QListWidgetItem(candidate.weight ? tr("#%1 · %2").arg(++rank).arg(weight) : weight, ui->candidateList);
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
        updateTileInspection(candidates);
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
        if (operation == "heatmap")
        {
            heatmapLayer->setChecked(false);
        }
        if (diagnostic == "preview_stale")
        {
            refreshCanvas(true);
        }
        if (diagnostic == "task_canceled")
        {
            appendLog(tr("任务已取消"));
            return;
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
        QMessageBox::warning(this, windowTitle(), message);
    }
    else if (preview && !pendingExport.isEmpty())
    {
        runExport(std::exchange(pendingExport, QString{}));
    }
    else if ((replacement || nextEdits) && document.selectedTile >= 0)
    {
        loadSelectedTile();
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
