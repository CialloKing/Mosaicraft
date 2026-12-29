#include "window/MainWindow.h"

#include "app/DesktopTheme.h"
#include "canvas/ImagePreviewView.h"
#include "libraries/LibraryLocation.h"
#include "canvas/PreviewImage.h"
#include "ui_MainWindow.h"

#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QImage>
#include <QLocale>
#include <QMessageBox>
#include <QSettings>
#include <QSignalBlocker>
#include <QTransform>
#include <QUrl>

#include <type_traits>
#include <utility>

namespace
{
void initializeCombo(QComboBox *control, const QStringList &values)
{
    for (int index = 0; index < values.size(); ++index)
    {
        control->setItemData(index, values[index]);
    }
}
}

void MainWindow::setupZipCompression(QComboBox *combo)
{
    combo->addItem(tr("仅归档（不压缩）"), "0");
    for (int level = 1; level <= 9; ++level)
    {
        const auto number = QString::number(level);
        combo->addItem(number, number);
    }
    combo->setItemText(1, tr("1（最快）"));
    combo->setItemText(6, tr("6（均衡）"));
    combo->setItemText(9, tr("9（最高压缩率）"));
}

std::optional<int> MainWindow::htmlZipLevel() const
{
    // 未勾选时导出目录；等级 0 仍须生成 ZIP。
    if (ui->outputMode->currentData() != "html" || !ui->packHtmlZip->isChecked())
    {
        return std::nullopt;
    }
    return ui->zipCompressionLevel->currentData().toInt();
}

