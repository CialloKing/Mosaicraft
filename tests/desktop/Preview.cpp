#include "DesktopSmokeWindow.h"
#include "canvas/PreviewImage.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/image/ImageCache.h"
#include "core/mosaic/MosaicSelection.h"
#include "ui_MainWindow.h"

#include <QApplication>
#include <QDialog>
#include <QFile>
#include <QGraphicsItem>
#include <QGraphicsScene>
#include <QLineF>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QSignalBlocker>
#include <QTemporaryDir>
#include <QTimer>
#include <QWheelEvent>

int DesktopSmokeWindow::preview()
{
    if (!prepareLibrary())
    {
        return 1;
    }
    const auto firstLibrary = activeLibrary();
    const auto bitmap = QDir(managed.source).filePath("source.bmp");
    ui->targetWidth->setValue(1598);
    const bool matchLocked = ui->matchLock->isChecked();
    ui->matchLock->setChecked(false);
    ui->matchWidth->setValue(200);
    ui->matchHeight->setValue(240);
    ui->lightnessRange->setValue(255);
    ui->reusePenalty->setValue(0.01);
    ui->outputMode->setCurrentIndex(ui->outputMode->findData("image"));
    ui->tileWidth->setValue(260);
    if (!require(waitForWork([&] { generatePreview(); }) && documents[activeDocument].preview &&
                 documents[activeDocument].preview->size() == QSize(2080, 160) &&
                 canvasScene->sceneRect().size() == QSizeF(2080, 160), "original-size editor preview above 1800 pixels"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    ui->compareModeButton->click();
    const auto &reference = documents[activeDocument].reference;
    const auto leftItems = canvasScene->items();
    if (!require(reference.size() == QSize(1600, 1200) && reference.pixel(1599, 300) == reference.pixel(1596, 300) &&
                 reference.pixel(1598, 300) == reference.pixel(1597, 300) &&
                 leftItems.size() == 1 && leftItems.front()->boundingRect().size() == QSizeF(reference.size()),
                 "compare canvas uses full-resolution pixels including the reflected edge"))
    {
        return 1;
    }
    ui->resultModeButton->click();
    auto previousPreview = documents[activeDocument].preview;
    // The direct pixel probe owns the demand while it pumps the event loop.
    ui->canvasViews->setUpdatesEnabled(false);
    previousPreview->setCacheLimitKiB(1024);
    const auto originalTile = nativePreviewTile(*previousPreview, {260, 32});
    ui->canvasViews->setUpdatesEnabled(true);
    refreshLibraryPage(managed.id);
    if (!require(previewCurrent() && makeFixture(3, {320, 240}).save(bitmap) &&
                 waitForWork([&] { showLibraryWindow(); }) &&
                 waitForWork([&] { syncLibrary(); }) && activeLibrary() != firstLibrary &&
                 documentLibrary(documents[activeDocument]) == activeLibrary() &&
                 documents[activeDocument].preview == previousPreview && !previewCurrent(),
                 "managed sync preserves visible pixels and invalidates the old preview session"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    ui->canvasViews->setUpdatesEnabled(false);
    previousPreview->setCacheLimitKiB(0);
    const bool evictedDetail = previousPreview->cachedKiB() == 0;
    const auto restoredDetail = nativePreviewTile(*previousPreview, {260, 32});
    ui->canvasViews->setUpdatesEnabled(true);
    if (!require(!originalTile.isNull() && evictedDetail && restoredDetail == originalTile,
                 "evicted detail retains its original pixels after the old library was removed"))
    {
        return 1;
    }
    libraryWindow->close();
    ui->targetWidth->setValue(96);
    ui->matchWidth->setValue(12);
    ui->matchHeight->setValue(16);
    ui->matchLock->setChecked(matchLocked);
    ui->tileWidth->setValue(24);
    bool overviewProgress = false;
    const auto overviewConnection = connect(taskProgress, &QProgressBar::valueChanged, this, [&](int value)
    {
        overviewProgress |= taskMessage->text().endsWith(progressStageLabel("composing_preview")) &&
                            taskProgress->maximum() == 100 && value == 100 &&
                            taskProgressPercent->text() == "100%" &&
                            taskCounts->text().contains("40 / 40");
    });
    const bool previewGenerated = waitForWork([&] { generatePreview(); });
    disconnect(overviewConnection);
    if (!require(previewGenerated && previewCurrent() && overviewProgress &&
                 documents[activeDocument].previewGrid == QSize(8, 5) && documents[activeDocument].preview,
                 "editor preview selection and determinate composition progress"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    {
        const auto &document = documents[activeDocument];
        const auto original = document.preview;
        const auto snapshot = original->snapshotDirectory();
        ui->targetBlend->setValue(0.35);
        if (!require(waitForWork([&] { generatePreview(); }) && previewCurrent() && document.preview != original &&
                     document.preview->snapshotDirectory() == snapshot, "overlay-only preview reuses committed selection and snapshot"))
        {
            return 1;
        }
        // 直接离屏绘制用自己的视口，测试时避免窗口重绘抢占该视口。
        ui->canvasViews->setUpdatesEnabled(false);
        const auto blended = nativePreviewTile(*document.preview, {24, 32});
        const auto unblended = nativePreviewTile(*original, {24, 32});
        ui->canvasViews->setUpdatesEnabled(true);
        if (!require(!blended.isNull() && !unblended.isNull() && blended != unblended, "reused selection renders the new blend"))
        {
            return 1;
        }
        ui->targetBlend->setValue(0);
        ui->tileWidth->setValue(30);
        if (!require(waitForWork([&] { generatePreview(); }) && previewCurrent() &&
                     document.preview->size() == QSize(240, 160) &&
                     document.preview->snapshotDirectory() == snapshot, "output resize reuses selection and updates the canvas"))
        {
            return 1;
        }
        ui->tileWidth->setValue(24);
        if (!require(waitForWork([&] { generatePreview(); }) && previewCurrent() &&
                     document.preview->snapshotDirectory() == snapshot, "restoring tile size keeps the same snapshot"))
        {
            return 1;
        }

        mosaicraft::EditorSession session;
        const auto initial = std::make_shared<QTemporaryDir>(root.filePath("initial-preview-XXXXXX"));
        QTemporaryDir retry(root.filePath("retry-preview-XXXXXX"));
        QTemporaryDir parallelFiles(root.filePath("parallel-preview-XXXXXX"));
        mosaicraft::EditorPreviewRequest input;
        input.mosaic = *document.previewRequest;
        input.mosaic.config.threads = 1;
        input.mosaic.config.seed = 1024;
        input.document = document.id;
        input.snapshot = initial->path().toStdU16String();
        mosaicraft::RuntimeContext first(false);
        const auto accepted = session.preview(input, first);
        const auto savedIds = session.selection().imageIds;
        if (!require(accepted.status.ok && !savedIds.empty() && retry.isValid(), "committed preview fixture"))
        {
            return 1;
        }
        const QSize nativeSize(accepted.tileWidth, accepted.tileHeight);
        const auto seeded = PreviewImage::openMosaic(initial, {accepted.columns, accepted.rows},
            nativeSize, QPixmap::fromImage(displayPixels(accepted.overview)), accepted.raster, accepted.cells,
            accepted.tiles, accepted.detailTiles);
        if (!require(seeded && accepted.detailTiles && seeded->cachedKiB() > 0 && accepted.detailTiles->cachedBytes() > 0,
                     "overview transfers native pixels into the canvas cache once"))
        {
            return 1;
        }
        seeded->setPrefetchPaused(true);
        // The live canvas can otherwise reclaim the shared loader during the offscreen event loop.
        ui->canvasViews->setUpdatesEnabled(false);
        ui->compareImageView->setUpdatesEnabled(false);
        const auto warm = nativePreviewTile(*seeded, nativeSize);
        const auto warmJobs = seeded->detailJobsStarted;
        if (accepted.raster->canSpillMaterials())
        {
            const std::atomic_bool stopped{true};
            const auto before = mosaicraft::editorSnapshotResidentBytes();
            if (!require(accepted.raster->spillMaterials(SIZE_MAX, &stopped) == 0 &&
                         mosaicraft::editorSnapshotResidentBytes() == before &&
                         accepted.raster->spillMaterials(SIZE_MAX) > 0 &&
                         mosaicraft::editorSnapshotResidentBytes() < before &&
                         std::filesystem::is_regular_file(accepted.raster->file),
                         "canceled snapshot spill preserves bytes and committed spill frees them"))
            {
                return 1;
            }
        }
        seeded->setCacheLimitKiB(0);
        seeded->releaseViewport(nullptr);
        const auto cleared = seeded->cachedKiB();
        const auto reloaded = nativePreviewTile(*seeded, nativeSize);
        ui->canvasViews->setUpdatesEnabled(true);
        ui->compareImageView->setUpdatesEnabled(true);
        if (!require(!warm.isNull() && cleared == 0 &&
                     reloaded == warm && seeded->detailJobsStarted == warmJobs + 1,
                     "overview detail needs no decode until evicted and reloads identical pixels at zero budget"))
        {
            qWarning("snapshot reload diagnostics: warm=%d, reloaded=%d, same=%d, cleared=%lld, jobs=%llu+%llu",
                     !warm.isNull(), !reloaded.isNull(), reloaded == warm, qlonglong(cleared),
                     qulonglong(warmJobs), qulonglong(seeded->detailJobsStarted - warmJobs));
            return 1;
        }

        // Cancel after matching has repurposed the workspace and before the new snapshot can publish.
        std::atomic_bool canceled{false};
        mosaicraft::RuntimeContext rematch(false, [&](const std::string &stage)
        {
            if (stage == "writing_preview")
            {
                canceled = true;
            }
        }, {}, &canceled);
        auto changed = input;
        changed.snapshot = retry.path().toStdU16String();
        changed.mosaic.config.labWeight += 0.05;
        try
        {
            session.preview(std::move(changed), rematch);
        }
        catch (const std::runtime_error &)
        {
            // The task worker normally turns cancellation into a failed result.
        }
        bool enteredMatching = false;
        mosaicraft::RuntimeContext render(false, [&](const std::string &stage)
        {
            enteredMatching |= stage != "composing_preview";
        });
        input.mosaic.config.overlayStrength = 0.35;
        const auto rendered = session.preview(input, render);
        if (!require(canceled && rematch.snapshot().diagnostic.code == "task_canceled" && rendered.status.ok &&
                     rendered.reusedSelection && !enteredMatching && rendered.snapshot == accepted.snapshot &&
                     rendered.detailTiles && rendered.detailTiles->cachedBytes() > 0 && session.selection().imageIds == savedIds,
                     "render-only retry seeds unmixed detail and uses the selection committed before cancellation"))
        {
            return 1;
        }

        mosaicraft::EditorSession parallelSession;
        input.mosaic.config.threads = 4;
        input.snapshot = parallelFiles.path().toStdU16String();
        for (const auto *serial : {&accepted, &rendered})
        {
            input.mosaic.config.overlayStrength = serial->raster->overlay;
            mosaicraft::RuntimeContext parallelRuntime(false);
            const auto parallel = parallelSession.preview(input, parallelRuntime);
            if (!require(parallel.status.ok && parallelSession.selection().imageIds == savedIds &&
                         parallel.overview->size() == serial->overview->size() &&
                         cv::norm(*parallel.overview, *serial->overview, cv::NORM_INF) == 0,
                         "parallel overview pixels match single-threaded composition with and without overlay"))
            {
                return 1;
            }
            if (parallel.raster->canSpillMaterials() && !std::filesystem::exists(parallel.raster->file))
            {
                const auto selected = std::find_if(parallel.cells.begin(), parallel.cells.end(), [](const auto id)
                {
                    return id != 0;
                });
                if (!require(selected != parallel.cells.end(), "snapshot spill test has a selected tile"))
                {
                    return 1;
                }
                const auto key = *selected;
                mosaicraft::ImageCache uncached(0);
                const auto position = size_t(selected - parallel.cells.begin());
                const auto pixels = parallel.raster->load(parallel.tiles[key], key, position, uncached);
                const bool blocked = std::filesystem::create_directory(parallel.raster->file);
                const auto spilled = parallel.raster->spillMaterials(SIZE_MAX);
                std::filesystem::remove(parallel.raster->file);
                const auto restored = parallel.raster->load(parallel.tiles[key], key, position, uncached);
                if (!require(blocked && spilled == 0 && pixels && restored &&
                             cv::norm(*pixels, *restored, cv::NORM_INF) == 0,
                             "snapshot remains readable after failed spill"))
                {
                    return 1;
                }
            }
        }
    }
    // 严格的小预算可复现多标签页的回收，不依赖测试机器的空闲内存。
    {
        // The automatic budget must not replace the explicit test budget while the probe loads tiles.
        const QSignalBlocker memoryTimer(findChild<QTimer *>("previewMemoryTimer"));
        auto &old = *previousPreview;
        auto &current = *documents[activeDocument].preview;
        auto *const views = ui->canvasViews;
        views->setUpdatesEnabled(false);
        // 先准备后台贴图，再登记后台标签，避免内存定时器按空缓存压缩预算。
        old.setCacheLimitKiB(1024);
        const auto oldPixels = nativePreviewTile(old, {260, 32});
        Document background;
        background.preview = std::move(previousPreview);
        documents.append(std::move(background));
        // 两个素材最多只需两张 24×32 RGB32 贴图，而不是按全部 40 格预算。
        const auto currentLimit = current.setCacheLimitKiB(1024);
        const auto pixels = nativePreviewTile(current, {24, 32});
        const bool warmed = !oldPixels.isNull() && !pixels.isNull() && old.cachedKiB() > 3 &&
                            current.cachedKiB() > 0 && currentLimit <= 6;
        distributePreviewMemory(12);
        const bool activeRetained = old.cachedKiB() == 0 && current.cachedKiB() > 0 && current.cachedKiB() <= 12;
        distributePreviewMemory(0);
        const bool evicted = current.cachedKiB() == 0;
        const auto restored = nativePreviewTile(current, {24, 32});
        documents.removeLast();
        refreshPreviewMemory();
        views->setUpdatesEnabled(true);
        if (!require(warmed && activeRetained && evicted && restored == pixels,
                     "shared preview budget protects active tiles and evicts without changing pixels"))
        {
            return 1;
        }
    }
    const auto left = ui->editorImageView;
    ui->targetModeButton->click();
    QApplication::processEvents();
    const auto targetArea = canvasScene->sceneRect();
    const auto targetFitScale = zoom;
    ui->resultModeButton->click();
    QApplication::processEvents();
    const auto resultArea = canvasScene->sceneRect();
    const auto resultFitScale = zoom;
    const auto centerMatches = [left](const QRectF &area)
    {
        const auto point = area.topLeft() + QPointF(area.width() * 0.63, area.height() * 0.41);
        return (left->mapFromScene(point) - left->viewport()->rect().center()).manhattanLength() <= 3;
    };
    canvasCenter = resultArea.topLeft() + QPointF(resultArea.width() * 0.63, resultArea.height() * 0.41);
    setZoom(resultFitScale * 1.5, false);
    ui->targetModeButton->click();
    QApplication::processEvents();
    const bool preservedTarget = !fitView && qFuzzyCompare(left->transform().m11(), targetFitScale * 1.5) &&
                                 centerMatches(targetArea);
    ui->resultModeButton->click();
    QApplication::processEvents();
    if (!require(targetArea.size() != resultArea.size() && preservedTarget && !fitView &&
                 qFuzzyCompare(left->transform().m11(), resultFitScale * 1.5) && centerMatches(resultArea),
                 "target and result retain image-relative zoom and position when switching"))
    {
        return 1;
    }
    auto sizes = ui->editorSplitter->sizes();
    sizes[1] += 60;
    ui->editorSplitter->setSizes(sizes);
    ui->compareModeButton->click();
    QApplication::processEvents();
    const auto panelWidth = ui->inspectorTabs->width();
    const auto compareFit = zoom;
    const auto togglePanel = [this]
    {
        ui->toggleInspectorButton->click();
        // 分栏先重新布局，视口收到 Resize 后才会排队更新缩放与中心点。
        QApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
        QApplication::processEvents();
    };
    togglePanel();
    if (!require(ui->inspectorTabs->isHidden() && ui->toggleInspectorButton->isVisible() &&
                 ui->editorCanvasPanel->width() == ui->editorSplitter->width() && fitView && zoom > compareFit,
                 "hiding the inspector refits the full-width comparison") ||
        !require(capture("06-compare-wide", this), "full-width comparison capture"))
    {
        return 1;
    }
    auto right = ui->compareImageView;
    const QPoint wheelPoint = right->viewport()->rect().center() + QPoint(20, 12);
    QWheelEvent wheel(wheelPoint, right->viewport()->mapToGlobal(wheelPoint), {}, {0, 120}, Qt::NoButton,
                      Qt::NoModifier, Qt::NoScrollPhase, false);
    QApplication::sendEvent(right->viewport(), &wheel);
    const auto centersAlign = [&]
    {
        return QLineF(left->mapToScene(left->viewport()->rect().center()), right->mapToScene(right->viewport()->rect().center())).length() < 2.0;
    };
    if (!require(right->isVisible() && left->transform() == right->transform() && centersAlign(), "synchronized compare zoom"))
    {
        return 1;
    }
    const auto originalCenter = canvasCenter;
    const auto dragFrom = left->viewport()->rect().center();
    const auto dragTo = dragFrom + QPoint(45, 22);
    QMouseEvent press(QEvent::MouseButtonPress, dragFrom, left->viewport()->mapToGlobal(dragFrom),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent move(QEvent::MouseMove, dragTo, left->viewport()->mapToGlobal(dragTo),
                     Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent release(QEvent::MouseButtonRelease, dragTo, left->viewport()->mapToGlobal(dragTo),
                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(left->viewport(), &press);
    QApplication::sendEvent(left->viewport(), &move);
    QApplication::sendEvent(left->viewport(), &release);
    if (!require(canvasCenter != originalCenter && centersAlign(), "synchronized compare pan"))
    {
        return 1;
    }
    const auto pannedCenter = canvasCenter;
    const auto manualZoom = zoom;
    togglePanel();
    if (!require(ui->inspectorTabs->isVisible() && ui->inspectorTabs->width() == panelWidth &&
                 !fitView && zoom == manualZoom && canvasCenter == pannedCenter && centersAlign(),
                 "restoring the inspector preserves its width and manual comparison view"))
    {
        return 1;
    }
    fitCanvas();
    if (!require(capture("06-compare", this), "compare capture"))
    {
        return 1;
    }
    ui->seedEdit->clear();
    ui->targetBlend->setValue(0.3);
    ui->tileWidth->setValue(300);
    ui->analyzeExport->setChecked(true);
    if (!require(waitForWork([&] { generatePreview(); }) && previewCurrent() &&
                 saveDocument(activeDocument, false), "save a blended preview with an automatic seed"))
    {
        return 1;
    }
    const auto seed = ui->seedEdit->text();
    const auto ids = *documents[activeDocument].previewIds;
    const auto overview = documents[activeDocument].preview->overview.toImage();
    const auto db = activeLibrary();
    closeDocument(activeDocument);
    auto stored = readDesktopProject(project);
    if (!require(stored.preview && stored.imageIds && *stored.imageIds == ids &&
                 stored.preview->seed == seed.toLongLong() && stored.preview->targetBlend == 0.3 &&
                 stored.overview.convertToFormat(overview.format()) == overview,
                 "v2 selection, PNG and effective seed round trip"))
    {
        return 1;
    }
    bool opened = false;
    if (!require(waitForWork([&] { opened = openPath(project) && editorOperation == "snapshot"; }) &&
                 opened && previewCurrent() && ui->seedEdit->text() == seed && !documents[activeDocument].dirty &&
                 documents[activeDocument].preview->size() == QSize(2400, 160) &&
                 !documents[activeDocument].preview->raster->canSpillMaterials() &&
                 !std::filesystem::exists(documents[activeDocument].preview->raster->file) &&
                 *documents[activeDocument].previewIds == ids, "restore without matching or capturing material bytes"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    const auto &restored = documents[activeDocument];
    const auto files = restored.preview->snapshotDirectory();
    ui->targetModeButton->click();
    const bool targetShown = canvasScene->sceneRect().size() == QSizeF(960, 720);
    ui->compareModeButton->click();
    if (!require(targetShown && !compareScene->items().isEmpty() && !restored.reference.isNull() &&
                 !nativePreviewTile(*restored.preview, {300, 32}).isNull(), "restored target, compare and native tile"))
    {
        return 1;
    }
    ui->tileWidth->setValue(32);
    ui->targetBlend->setValue(0.15);
    if (!require(waitForWork([&] { generatePreview(); }) && previewCurrent() && restored.preview->snapshotDirectory() == files &&
                 restored.preview->size() == QSize(256, 160) && *restored.previewIds == ids,
                 "resize and blend a restored selection without rematching"))
    {
        return 1;
    }
    const auto analyzed = root.filePath("snapshot-analysis.png");
    ui->outputPath->setText(analyzed);
    if (!require(waitForWork([&] { exportDocument(); }) && restored.exportSucceeded && previewCurrent() &&
                 QImage(analyzed).size() == QSize(256, 160), "export a restored unedited selection with analysis"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    const auto stale = root.filePath("stale.mscproj");
    documents[activeDocument].file = stale;
    ui->lightnessRange->setValue(123);
    if (!require(!previewCurrent() && saveDocument(activeDocument, false) && !readDesktopProject(stale).preview,
                 "matching changes invalidate the saved snapshot"))
    {
        return 1;
    }
    closeDocument(activeDocument);
    if (!require(openPath(stale) && !busy() && !documents[activeDocument].preview &&
                 ui->lightnessRange->value() == 123, "stale parameters reopen without an obsolete preview"))
    {
        return 1;
    }
    closeDocument(activeDocument);
    const auto overviewOnly = [&](const QString &path)
    {
        bool success = false;
        if (!waitForWork([&] { success = openPath(path); }) || !success) return false;
        const auto &doc = documents[activeDocument];
        const bool fallback = !previewCurrent() && doc.view == ViewMode::Result && doc.preview &&
            !doc.preview->raster && doc.preview->overview.toImage() == overview &&
            ui->canvasViews->isEnabled() && ui->resultModeButton->isEnabled() && ui->exportPreview->hasImage();
        closeDocument(activeDocument);
        return fallback;
    };
    if (!require(QFile::rename(db, db + ".moved") && overviewOnly(project) && QFile::rename(db + ".moved", db),
                 "a missing bound library leaves a usable overview") ||
        !require(QFile::rename(target, target + ".moved") && overviewOnly(project) &&
                 QFile::rename(target + ".moved", target), "a missing target leaves a usable overview"))
    {
        return 1;
    }
    const auto invalid = root.filePath("invalid.mscproj");
    QString error;
    stored.imageIds->front() = INT_MAX;
    if (!require(writeDesktopProject(invalid, stored, error) && overviewOnly(invalid),
                 "an unknown image ID cannot become an editable selection")) return 1;
    stored.preview->grid = {INT_MAX, INT_MAX};
    if (!require(!writeDesktopProject(invalid, stored, error) && readDesktopProject(invalid).preview,
                 "invalid grid rejected before replacing the previous project")) return 1;

    QFile source(project);
    if (!require(source.open(QIODevice::ReadOnly), "read v2 fixture")) return 1;
    auto bytes = source.readAll();
    const auto png = bytes.indexOf(QByteArray::fromHex("89504e470d0a1a0a"));
    if (!require(png > 0, "overview is stored as a PNG")) return 1;
    bytes[png] = 0;
    QFile damaged(invalid);
    const auto writeFixture = [&]
    {
        if (!damaged.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
        const bool ok = damaged.write(bytes) == bytes.size();
        damaged.close();
        return ok;
    };
    if (!require(writeFixture() && readDesktopProject(invalid).damagedPreview &&
                 openPath(invalid) && !busy() && !documents[activeDocument].preview && ui->seedEdit->text() == seed,
                 "a bad snapshot CRC does not prevent opening project.json")) return 1;
    closeDocument(activeDocument);
    bytes.replace("preview/overview.png", "../file/overview.png");
    if (!require(writeFixture() && readDesktopProject(invalid).body.isEmpty(), "reject unsafe ZIP paths")) return 1;
    bytes.chop(64);
    if (!require(writeFixture() && readDesktopProject(invalid).body.isEmpty(), "reject truncated ZIP directory")) return 1;
    return 0;
}
