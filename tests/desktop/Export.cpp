#include "DesktopSmokeWindow.h"
#include "canvas/PreviewImage.h"
#include "core/mosaic/MosaicSelection.h"
#include "core/runtime/platform/UnicodeIO.h"
#include "ui_MainWindow.h"

#include <QApplication>
#include <QDialogButtonBox>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QGraphicsScene>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <QPainter>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSemaphore>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QWheelEvent>

#include <cstdio>
#include <memory>

namespace
{
QImage previewOverview(PreviewImage &preview)
{
    QImage image(preview.size(), QImage::Format_RGB32);
    image.fill(Qt::black);
    QPainter painter(&image);
    preview.paint(&painter, QRectF(QPointF(), QSizeF(preview.size())), 0.01);
    return image;
}

void scrollPreview(QGraphicsView *view)
{
    const auto position = view->viewport()->rect().center();
    QWheelEvent wheel(position, view->viewport()->mapToGlobal(position), {}, {0, 120}, Qt::NoButton,
                      Qt::NoModifier, Qt::NoScrollPhase, false);
    QApplication::sendEvent(view->viewport(), &wheel);
}
}

int DesktopSmokeWindow::exportImageFormats()
{
    struct ClockCheck
    {
        QSemaphore observed;
        bool finished = false;
        int updates = 0;
        double elapsed = 0;
    };
    const auto clock = std::make_shared<ClockCheck>();
    const bool clockFinished = waitUntil([&]
    {
        tasks.submit([clock](auto &, auto &runtime) -> DesktopTaskResult
        {
            runtime.stage("encoding_output");
            // 模拟 AVIF 在同一阶段不再发送进度事件。
            // 让界面实际观察到计时更新，避免忙碌时先结束任务。计时器失效时仍会超时并检查失败。
            clock->observed.tryAcquire(1, 5000);
            return mosaicraft::ServiceResult::success();
        }, [clock](quint64, DesktopTaskResult)
        {
            clock->finished = true;
        },
        [clock](quint64, const auto &progress)
        {
            if (progress.stage == "encoding_output" && progress.elapsedSeconds > clock->elapsed)
            {
                ++clock->updates;
                clock->elapsed = progress.elapsedSeconds;
                if (clock->updates >= 2 && clock->elapsed >= 0.2)
                {
                    clock->observed.release();
                }
            }
        });
    }, [clock]
    {
        return clock->finished;
    });
    if (!require(clockFinished && clock->updates >= 2 && clock->elapsed >= 0.2, "idle encoding updates the task clock"))
    {
        return 1;
    }
    if (!prepareLibrary())
    {
        return 1;
    }
    ui->targetWidth->setValue(96);
    ui->matchWidth->setValue(12);
    ui->lightnessRange->setValue(255);
    ui->exportThumbnail->setChecked(false);
    for (const auto &format : {QStringLiteral("jxl"), QStringLiteral("avif")})
    {
        const auto index = ui->outputFormat->findData(format);
        const auto path = root.filePath(QStringLiteral("导出 成品.") + format);
        if (!require(index >= 0, "new single-image codec is selectable"))
        {
            return 1;
        }
        ui->outputFormat->setCurrentIndex(index);
        if (!require(ui->outputQuality->value() == 70, "JXL and AVIF default to quality 70"))
        {
            return 1;
        }
        if (format == "jxl")
        {
            if (!require(!ui->outputJxlEffort->isHidden() && ui->outputJxlEffort->value() == 3,
                         "JPEG XL effort is editable and defaults to 3"))
            {
                return 1;
            }
            ui->outputJxlEffort->setValue(4);
        }
        ui->outputPath->setText(path);
        const bool finished = waitForWork([&] { exportDocument(); });
        const auto &result = documents[activeDocument];
        QFile file(path);
        const auto bytes = file.open(QIODevice::ReadOnly) ? file.read(12) : QByteArray{};
        const bool signature = format == "jxl" ? bytes.startsWith(QByteArray::fromHex("ff0a")) || bytes.mid(4, 4) == "JXL "
                                              : bytes.mid(4, 8) == "ftypavif";
        // Windows runner 的临时目录可能使用 8.3 短路径，发布时会解析成长路径。
        std::error_code pathError;
        const bool expectedLocation = std::filesystem::equivalent(mosaicraft::u8path(result.outputLocation.toStdString()),
            mosaicraft::u8path(path.toStdString()), pathError);
        const bool hasPreview = !result.resultThumbnail.isNull();
        if (!require(finished && result.exportSucceeded && expectedLocation && signature && hasPreview &&
                     result.resultSize == QSize(192, 160),
                     "codec export writes the expected file and retains a preview"))
        {
            // 输出 UTF-8，避免打包验收日志把 Windows 上的中文路径和错误消息替换成问号。
            std::fprintf(stderr, "Codec export %s: finished=%d succeeded=%d samePath=%d signature=%s preview=%d size=%dx%d\n"
                         "Expected: %s\nActual: %s\nFile error: %s\n%s\n",
                         format.toUtf8().constData(), finished, result.exportSucceeded, expectedLocation,
                         bytes.toHex().constData(), hasPreview, result.resultSize.width(), result.resultSize.height(),
                         path.toUtf8().constData(), result.outputLocation.toUtf8().constData(),
                         file.errorString().toUtf8().constData(), logOutput->toPlainText().toUtf8().constData());
            return 1;
        }
        // 使用正式文档切换撤销旧视口，避免主画布在离屏取样时抢回目标解码队列。
        if (!require(openPath(path) && documents[activeDocument].targetPreview, "Qt opens exported target"))
        {
            return 1;
        }
        const auto input = documents[activeDocument].targetPreview;
        ui->canvasViews->setUpdatesEnabled(false);
        const auto actual = nativePreviewTile(*input, {192, 160});
        ui->canvasViews->setUpdatesEnabled(true);
        const auto expected = displayPixels(std::make_shared<const cv::Mat>(input->source->readRegion({0, 0, 192, 160})));
        documents[activeDocument].dirty = false;
        closeDocument(activeDocument);
        if (!require(actual == expected.convertToFormat(QImage::Format_RGB32), "Qt reopens exported pixels via viewport"))
        {
            return 1;
        }
        qInfo().noquote() << "Verified Qt export" << format << "192x160," << file.size() << "bytes";
    }
    ui->outputFormat->setCurrentIndex(ui->outputFormat->findData("jpg"));
    return require(ui->outputQuality->value() == 100, "JPEG keeps its original default quality") ? 0 : 1;
}