void MainWindow::setupExport()
{
    ui->exportSplitter->setStretchFactor(1, 1);
    ui->exportSplitter->setSizes({355, 1085});
    ui->exportRightSplitter->setStretchFactor(0, 1);
    for (auto label : {ui->summaryLibrary, ui->summaryState})
    {
        label->setTextFormat(Qt::PlainText);
    }
    ui->exportRightSplitter->setSizes({height(), ui->exportDetailsPanel->sizeHint().height()});
    initializeCombo(ui->outputMode, {"image", "html", "deepzoom", "tiles"});
    setupZipCompression(ui->zipCompressionLevel);
    initializeCombo(ui->outputFormat, {"png", "jpg", "webp", "tiff", "jxl", "avif"});
    initializeCombo(ui->writeMode, {"auto", "stream", "batch"});

    fields += {ui->outputMode, ui->packHtmlZip, ui->zipCompressionLevel,
               ui->outputPath, ui->outputFormat, ui->outputQuality, ui->outputPng, ui->outputJxlEffort,
               ui->writeMode, ui->exportThumbnail,
               ui->allowOverwrite, ui->targetBlend, ui->analyzeExport, ui->benchmarkExport,
               ui->monitorExport};

    auto view = ui->exportPreview;
    connect(ui->exportZoomIn, &QToolButton::clicked, view, &ImagePreviewView::zoomIn);
    connect(ui->exportZoomOut, &QToolButton::clicked, view, &ImagePreviewView::zoomOut);
    connect(ui->exportZoomFit, &QToolButton::clicked, view, &ImagePreviewView::fitImage);
    connect(ui->exportZoomActual, &QToolButton::clicked, view, &ImagePreviewView::actualSize);
    connect(view, &ImagePreviewView::zoomChanged, this, [this](qreal scale) {
        ui->exportZoomLevel->setText(scale > 0 ? QLocale().toString(scale * 100, 'f', scale < 0.1 ? 1 : 0) + "%" : QString{});
    });
    using mosaicraft::AvifGridPolicy;
    ui->avifGridPolicy->addItem(tr("自动（推荐）"), int(AvifGridPolicy::Auto));
    ui->avifGridPolicy->addItem(tr("素材分块优先"), int(AvifGridPolicy::Material));
    ui->avifGridPolicy->addItem(tr("普通大块优先"), int(AvifGridPolicy::Large));
    for (int index = ui->avifCodec->count() - 1; index > 0; --index)
    {
        if (!mosaicraft::avifEncoderAvailable(ui->avifCodec->itemText(index).toStdString()))
        {
            ui->avifCodec->removeItem(index);
        }
    }
    const auto updateAvifChevron = [this]
    {
        const QString iconPath = desktopTheme().scheme().light()
            ? QStringLiteral(":/icons/light/chevron-down.png")
            : QStringLiteral(":/icons/chevron-down.png");
        QPixmap chevron(iconPath);
        if (!ui->avifOptionsToggle->isChecked())
        {
            chevron = chevron.transformed(QTransform().rotate(-90), Qt::SmoothTransformation);
        }
        ui->avifOptionsToggle->setIcon(QIcon(chevron));
    };
    ui->avifOptionsBody->setVisible(false);
    desktopTheme().bind(ui->avifOptionsToggle, updateAvifChevron);
    connect(ui->avifOptionsToggle, &QToolButton::toggled, this, [this, updateAvifChevron](bool expanded)
    {
        ui->avifOptionsBody->setVisible(expanded);
        updateAvifChevron();
    });
    syncAvifControls();
    for (auto *spin : {ui->avifQuality, ui->avifSpeed, ui->avifGridMaxBlocks, ui->avifTileWidth, ui->avifTileHeight,
                       ui->avifWorkers, ui->avifThreadsPerWorker, ui->avifTileRowsLog2,
                       ui->avifTileColsLog2, ui->avifMemoryMiB})
    {
        connect(spin, &QSpinBox::valueChanged, this, &MainWindow::readAvifControls);
    }
    for (auto *combo : {ui->avifDepth, ui->avifChroma, ui->avifGrid, ui->avifGridPolicy,
                        ui->avifCodec, ui->avifRange, ui->avifMatrix})
    {
        connect(combo, &QComboBox::currentIndexChanged, this, &MainWindow::readAvifControls);
    }
    for (auto *check : {ui->avifLossless, ui->avifDeduplicate})
    {
        connect(check, &QCheckBox::toggled, this, &MainWindow::readAvifControls);
    }
    connect(ui->outputPlanButton, &QPushButton::clicked, this, &MainWindow::showOutputPlan);
    connect(ui->packHtmlZip, &QCheckBox::toggled, this, [this](bool zip)
    {
        const auto path = ui->outputPath->text().trimmed();
        if (!path.isEmpty() && path.endsWith(".zip", Qt::CaseInsensitive) != zip)
        {
            // 由复选框的 formChanged 一次保存路径和打包选项。
            const QSignalBlocker blocked(ui->outputPath);
            ui->outputPath->setText(zip ? path + ".zip" : path.chopped(4));
        }
    });
    connect(ui->chooseOutputButton, &QPushButton::clicked, this, &MainWindow::chooseOutput);
    connect(ui->startExportButton, &QPushButton::clicked, this, &MainWindow::exportDocument);
    connect(ui->revealExportButton, &QPushButton::clicked, this, [this] {
        if (activeDocument < 0) return;
        const auto path = documents[activeDocument].outputLocation;
        if (!path.isEmpty())
        {
            const QFileInfo info(path);
            QDesktopServices::openUrl(QUrl::fromLocalFile(info.isDir() ? info.absoluteFilePath() : info.absolutePath()));
        }
    });
}

QString MainWindow::suggestedOutput() const
{
    if (activeDocument < 0) return {};
    const auto &document = documents[activeDocument];
    const QFileInfo origin(document.target);
    auto folder = settings.value("general/outputFolder").toString();
    if (folder.isEmpty())
    {
        folder = origin.isFile() ? origin.absolutePath() : QDir::homePath();
    }
    auto base = origin.completeBaseName();
    base = base.isEmpty() ? QStringLiteral("mosaic") : base + "_mosaic";
    const auto mode = ui->outputMode->currentData().toString();
    if (mode == "image")
    {
        base += "." + ui->outputFormat->currentData().toString();
    }
    else if (htmlZipLevel())
    {
        base += ".zip";
    }
    else if (mode != "html")
    {
        base += "_" + mode;
    }
    return QDir(folder).filePath(base);
}

