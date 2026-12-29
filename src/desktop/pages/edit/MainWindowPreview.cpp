#include "window/MainWindow.h"
#include "canvas/PreviewImage.h"
#include "libraries/LibraryLocation.h"
#include "core/api/ApiJson.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/mosaic/MosaicPlanning.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "ui_MainWindow.h"

#include <QFileInfo>
#include <QGraphicsView>
#include <QGuiApplication>
#include <QImage>
#include <QJsonValue>
#include <QLocale>
#include <QMessageBox>
#include <QPixmap>
#include <QPoint>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QStringLiteral>
#include <QTemporaryDir>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <utility>

namespace
{
const auto previewName = QStringLiteral("preview.png");
} // namespace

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

bool MainWindow::matchesSnapshotOptions(const Document &document) const
{
    if (!document.previewInfo) return false;
    const auto &info = *document.previewInfo;
    if (QSize(ui->tileWidth->value(), ui->tileHeight->value()) != info.tile ||
        ui->seedEdit->text().isEmpty() || ui->seedEdit->text().toLongLong() != info.seed)
    {
        return false;
    }
    if (!document.manifest.isEmpty())
    {
        return info.layout == document.manifest && info.matchingKey.isEmpty() &&
               document.options.value("targetBlend").toDouble(ui->targetBlend->value()) == info.targetBlend;
    }
    const auto request = buildMosaicRequest(document, previewName, true);
    return info.layout == document.layout && info.threads == request.config.threads &&
           info.targetBlend == request.config.overlayStrength &&
           info.matchingKey == QString::fromStdString(mosaicraft::MosaicEngine::matchingKey(request.config));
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
    startPreview();
}

void MainWindow::startPreview(const QImage &savedOverview)
{
    const auto &document = documents[activeDocument];
    const bool restoring = !savedOverview.isNull();
    if (!previewFiles) previewFiles = std::make_unique<QTemporaryDir>();
    if (previewFiles->isValid())
    {
        pendingPreview = std::make_shared<QTemporaryDir>(previewFiles->filePath("preview-XXXXXX"));
    }
    if (!pendingPreview || !pendingPreview->isValid())
    {
        pendingPreview.reset();
        if (restoring) appendLog(tr("无法创建预览文件目录。"));
        else QMessageBox::warning(this, windowTitle(), tr("无法创建预览文件目录。"));
        return;
    }
    const bool portable = !document.manifest.isEmpty();
    if (portable && !restoring)
    {
        const auto path = pendingPreview->path();
        runJob(Job::PortablePreview, path);
        if (!busy()) pendingPreview.reset();
        return;
    }
    mosaicraft::EditorPreviewRequest input;
    if (!portable) input.mosaic = buildMosaicRequest(document, previewName, true);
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
    if (restoring)
    {
        const auto project = portable ? std::optional(buildProjectRequest(document, pendingPreview->path(), true))
                                      : std::nullopt;
        startEditorTask("snapshot", [input = std::move(input), project, savedOverview, memoryPercent,
                                     identity = document.previewInfo->identity, grid = document.previewGrid,
                                     ids = document.previewIds](auto &session, auto &runtime) mutable
        {
            const auto image = savedOverview.convertToFormat(QImage::Format_BGR888);
            mosaicraft::EditorPreviewSnapshot saved;
            saved.identity = std::move(identity);
            saved.grid = {grid.width(), grid.height()};
            saved.imageIds = *ids;
            saved.overview = cv::Mat(image.height(), image.width(), CV_8UC3,
                                     const_cast<uchar *>(image.constBits()), image.bytesPerLine()).clone();
            if (project)
            {
                return mosaicraft::ProjectService().preview(*project, runtime, memoryPercent, input.viewportPixels, &saved);
            }
            return session.restore(std::move(input), std::move(saved), runtime);
        }, request);
        return;
    }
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
    document.previewGrid = {result.columns, result.rows};
    document.previewInfo = DesktopPreviewInfo{document.previewGrid, {result.tileWidth, result.tileHeight}, result.seed,
        document.preview->raster->overlay, QString::fromStdString(result.layout), {}, 0, std::move(result.identity)};
    document.previewOptionsCurrent = true;
    document.reference = displayPixels(result.reference);
    document.referencePreview = result.referenceSource ? PreviewImage::openImageSource(result.referenceSource) : nullptr;
    refreshPreviewMemory();
    if (completed.type == Job::PortablePreview) document.view = ViewMode::Result;
    refreshCanvas(completed.type != Job::PortablePreview);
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