int DesktopSmokeWindow::exportProject()
{
    if (!prepareLibrary())
    {
        return 1;
    }
    ui->targetWidth->setValue(96);
    ui->matchWidth->setValue(12);
    ui->lightnessRange->setValue(255);
    ui->reusePenalty->setValue(0.01);
    if (!require(waitForWork([&] { generatePreview(); }) && previewCurrent(), "export preview fixture"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    ui->compareModeButton->click();
    QApplication::processEvents();
    auto *right = ui->compareImageView;
    ui->inspectorTabs->setCurrentIndex(1);
    if (!require(waitForWork([&] { selectTile(right, right->mapFromScene(QPointF(12, 16))); }) &&
                 ui->candidateList->count() == 2 && ui->candidateList->selectedItems().size() == 1 &&
                 documents[activeDocument].selectedTile == 0,
                 "candidate score list, clicked position and selected asset"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    ui->toggleInspectorButton->click();
    selectTile(right, right->mapFromScene(QPointF(36, 16)));
    ui->toggleInspectorButton->click();
    if (!require(ui->candidatesTab->isVisible() && documents[activeDocument].selectedTile == 0 &&
                 ui->candidateList->count() == 2, "hidden candidates ignore clicks and retain selection"))
    {
        return 1;
    }
    const int oldId = currentCandidate;
    auto replacement = ui->candidateList->item(ui->candidateList->currentRow() == 0 ? 1 : 0);
    const int replacementId = replacement->data(Qt::UserRole).toInt();
    const auto expected = QImage(replacement->data(Qt::UserRole + 3).toString())
                              .scaled({24, 32}, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    const auto priorPreview = nativePreviewTile(*documents[activeDocument].preview, {24, 32});
    if (!require(waitForWork([&] { replaceTile(replacement); }) && currentCandidate == replacementId &&
                 oldId != currentCandidate && documents[activeDocument].edits.size() == 1 &&
                 nativePreviewTile(*documents[activeDocument].preview, {24, 32}) != priorPreview,
                 "replace candidate and update native preview tile") ||
        !require(capture("07-candidates", this), "candidate capture"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }

    const auto &edited = documents[activeDocument];
    if (!require(waitForWork([&] { heatmapLayer->setChecked(true); }) && !edited.heatmap.isNull() &&
                 !ui->tileDetails->text().isEmpty(), "tile inspection and match heatmap") ||
        !require(waitForWork([&] { restoreTileAction->trigger(); }) && edited.edits.isEmpty() &&
                 currentCandidate == oldId && nativePreviewTile(*edited.preview, {24, 32}) == priorPreview &&
                 waitForWork([&] { undoEditAction->trigger(); }) && currentCandidate == replacementId &&
                 waitForWork([&] { clearEditsAction->trigger(); }) && edited.edits.isEmpty() &&
                 waitForWork([&] { undoEditAction->trigger(); }) && edited.edits.size() == 1 &&
                 waitForWork([&] { redoEditAction->trigger(); }) && edited.edits.isEmpty() &&
                 waitForWork([&] { undoEditAction->trigger(); }) && currentCandidate == replacementId,
                 "restore, clear, undo and redo tile replacements"))
    {
        return 1;
    }
    setViewMode(ViewMode::Result);
    setZoom(8, false);
    if (!require(capture("09-pixel-grid", this), "pixel grid capture"))
    {
        return 1;
    }
    const auto output = root.filePath(QStringLiteral("导出 成品.png"));
    ui->outputPath->setText(output);
    ui->monitorExport->setChecked(true);
    switchWorkspace(Workspace::Export);
    QApplication::processEvents();
    const auto exportZoom = ui->exportPreview->transform().m11();
    scrollPreview(ui->exportPreview);
    if (!require(ui->exportPreview->transform().m11() > exportZoom, "export preview wheel zoom"))
    {
        return 1;
    }
    const auto matchesReplacement = [&expected](const QString &path)
    {
        const QImage result(path);
        if (result.size() != QSize(192, 160) || expected.isNull())
        {
            return false;
        }
        const auto a = expected.pixelColor(12, 16);
        const auto b = result.pixelColor(12, 16);
        return qAbs(a.red() - b.red()) + qAbs(a.green() - b.green()) + qAbs(a.blue() - b.blue()) <= 18;
    };
    bool exporting = false;
    const bool exportIdle = waitForWork([&]
    {
                     exportDocument();
                     exporting = ui->exportProgress->maximum() == 0 && ui->summaryState->text() == tr("正在导出作品…");
                 });
    if (!require(exportIdle && exporting && ui->exportProgress->value() == 1 && ui->exportProgressPercent->text() == "100%" &&
                 ui->summaryState->text().startsWith(tr("导出完成")) &&
                 matchesReplacement(output) && ui->exportPreview->hasImage(),
                 "export uses the manually selected tile") ||
        !require(saveDocument(activeDocument, false), "save project with tile replacement") ||
        !require(capture("08-export-result", this), "export with result capture"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    nlohmann::json storedHistory;
    bool historyRecordFound = false;
    bool historyHasRequest = false;
    bool historyHasStages = false;
    bool historyHasResources = false;
    if (tasks.history(storedHistory) && storedHistory.is_array())
    {
        for (const auto &item : storedHistory)
        {
            if (!item.is_object() || item.value("type", "") != "mosaic-export")
            {
                continue;
            }
            historyRecordFound = true;
            historyHasRequest = item.contains("request") && item["request"].is_object();
            historyHasStages = item.contains("stages") && item["stages"].is_array() && !item["stages"].empty();
            historyHasResources = item.contains("runtime") && item["runtime"].is_object() &&
                item["runtime"].contains("resources") && item["runtime"]["resources"].is_object() &&
                item["runtime"]["resources"].value("samples", nlohmann::json::array()).is_array() &&
                !item["runtime"]["resources"]["samples"].empty();
            if (historyHasRequest && historyHasStages && historyHasResources)
            {
                break;
            }
        }
    }
    if (!require(historyRecordFound && historyHasRequest && historyHasStages && historyHasResources,
                 "export history stores request, stage timings, and resource samples"))
    {
        return 1;
    }

    const auto diagnosticsPath = root.filePath(QStringLiteral("mosaicraft-diagnostics.json"));
    const auto historyRows = QJsonDocument::fromJson(QByteArray::fromStdString(storedHistory.dump())).array();
    bool historyTableShown = false;
    bool historyPeaksMatch = false;
    bool diagnosticsRequested = false;
    QTimer historyExportTimer;
    connect(&historyExportTimer, &QTimer::timeout, this, [&]
    {
        // The offscreen platform does not always restore the active modal after the file picker closes.
        auto *history = findChild<QDialog *>("taskHistoryDialog");
        if (history && diagnosticsRequested && QFileInfo(diagnosticsPath).isFile())
        {
            history->reject();
            return;
        }
        if (auto *fileDialog = qobject_cast<QFileDialog *>(QApplication::activeModalWidget()))
        {
            fileDialog->selectFile(diagnosticsPath);
            static_cast<QDialog *>(fileDialog)->accept();
            return;
        }
        auto *dialog = history;
        auto *table = dialog ? dialog->findChild<QTableWidget *>("taskHistoryTable") : nullptr;
        if (!dialog || !table)
        {
            return;
        }
        historyTableShown = table->rowCount() > 0;
        historyPeaksMatch = table->rowCount() == historyRows.size();
        for (int row = 0; historyPeaksMatch && row < table->rowCount(); ++row)
        {
            const auto runtime = historyRows.at(row).toObject().value("runtime").toObject();
            const auto summary = runtime.value("resources").toObject().value("summary").toObject();
            int column = 5;
            for (const auto *metric : {"rssBytes", "cpuPct", "gpuPct"})
            {
                const auto peak = summary.value(metric).toObject().value("peak");
                const auto expected = !peak.isDouble() ? QStringLiteral("—")
                    : column == 5 ? QLocale().formattedDataSize(qint64(peak.toDouble()))
                                  : QLocale().toString(peak.toDouble(), 'f', 1) + '%';
                const auto *cell = table->item(row, column++);
                historyPeaksMatch = historyPeaksMatch && cell && cell->text() == expected;
            }
        }
        if (!diagnosticsRequested)
        {
            for (auto *button : dialog->findChildren<QPushButton *>())
            {
                if (button->text().contains(tr("导出诊断 JSON")))
                {
                    diagnosticsRequested = true;
                    // Let this timer return before the save dialog enters its own event loop.
                    QTimer::singleShot(0, button, &QPushButton::click);
                    return;
                }
            }
        }
    });
    // Drive the Qt file picker even when the package is tested on a native windowing platform.
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    historyExportTimer.start(25);
    ui->actionTaskHistory->trigger();
    historyExportTimer.stop();
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs, false);
    bool diagnosticsValid = false;
    if (QFile diagnostics(diagnosticsPath); diagnostics.open(QIODevice::ReadOnly))
    {
        const auto document = QJsonDocument::fromJson(diagnostics.readAll());
        diagnosticsValid = document.isObject() && document.object()["schemaVersion"].toInt() == 1 &&
            document.object()["tasks"].isArray() && !document.object()["tasks"].toArray().isEmpty();
    }
    if (!require(historyPeaksMatch, "task history reports stored peaks and marks unavailable metrics") ||
        !require(historyTableShown && diagnosticsRequested && diagnosticsValid,
                 "task history displays the export and writes diagnostic JSON"))
    {
        return 1;
    }

    const auto previousDocumentCount = documents.size();
    bool restoreRequested = false;
    QTimer historyRestoreTimer;
    connect(&historyRestoreTimer, &QTimer::timeout, this, [&]
    {
        auto *dialog = findChild<QDialog *>("taskHistoryDialog");
        auto *table = dialog ? dialog->findChild<QTableWidget *>("taskHistoryTable") : nullptr;
        if (!dialog || !table || table->rowCount() == 0)
        {
            return;
        }
        if (!restoreRequested)
        {
            // The history dialog already selects its first row.
            for (auto *button : dialog->findChildren<QPushButton *>())
            {
                if (button->isEnabled() && button->text().contains(tr("恢复参数")))
                {
                    restoreRequested = true;
                    QTimer::singleShot(0, button, &QPushButton::click);
                    return;
                }
            }
        }
    });
    historyRestoreTimer.start(25);
    ui->actionTaskHistory->trigger();
    historyRestoreTimer.stop();
    if (!require(restoreRequested && documents.size() == previousDocumentCount + 1 && !busy() && !jobTask && !editorTask,
                 "restoring task parameters does not start a task"))
    {
        return 1;
    }
    documents[activeDocument].dirty = false;
    closeDocument(activeDocument);
    const auto savedIds = *documents[activeDocument].previewIds;
    const auto savedLayout = documents[activeDocument].layout;
    const auto savedOverview = previewOverview(*documents[activeDocument].preview);
    const auto savedTile = nativePreviewTile(*documents[activeDocument].preview, {24, 32});
    closeDocument(activeDocument);
    const auto secondOutput = root.filePath(QStringLiteral("导出 重开.png"));
    bool immediate = false;
    if (!require(waitForWork([&]
    {
        immediate = openPath(project) && editorOperation == "snapshot" && taskDialog->isHidden() &&
                    documents[activeDocument].view == ViewMode::Result && documents[activeDocument].preview &&
                    !documents[activeDocument].preview->raster && ui->exportPreview->hasImage() &&
                    previewOverview(*documents[activeDocument].preview) == savedOverview;
    }) && immediate && previewCurrent() && documents[activeDocument].edits.size() == 1 &&
        documents[activeDocument].layout == savedLayout && ui->seedEdit->text() == "1024" &&
        *documents[activeDocument].previewIds == savedIds && documents[activeDocument].previewGrid == QSize(8, 5) &&
        previewOverview(*documents[activeDocument].preview) == savedOverview &&
        nativePreviewTile(*documents[activeDocument].preview, {24, 32}) == savedTile,
        "restore the overview, selection and saved replacement from a closed project"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    const auto &reopened = documents[activeDocument];
    ui->compareModeButton->click();
    QApplication::processEvents();
    if (!require(!reopened.reference.isNull() && waitForWork([&] { selectTile(right, right->mapFromScene(QPointF(12, 16))); }) &&
                 currentCandidate == replacementId && ui->candidateList->count() == 2 &&
                 waitForWork([&] { heatmapLayer->setChecked(true); }) && !reopened.heatmap.isNull() &&
                 waitForWork([&] { restoreTileAction->trigger(); }) && currentCandidate == oldId && reopened.edits.isEmpty() &&
                 waitForWork([&] { undoEditAction->trigger(); }) && currentCandidate == replacementId &&
                 waitForWork([&] { redoEditAction->trigger(); }) && currentCandidate == oldId,
                 "restored candidate scores, heatmap, original choice, undo and redo"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    auto *again = ui->candidateList->item(ui->candidateList->currentRow() == 0 ? 1 : 0);
    if (!require(again && waitForWork([&] { replaceTile(again); }) && previewCurrent() &&
                 *reopened.previewIds == savedIds && reopened.edits.size() == 1, "replace a tile after restoring"))
    {
        return 1;
    }
    ui->outputPath->setText(secondOutput);
    bool selectionExport = false;
    if (!require(waitForWork([&] { exportDocument(); selectionExport = editorOperation == "export"; }) &&
                 selectionExport && matchesReplacement(secondOutput) && previewCurrent(),
                 "export saved replacement after reopening project"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    const auto editedSnapshot = reopened.preview->snapshotDirectory();
    ui->targetBlend->setValue(0.35);
    if (!require(waitForWork([&] { generatePreview(); }) && previewCurrent() &&
                 reopened.preview->snapshotDirectory() == editedSnapshot && *reopened.previewIds == savedIds,
                 "refresh the direct preview with the portable project blend"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    const auto directOverview = previewOverview(*documents[activeDocument].preview);
    const auto directTile = nativePreviewTile(*documents[activeDocument].preview, {24, 32});
    const auto portableExport = root.filePath("portable");
    ui->outputMode->setCurrentIndex(ui->outputMode->findData("html"));
    ui->outputPath->setText(portableExport);
    const auto manifest = QDir(portableExport).filePath("project.json");
    const auto entry = QDir(portableExport).filePath("index.html");
    if (!require(waitForWork([&] { exportDocument(); }) && QFileInfo::exists(manifest),
                 "export edited selection as a portable project"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    ui->packHtmlZip->setChecked(true);
    ui->zipCompressionLevel->setCurrentIndex(6);
    if (!require(waitForWork([&] { exportDocument(); }) && QFileInfo(portableExport + ".zip").isFile(),
                 "export edited selection as a compressed ZIP next to the HTML directory"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    const auto openPortable = [&](const QString &path)
    {
        bool previewStarted = false;
        const auto finished = waitForWork([&]
        {
            previewStarted = openPath(path) && job.type == Job::PortablePreview && taskDialog->isVisible();
        });
        const auto &document = documents[activeDocument];
        return finished && previewStarted && document.manifest == manifest &&
            QFileInfo(document.target).dir() == QDir(portableExport) && document.view == ViewMode::Result &&
            document.preview && document.preview->size() == QSize(192, 160) && ui->exportPreview->hasImage() &&
            previewOverview(*document.preview) == directOverview &&
            nativePreviewTile(*document.preview, {24, 32}) == directTile &&
            !QFileInfo::exists(document.preview->snapshotDirectory()->filePath("pyramid/index.dzi")) &&
            ui->targetWidth->value() == 96 && ui->targetHeight->value() == 72 &&
            ui->matchWidth->value() == 12 && ui->matchHeight->value() == 16 &&
            ui->tileWidth->value() == 24 && ui->tileHeight->value() == 32 &&
            ui->seedEdit->text() == "1024" && ui->targetBlend->value() == 0.35;
    };
    if (!require(openPortable(entry), "open index.html with saved parameters and automatic preview"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    QDirIterator assetIterator(QDir(portableExport).filePath("assets"), QDir::Files, QDirIterator::Subdirectories);
    const auto materialPath = assetIterator.hasNext() ? assetIterator.next() : QString{};
    const auto missingPath = materialPath + ".missing";
    QTemporaryDir directory(root.filePath("missing-preview-XXXXXX"));
    if (!require(!materialPath.isEmpty() && directory.isValid() && QFile::rename(materialPath, missingPath), "missing material fixture"))
    {
        return 1;
    }
    // The portable-project tests cover damaged bytes. Check cleanup of the desktop preview snapshot here.
    auto request = buildProjectRequest(documents[activeDocument], directory.path(), true);
    mosaicraft::RuntimeContext runtime(false);
    const auto failed = mosaicraft::ProjectService().preview(request, runtime, programMemoryPercent(settings), {320, 240});
    if (!require(!failed.status.ok && !QFileInfo::exists(directory.filePath("materials.bin")) &&
                 QFile::rename(missingPath, materialPath), "failed import removes its snapshot"))
    {
        return 1;
    }
    const auto htmlPreview = nativePreviewTile(*documents[activeDocument].preview, {24, 32});
    ui->targetModeButton->click();
    if (!require(canvasScene->sceneRect().size() == QSizeF(960, 720), "portable project retains the original target"))
    {
        return 1;
    }
    closeDocument(activeDocument);
    if (!require(openPortable(manifest) &&
                 nativePreviewTile(*documents[activeDocument].preview, {24, 32}) == htmlPreview,
                 "open project.json with the same preview and parameters"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    const auto portableFile = root.filePath("portable.mscproj");
    documents[activeDocument].file = portableFile;
    if (!require(saveDocument(activeDocument, false), "save portable desktop snapshot")) return 1;
    closeDocument(activeDocument);
    bool portableSnapshot = false;
    if (!require(waitForWork([&] { portableSnapshot = openPath(portableFile) && editorOperation == "snapshot"; }) &&
                 portableSnapshot && documents[activeDocument].preview && documents[activeDocument].preview->raster &&
                 documents[activeDocument].manifest == manifest &&
                 nativePreviewTile(*documents[activeDocument].preview, {24, 32}) == htmlPreview,
                 "portable desktop snapshot uses the manifest and loads its materials on demand"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    if (!require(ui->seedEdit->isReadOnly() && ui->seedEdit->text() == "1024" &&
                 !buildProjectRequest(documents[activeDocument], portableExport, false).config.seed &&
                 !buildProjectRequest(documents[activeDocument], portableExport, true).config.seed,
                 "portable seed is read-only and never submitted as a render override"))
    {
        return 1;
    }
    ui->outputMode->setCurrentIndex(ui->outputMode->findData("html"));
    ui->packHtmlZip->setChecked(true);
    ui->outputPath->setText(root.filePath("repacked"));
    if (!require(htmlZipLevel() == 0 && waitForWork([&] { exportDocument(); }) &&
                 QFileInfo(root.filePath("repacked.zip")).isFile(), "re-export a portable project as a stored ZIP"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    ui->tileWidth->setValue(260);
    if (!require(waitForWork([&] { generatePreview(); }) && documents[activeDocument].preview &&
                 documents[activeDocument].preview->size() == QSize(2080, 160), "original-size portable preview"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    for (auto &document : documents)
    {
        document.dirty = false;
    }
    if (!require(waitForWork([&] { showLibraryWindow(); }) && libraryWindow->isVisible(),
                 "library window is open when the main window starts closing"))
    {
        return 1;
    }
    const auto libraryBeforeClose = activeLibrary();
    QElapsedTimer closeTime;
    QString canceledPreviewPath;
    if (!require(waitForWork([&]
    {
                     generatePreview();
                     if (pendingPreview)
                     {
                         canceledPreviewPath = pendingPreview->path();
                     }
                     closeTime.start();
                     if (auto captionClose = findChild<QToolButton *>("captionClose"))
                     {
                         captionClose->click();
                     }
                     else
                     {
                         close();
                     }
                 }) && !canceledPreviewPath.isEmpty() && !isVisible() && !libraryWindow->isVisible() &&
                 closeTime.elapsed() < 5000 &&
                 !jobTask && !editorTask && !startupTask &&
                 !QFileInfo::exists(canceledPreviewPath) && activeLibrary() == libraryBeforeClose,
                 "window closes promptly during preview and cleans up in-process work"))
    {
        return 1;
    }
    return 0;
}