void MainWindow::chooseOutput()
{
    const auto initial = ui->outputPath->text().isEmpty() ? suggestedOutput() : ui->outputPath->text();
    const bool image = ui->outputMode->currentData().toString() == "image";
    const auto archive = htmlZipLevel();
    const auto destination = QFileDialog::getSaveFileName(this, image ? tr("保存成品图片")
        : archive ? tr("保存 ZIP 工程") : tr("指定输出目录名称"),
        initial, image ? tr("图片 (*.png *.jpg *.jpeg *.webp *.tif *.tiff *.jxl *.avif);;所有文件 (*)")
                       : archive ? tr("ZIP 工程 (*.zip)") : tr("所有文件 (*)"),
        nullptr, QFileDialog::DontConfirmOverwrite);
    if (!destination.isEmpty())
    {
        ui->outputPath->setText(QDir::toNativeSeparators(destination));
    }
}

void MainWindow::updateOutputControls()
{
    const auto mode = ui->outputMode->currentData().toString();
    const bool image = mode == "image";
    const bool html = mode == "html";
    ui->packHtmlZip->setVisible(html);
    ui->exportLocationForm->setRowVisible(ui->zipCompressionLevel, htmlZipLevel().has_value());
    const auto document = activeDocument >= 0 ? &documents[activeDocument] : nullptr;
    const bool portable = document && !document->manifest.isEmpty();
    const auto format = ui->outputFormat->currentData().toString();
    const bool fixedWriter = image && mosaicraft::detail::isSingleImageOnlyFormat(format.toStdString());
    const bool quality = !html && (!image || format == "jpg" || format == "webp" || fixedWriter);
    const bool png = image && format == "png";
    const bool jxl = image && format == "jxl";
    ui->encodingCard->setVisible(!html);
    ui->encodingCardSeparator->setVisible(!html);
    ui->formatLabel->setVisible(image);
    ui->outputFormat->setVisible(image);
    ui->qualityLabel->setVisible(quality);
    if (!outputQualityExplicit)
    {
        const QSignalBlocker blocked(ui->outputQuality);
        ui->outputQuality->setValue(mosaicraft::detail::defaultOutputQuality(image ? format.toStdString() : "jpg"));
    }
    ui->qualityLabel->setText(image && format == "avif" ? tr("AVIF 继承质量") : fixedWriter ? tr("质量（100 为无损）")
        : image && format == "webp" ? tr("WebP 质量") : tr("JPEG 质量"));
    ui->outputQuality->setVisible(quality);
    ui->pngLabel->setVisible(png);
    ui->outputPng->setVisible(png);
    ui->jxlEffortLabel->setVisible(jxl);
    ui->outputJxlEffort->setVisible(jxl);
    ui->writeModeLabel->setVisible(image);
    ui->writeMode->setVisible(image);
    const bool avif = image && format == "avif";
    ui->avifOptionsSeparator->setVisible(avif);
    ui->avifOptionsCard->setVisible(avif);
    ui->exportThumbnail->setVisible(image);
    ui->analyzeExport->setVisible(!portable);
    ui->outputPath->setPlaceholderText(QDir::toNativeSeparators(suggestedOutput()));
    ui->outputPlanButton->setEnabled(!busy() && document && !portable && QFileInfo(document->target).isFile());
    ui->exportControls->setEnabled(!busy() && document && QFileInfo(document->target).isFile());

    const bool preparing = !pendingExport.isEmpty() && editorOperation == "preview";
    const bool exporting = job.type == Job::Export || editorOperation == "export";
    if (preparing || exporting)
    {
        if (closing || (!jobTask && !editorTask))
        {
            ui->exportProgress->setRange(0, 0);
            ui->exportProgressPercent->clear();
            ui->summaryState->setText(closing ? tr("正在结束任务…") :
                                      preparing ? tr("正在生成预览图…") : tr("正在导出作品…"));
        }
    }
    else
    {
        ui->exportElapsed->hide();
        ui->exportProgress->setRange(0, 1);
        ui->exportProgress->setValue(document && document->exportSucceeded ? 1 : 0);
        ui->exportProgressPercent->setText(document && document->exportSucceeded ? QStringLiteral("100%") : QString{});
        ui->summaryState->setText(document && !document->resultMessage.isEmpty()
            ? document->resultMessage.simplified() : tr("等待导出"));
    }
}

