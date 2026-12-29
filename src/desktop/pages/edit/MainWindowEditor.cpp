#include "window/MainWindow.h"
#include "app/DesktopTheme.h"
#include "dialogs/Dialogs.h"
#include "DimensionEdit.h"
#include "libraries/LibraryLocation.h"
#include "canvas/PreviewImage.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/runtime/NumericParsing.h"
#include "ui_MainWindow.h"

#include <QAbstractButton>
#include <QAction>
#include <QColor>
#include <QComboBox>
#include <QFileInfo>
#include <QGraphicsView>
#include <QIcon>
#include <QInputDialog>
#include <QJsonValue>
#include <QKeySequence>
#include <QLineEdit>
#include <QList>
#include <QListWidget>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QObject>
#include <QPainter>
#include <QPen>
#include <QPixmap>
#include <QPointF>
#include <QPushButton>
#include <QRectF>
#include <QRegularExpression>
#include <QRegularExpressionValidator>
#include <QSignalBlocker>
#include <QSplitter>
#include <QString>
#include <QStringLiteral>
#include <QTabBar>
#include <QTabWidget>
#include <QToolButton>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace
{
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
} // namespace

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

void MainWindow::updateEditorControls()
{
    updatePreviewPrefetch();
    const auto document = activeDocument < 0 ? nullptr : &documents[activeDocument];
    const bool open = document && QFileInfo(document->target).isFile();
    const bool available = !busy();
    const bool hasResult = document && (document->preview || !document->resultImage.isEmpty());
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
    ui->canvasViews->setEnabled(open || hasResult);
    ui->canvasFooter->setEnabled(open || hasResult);
    ui->targetModeButton->setEnabled(open);
    ui->resultModeButton->setEnabled(hasResult);
    ui->compareModeButton->setEnabled(hasResult && document->targetPreview);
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
