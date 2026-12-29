#include "window/MainWindow.h"
#include "canvas/PreviewImage.h"
#include "app/DesktopTheme.h"
#include "dialogs/Dialogs.h"
#include "core/api/ApiJson.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "ui_MainWindow.h"

#include <QCache>
#include <QColor>
#include <QGuiApplication>
#include <QIcon>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QListView>
#include <QListWidget>
#include <QListWidgetItem>
#include <QLocale>
#include <QMessageBox>
#include <QModelIndex>
#include <QPainter>
#include <QPixmap>
#include <QSignalBlocker>
#include <QSize>
#include <QString>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QStyledItemDelegate>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <utility>

namespace
{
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
} // namespace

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
    if (operation != "snapshot")
    {
        setTaskMessage(message);
        taskCancel->setVisible(operation != "candidates" && operation != "replace");
        taskCancel->setEnabled(true);
    }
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
        document.previewInfo.reset();
    }
    if (operation == "export")
    {
        job = {Job::Export, activeDocument, QString::fromStdString(request->outputPath)};
        jobTask = id;
        finishJob(id, std::move(result));
        return;
    }
    const bool restoring = operation == "snapshot";
    if (!restoring) dismissTaskDialog();

    auto message = QString::fromStdString(status.message);
    bool ok = status.ok;
    if (restoring && !document.manifest.isEmpty())
    {
        ok = preview && finishPortablePreview({Job::None, activeDocument}, *preview, message);
        pendingPreview.reset();
        appendLog(ok ? tr("已恢复工程预览。") : tr("仅显示已保存的预览总览。%1").arg(message));
        updateEditorControls();
        updateOutputControls();
        return;
    }
    auto files = operation == "preview" || restoring || nextEdits ? std::exchange(pendingPreview, {}) : nullptr;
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
            if (!nextEdits && !restoring)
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
            if (!nextEdits && !preview->reusedSelection)
            {
                document.previewInfo = DesktopPreviewInfo{grid, tile, preview->seed, request->config.overlayStrength,
                    document.layout, QString::fromStdString(MosaicEngine::matchingKey(request->config)),
                    request->config.threads, std::move(preview->identity)};
            }
            else if (document.previewInfo)
            {
                document.previewInfo->tile = tile;
                document.previewInfo->targetBlend = request->config.overlayStrength;
            }
            document.previewOptionsCurrent = true;
            document.previewRequest = std::move(request);
            appendLog(restoring ? tr("已恢复工程预览。") : tr("预览图已生成"));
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
            if (document.previewInfo)
            {
                document.previewInfo->identity.originals.try_emplace(edit->position, (*document.previewIds)[edit->position]);
            }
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
        refreshCanvas(restoring || bool(replacement) || nextEdits.has_value());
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
        if (restoring)
        {
            appendLog(tr("仅显示已保存的预览总览。%1").arg(message));
            return;
        }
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