void MainWindow::updateSummaries()
{
    const auto unavailable = QStringLiteral("—");
    auto sourceSize = unavailable;
    auto gridSize = unavailable;
    auto canvasSize = unavailable;
    auto libraryName = unavailable;
    if (activeDocument >= 0)
    {
        const auto &document = documents[activeDocument];
        const QLocale locale;
        if (!document.sourceSize.isEmpty())
        {
            sourceSize = tr("%1 × %2 px").arg(locale.toString(document.sourceSize.width()),
                                             locale.toString(document.sourceSize.height()));
        }
        const bool portable = !document.manifest.isEmpty();
        // Partial edge blocks occupy full cells, and portable projects already store the grid.
        const qint64 columns = portable ? document.projectGrid.width()
            : (qint64(ui->targetWidth->value()) + ui->matchWidth->value() - 1) / ui->matchWidth->value();
        const qint64 rows = portable ? document.projectGrid.height()
            : (qint64(ui->targetHeight->value()) + ui->matchHeight->value() - 1) / ui->matchHeight->value();
        if (columns > 0 && rows > 0)
        {
            gridSize = QStringLiteral("%1 × %2").arg(locale.toString(columns), locale.toString(rows));
            canvasSize = tr("%1 × %2 px").arg(locale.toString(columns * ui->tileWidth->value()),
                                             locale.toString(rows * ui->tileHeight->value()));
        }
        const auto library = documentLibraryRoot(document);
        libraryName = portable ? tr("包内素材")
                               : (library.isEmpty() ? tr("未绑定图库") : QDir::toNativeSeparators(library));
    }
    ui->gridSummary->setText(tr("原图 %1 · 网格 %2 · 成品 %3").arg(sourceSize, gridSize, canvasSize));
    ui->summaryCanvas->setText(canvasSize);
    ui->summaryLibrary->setText(libraryName);
}

void MainWindow::refreshExportPreview()
{
    const auto document = activeDocument < 0 ? nullptr : &documents[activeDocument];
    if (document && document->preview) ui->exportPreview->setPreview(document->preview);
    else
    {
        auto image = document ? document->resultThumbnail : QPixmap{};
        if (document && image.isNull())
        {
            image = loadPreviewImage(document->resultImage, {});
        }
        if (document && image.isNull() && !document->resultImage.isEmpty())
            image = loadPreviewImage(document->resultImage, {4096, 4096});
        ui->exportPreview->setImage(image);
    }
    for (auto button : {ui->exportZoomIn, ui->exportZoomOut, ui->exportZoomFit, ui->exportZoomActual})
        button->setEnabled(ui->exportPreview->hasImage());
    ui->revealExportButton->setEnabled(document && !document->outputLocation.isEmpty());
}

mosaicraft::MosaicRequest MainWindow::buildMosaicRequest(const Document &document, const QString &destination,
                                                        bool preview) const
{
    using namespace mosaicraft;
    MosaicRequest request;
    request.inputPath = document.target.toStdString();
    request.outputPath = destination.toStdString();
    const auto library = documentLibrary(document);
    if (!library.isEmpty())
    {
        request.dbPath = QFileInfo(library).absoluteFilePath().toStdString();
    }
    auto &config = request.config;
    const auto mode = ui->outputMode->currentData().toString();
    config.outputMode = preview ? OutputMode::Image : parseOutputMode(mode.toStdString());
    request.atomicOutput = true;
    request.directoryOutput = config.outputMode != OutputMode::Image;
    config.tileW = ui->matchWidth->value();
    config.tileH = ui->matchHeight->value();
    config.outW = ui->targetWidth->value();
    config.outH = ui->targetHeight->value();
    config.candidates = ui->candidates->value();
    config.topNRandom = ui->randomTop->value();
    config.lRange = ui->lightnessRange->value();
    config.neighborWindow = ui->neighborWindow->value();
    config.neighborPenalty = ui->neighborPenalty->value();
    config.usePenalty = ui->reusePenalty->value();
    config.labWeight = ui->labWeight->value();
    config.gridWeight = ui->gridWeight->value();
    config.tinyWeight = ui->tinyWeight->value();
    config.edgeWeight = ui->edgeWeight->value();
    config.lbpWeight = ui->lbpWeight->value();
    config.scoreMode = parseScoreMode(ui->scoreMode->currentData().toString().toStdString());
    config.adaptiveWeights = ui->adaptiveWeights->isChecked();
    config.analyze = ui->analyzeExport->isChecked();
    if (!ui->seedEdit->text().isEmpty())
    {
        config.seed = ui->seedEdit->text().toUInt();
    }
    applyExecutionOptions(config, true);
    config.nativeTileW = ui->tileWidth->value();
    config.nativeTileH = ui->tileHeight->value();
    config.outputTileExplicit = true;
    config.overlayStrength = ui->targetBlend->value();
    if (preview)
    {
        return request;
    }
    request.resourceMonitor = ui->monitorExport->isChecked();
    request.overwrite = ui->allowOverwrite->isChecked();
    applyEncodingOptions(config);
    return request;
}

mosaicraft::ProjectRequest MainWindow::buildProjectRequest(const Document &document, const QString &destination,
                                                          bool preview) const
{
    using namespace mosaicraft;
    ProjectRequest request;
    request.projectPath = document.manifest.toStdString();
    request.outputPath = destination.toStdString();
    auto &config = request.config;
    const auto mode = ui->outputMode->currentData().toString();
    config.outputMode = preview ? OutputMode::DeepZoom : parseOutputMode(mode.toStdString());
    applyExecutionOptions(config, false);
    config.nativeTileW = ui->tileWidth->value();
    config.nativeTileH = ui->tileHeight->value();
    config.outputTileExplicit = true;
    config.overlayStrength = document.options.value("targetBlend").toDouble(ui->targetBlend->value());
    if (!preview)
    {
        applyEncodingOptions(config);
    }
    request.outputTileExplicit = true;
    request.blendExplicit = true;
    request.overwrite = !preview && ui->allowOverwrite->isChecked();
    request.resourceMonitor = ui->monitorExport->isChecked();
    return request;
}

void MainWindow::syncAvifControls()
{
    const auto setSpin = [](QSpinBox *control, int value)
    {
        const QSignalBlocker blocked(control);
        control->setValue(value);
    };
    const auto setText = [](QComboBox *control, const QString &value)
    {
        const QSignalBlocker blocked(control);
        control->setCurrentIndex(qMax(0, control->findText(value)));
    };
    const auto setCheck = [](QCheckBox *control, bool checked)
    {
        const QSignalBlocker blocked(control);
        control->setChecked(checked);
    };
    setSpin(ui->avifQuality, int(avifOptions.quality));
    setSpin(ui->avifSpeed, int(avifOptions.speed));
    setText(ui->avifDepth, QString::number(avifOptions.depth));
    setCheck(ui->avifLossless, avifOptions.lossless);
    setText(ui->avifChroma, QString::fromStdString(avifOptions.chroma));
    setText(ui->avifGrid, QString::fromStdString(avifOptions.grid));
    {
        const QSignalBlocker blocked(ui->avifGridPolicy);
        ui->avifGridPolicy->setCurrentIndex(qMax(0, ui->avifGridPolicy->findData(int(avifOptions.gridPolicy))));
    }
    setSpin(ui->avifGridMaxBlocks, int(avifOptions.maxBlocks));
    setCheck(ui->avifDeduplicate, avifOptions.deduplicate);
    setText(ui->avifCodec, QString::fromStdString(avifOptions.codec));
    setText(ui->avifRange, QString::fromStdString(avifOptions.range));
    setText(ui->avifMatrix, QString::fromStdString(avifOptions.matrix));
    setSpin(ui->avifTileWidth, int(avifOptions.tileWidth));
    setSpin(ui->avifTileHeight, int(avifOptions.tileHeight));
    setSpin(ui->avifWorkers, int(avifOptions.workers));
    setSpin(ui->avifThreadsPerWorker, int(avifOptions.threadsPerWorker));
    setSpin(ui->avifTileRowsLog2, int(avifOptions.tileRowsLog2));
    setSpin(ui->avifTileColsLog2, int(avifOptions.tileColsLog2));
    setSpin(ui->avifMemoryMiB, int(avifOptions.memoryMiB));
}

void MainWindow::readAvifControls()
{
    mosaicraft::AvifEncodingOptions result;
    result.quality = ui->avifQuality->value();
    result.speed = ui->avifSpeed->value();
    result.depth = ui->avifDepth->currentText().toInt();
    result.lossless = ui->avifLossless->isChecked();
    result.chroma = ui->avifChroma->currentText().toStdString();
    result.grid = ui->avifGrid->currentText().toStdString();
    result.gridPolicy = mosaicraft::AvifGridPolicy(ui->avifGridPolicy->currentData().toInt());
    result.maxBlocks = ui->avifGridMaxBlocks->value();
    result.deduplicate = ui->avifDeduplicate->isChecked();
    result.codec = ui->avifCodec->currentText().toStdString();
    result.range = ui->avifRange->currentText().toStdString();
    result.matrix = ui->avifMatrix->currentText().toStdString();
    result.tileWidth = ui->avifTileWidth->value();
    result.tileHeight = ui->avifTileHeight->value();
    result.workers = ui->avifWorkers->value();
    result.threadsPerWorker = ui->avifThreadsPerWorker->value();
    result.tileRowsLog2 = ui->avifTileRowsLog2->value();
    result.tileColsLog2 = ui->avifTileColsLog2->value();
    result.memoryMiB = ui->avifMemoryMiB->value();
    avifOptions = result;
    formChanged();
}

void MainWindow::applyEncodingOptions(mosaicraft::MosaicEngine::Config &config) const
{
    using mosaicraft::OutputMode;
    config.benchmark = ui->benchmarkExport->isChecked();
    if (config.outputMode == OutputMode::Image)
    {
        config.outputFormat = ui->outputFormat->currentData().toString().toStdString();
        config.formatExplicit = !config.outputFormat.empty();
        config.writeMode = ui->writeMode->currentData().toString().toStdString();
        config.generatePreview = ui->exportThumbnail->isChecked();
        if (config.outputFormat == "avif")
        {
            config.avif = avifOptions;
        }
        if (config.outputFormat == "jxl")
        {
            config.jxlEffort = ui->outputJxlEffort->value();
        }
        if (config.outputFormat == "png")
        {
            config.pngCompressionLevel = ui->outputPng->value();
        }
    }
    if (outputQualityExplicit && config.outputMode != OutputMode::Html &&
        (config.outputMode != OutputMode::Image || config.outputFormat == "jpg" || config.outputFormat == "webp" ||
         mosaicraft::detail::isSingleImageOnlyFormat(config.outputFormat)))
    {
        config.jpegQuality = ui->outputQuality->value();
    }
}

QString MainWindow::outputDestination() const
{
    auto destination = ui->outputPath->text().trimmed();
    destination = QFileInfo(destination.isEmpty() ? suggestedOutput() : destination).absoluteFilePath();
    if (htmlZipLevel() && !destination.endsWith(".zip", Qt::CaseInsensitive))
    {
        destination += ".zip";
    }
    return destination;
}

void MainWindow::exportDocument()
{
    if (busy() || activeDocument < 0 || !QFileInfo(documents[activeDocument].target).isFile()) return;
    auto &document = documents[activeDocument];
    if (!ensureDocumentLibrary(document))
    {
        return;
    }
    const auto seed = ui->seedEdit->text();
    if (document.manifest.isEmpty() && (!ui->seedEdit->hasAcceptableInput() || seed.toULongLong() > 4294967295ULL))
    {
        QMessageBox::warning(this, windowTitle(), tr("随机种子需在 0 到 4294967295 之间。"));
        return;
    }
    const auto destination = outputDestination();
    if (ui->allowOverwrite->isChecked() && settings.value("preferences/confirmOverwrite", true).toBool() &&
        QMessageBox::question(this, tr("确认导出"), tr("允许替换最终编码路径上的兼容输出？\n%1").arg(QDir::toNativeSeparators(destination)),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
    {
        return;
    }
    if (!document.edits.isEmpty() && !previewCurrent())
    {
        pendingExport = destination;
        generatePreview();
        if (!busy()) pendingExport.clear();
        return;
    }
    runExport(destination);
}

void MainWindow::runExport(const QString &destination)
{
    const auto &document = documents[activeDocument];
    if (previewCurrent())
    {
        auto request = buildMosaicRequest(document, destination);
        startEditorTask("export", [request, zip = htmlZipLevel()](auto &session, auto &runtime)
        {
            runtime.requestOutputPreview();
            if (zip)
            {
                return runDesktopHtmlArchive(request.outputPath, request.overwrite, *zip,
                    {request.inputPath, QFileInfo(QString::fromStdString(request.dbPath)).absolutePath().toStdString()},
                    runtime, [&](const std::string &html)
                {
                    auto staged = request;
                    staged.outputPath = html;
                    staged.overwrite = false;
                    staged.deferUsageUntilPublication = true;
                    return session.exportSelection(staged, runtime);
                });
            }
            return session.exportSelection(request, runtime);
        }, request);
    }
    else
    {
        runJob(Job::Export, destination);
    }
}

void MainWindow::applyExecutionOptions(mosaicraft::MosaicEngine::Config &config, bool useDevice) const
{
    config.threads = qBound(0, settings.value("preferences/threads", 0).toInt(), 256);
    if (useDevice)
    {
        config.backend = mosaicraft::parseBackend(settings.value("preferences/backend", "auto").toString().toStdString());
        config.device = settings.value("preferences/device", "auto").toString().toStdString();
        if (config.device.empty())
        {
            config.device = "auto";
        }
    }
}

void MainWindow::finishExport(const JobState &completed, bool ok, const mosaicraft::ServiceResult &body)
{
    auto &document = documents[completed.documentIndex];
    document.resultMessage = ok ? tr("导出完成") : tr("导出失败");
    document.exportSucceeded = ok;
    if (ok)
    {
        document.resultImage.clear();
        document.resultThumbnail = {};
        document.outputLocation = completed.destination;
        const auto &runtime = body.runtime;
        if (const auto &pixels = runtime.outputPreview)
        {
            document.resultThumbnail = QPixmap::fromImage(QImage(pixels->data, pixels->cols, pixels->rows,
                static_cast<qsizetype>(pixels->step[0]), QImage::Format_BGR888).copy());
        }
        QString thumbnail;
        for (const auto &artifact : body.runtime.artifacts)
        {
            const auto path = QString::fromStdString(artifact.path);
            if (artifact.kind == "image")
            {
                document.resultImage = path;
                document.outputLocation = path;
            }
            if (artifact.id == "preview")
            {
                thumbnail = path;
            }
        }
        if ((document.resultImage.isEmpty() || mosaicraft::detail::isSingleImageOnlyFormat(runtime.format)) &&
            QFileInfo(thumbnail).isFile())
        {
            document.resultImage = thumbnail;
        }
        document.resultSize = {int(runtime.width), int(runtime.height)};
        const auto backend = QString::fromStdString(runtime.featureBackend);
        const auto device = QString::fromStdString(runtime.computeDevice);
        if (!backend.isEmpty() && backend != "none")
        {
            document.resultMessage += tr(" · 后端 %1").arg(backend);
        }
        if (!device.isEmpty() && device != "none")
        {
            document.resultMessage += " / " + device;
        }
    }
    if (ok && document.resultSize.isValid())
    {
        ui->summaryCanvas->setText(tr("%1 × %2 px（实际）").arg(document.resultSize.width()).arg(document.resultSize.height()));
    }
    if (ok && document.view != ViewMode::Target)
    {
        refreshCanvas();
    }
    refreshExportPreview();
}
