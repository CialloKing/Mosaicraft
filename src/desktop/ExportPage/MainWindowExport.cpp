#include "MainWindow.h"

#include "ImagePreviewView.h"
#include "LibraryLocation.h"
#include "PreviewImage.h"
#include "ui_MainWindow.h"

#include <QDesktopServices>
#include <QClipboard>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QImage>
#include <QLocale>
#include <QMessageBox>
#include <QSettings>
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

void MainWindow::setupExport()
{
    ui->exportSplitter->setStretchFactor(1, 1);
    ui->exportSplitter->setSizes({355, 1050});
    ui->exportRightSplitter->setStretchFactor(0, 1);
    for (auto label : {ui->summaryLibrary, ui->summaryState})
    {
        label->setTextFormat(Qt::PlainText);
    }
    ui->exportRightSplitter->setSizes({height(), ui->exportDetailsPanel->sizeHint().height()});
    initializeCombo(ui->outputMode, {"image", "html", "deepzoom", "tiles", "html-zip"});
    initializeCombo(ui->outputFormat, {"png", "jpg", "webp", "tiff", "jxl", "avif"});
    initializeCombo(ui->writeMode, {"auto", "stream", "batch"});

    fields += {ui->outputMode,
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
    connect(ui->avifOptionsButton, &QPushButton::clicked, this, &MainWindow::showAvifOptions);
    connect(ui->outputPlanButton, &QPushButton::clicked, this, &MainWindow::showOutputPlan);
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
    else if (mode == "html-zip")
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
    const bool archive = ui->outputMode->currentData().toString() == "html-zip";
    const auto destination = QFileDialog::getSaveFileName(this, image ? tr("保存成品图片")
        : archive ? tr("保存 HTML ZIP 工程") : tr("指定输出目录名称"),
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
    const bool html = mode == "html" || mode == "html-zip";
    const auto document = activeDocument >= 0 ? &documents[activeDocument] : nullptr;
    const bool portable = document && !document->manifest.isEmpty();
    const auto format = ui->outputFormat->currentData().toString();
    const bool fixedWriter = image && mosaicraft::detail::isSingleImageOnlyFormat(format.toStdString());
    const bool quality = !html && (!image || format == "jpg" || format == "webp" || fixedWriter);
    const bool png = image && format == "png";
    const bool jxl = image && format == "jxl";
    ui->encodingCard->setVisible(!html);
    ui->formatLabel->setVisible(image);
    ui->outputFormat->setVisible(image);
    ui->qualityLabel->setVisible(quality);
    ui->qualityLabel->setText(format == "avif" ? tr("AVIF 继承质量") : fixedWriter ? tr("质量（100 为无损）")
        : image && format == "webp" ? tr("WebP 质量") : tr("JPEG 质量"));
    ui->outputQuality->setVisible(quality);
    ui->pngLabel->setVisible(png);
    ui->outputPng->setVisible(png);
    ui->jxlEffortLabel->setVisible(jxl);
    ui->outputJxlEffort->setVisible(jxl);
    ui->writeModeLabel->setVisible(image);
    ui->writeMode->setVisible(image);
    ui->avifOptionsButton->setVisible(image && format == "avif");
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
    config.outputMode = preview ? OutputMode::Image
        : mode == "html-zip" ? OutputMode::Html : parseOutputMode(mode.toStdString());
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
    const auto seed = ui->seedEdit->text();
    if (!seed.isEmpty())
    {
        config.seed = static_cast<uint32_t>(seed.toULongLong());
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
    config.outputMode = preview ? OutputMode::DeepZoom
        : mode == "html-zip" ? OutputMode::Html : parseOutputMode(mode.toStdString());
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

void MainWindow::showAvifOptions()
{
    QDialog dialog(this);
    dialog.setWindowTitle(tr("AVIF 编码设置"));
    auto *form = new QFormLayout(&dialog);
    const auto spin = [&](const QString &label, int value, int minimum, int maximum, const QString &special = {})
    {
        auto *input = new QSpinBox(&dialog);
        input->setRange(minimum, maximum);
        input->setSpecialValueText(special);
        input->setValue(value);
        form->addRow(label, input);
        return input;
    };
    const auto combo = [&](const QString &label, const QString &value, const QStringList &items)
    {
        auto *input = new QComboBox(&dialog);
        input->addItems(items);
        input->setCurrentText(value);
        form->addRow(label, input);
        return input;
    };
    auto *quality = spin(tr("质量"), int(avifOptions.quality), -1, 100, tr("继承通用质量"));
    auto *speed = spin(tr("编码速度"), int(avifOptions.speed), 0, 10);
    auto *depth = combo(tr("位深"), QString::number(avifOptions.depth), {"8", "10", "12"});
    auto *lossless = new QCheckBox(&dialog);
    lossless->setChecked(avifOptions.lossless);
    form->addRow(tr("RGB 像素级无损"), lossless);
    auto *chroma = combo(tr("色度采样"), QString::fromStdString(avifOptions.chroma), {"auto", "420", "422", "444"});
    auto *grid = combo(tr("Grid"), QString::fromStdString(avifOptions.grid), {"auto", "on", "off"});
    auto *codec = combo(tr("编码器"), QString::fromStdString(avifOptions.codec), {"auto", "aom", "svt", "rav1e"});
    auto *range = combo(tr("色彩范围"), QString::fromStdString(avifOptions.range), {"auto", "full", "limited"});
    auto *matrix = combo(tr("色彩矩阵"), QString::fromStdString(avifOptions.matrix), {"auto", "bt601", "bt709", "identity"});
    auto *tileWidth = spin(tr("块宽"), int(avifOptions.tileWidth), 0, 8192, tr("自动"));
    auto *tileHeight = spin(tr("块高"), int(avifOptions.tileHeight), 0, 8192, tr("自动"));
    auto *workers = spin(tr("并发块数"), int(avifOptions.workers), 0, 256, tr("自动"));
    auto *threadsPerWorker = spin(tr("每块线程数"), int(avifOptions.threadsPerWorker), 0, 256, tr("自动"));
    auto *tileRowsLog2 = spin(tr("AV1 内部行 log₂"), int(avifOptions.tileRowsLog2), -1, 6, tr("自动"));
    auto *tileColsLog2 = spin(tr("AV1 内部列 log₂"), int(avifOptions.tileColsLog2), -1, 6, tr("自动"));
    auto *memoryMiB = spin(tr("写出预算 MiB"), int(avifOptions.memoryMiB), 0, 2147483647, tr("自动"));
    for (int index = codec->count() - 1; index > 0; --index)
    {
        if (!mosaicraft::avifEncoderAvailable(codec->itemText(index).toStdString()))
        {
            codec->removeItem(index);
        }
    }
    const auto read = [&]()
    {
        mosaicraft::AvifEncodingOptions result;
        result.quality = quality->value();
        result.speed = speed->value();
        result.depth = depth->currentText().toInt();
        result.lossless = lossless->isChecked();
        result.chroma = chroma->currentText().toStdString();
        result.grid = grid->currentText().toStdString();
        result.codec = codec->currentText().toStdString();
        result.range = range->currentText().toStdString();
        result.matrix = matrix->currentText().toStdString();
        result.tileWidth = tileWidth->value();
        result.tileHeight = tileHeight->value();
        result.workers = workers->value();
        result.threadsPerWorker = threadsPerWorker->value();
        result.tileRowsLog2 = tileRowsLog2->value();
        result.tileColsLog2 = tileColsLog2->value();
        result.memoryMiB = memoryMiB->value();
        return result;
    };
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    auto *copy = buttons->addButton(tr("复制 CLI 参数"), QDialogButtonBox::ActionRole);
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(copy, &QPushButton::clicked, &dialog, [&]
    {
        const auto value = read();
        const mosaicraft::AvifEncodingOptions defaults;
        QString command = "--format avif --write-mode " + ui->writeMode->currentData().toString() +
                          " --quality " + QString::number(ui->outputQuality->value());
        if (value.quality != defaults.quality)
        {
            command += " --avif-quality " + QString::number(value.quality);
        }
        if (value.speed != defaults.speed)
        {
            command += " --avif-speed " + QString::number(value.speed);
        }
        if (value.depth != defaults.depth)
        {
            command += " --avif-depth " + QString::number(value.depth);
        }
        if (value.lossless)
        {
            command += " --avif-lossless";
        }
        if (value.chroma != defaults.chroma)
        {
            command += " --avif-chroma " + QString::fromStdString(value.chroma);
        }
        if (value.grid != defaults.grid)
        {
            command += " --avif-grid " + QString::fromStdString(value.grid);
        }
        if (value.codec != defaults.codec)
        {
            command += " --avif-codec " + QString::fromStdString(value.codec);
        }
        if (value.range != defaults.range)
        {
            command += " --avif-range " + QString::fromStdString(value.range);
        }
        if (value.matrix != defaults.matrix)
        {
            command += " --avif-matrix " + QString::fromStdString(value.matrix);
        }
        if (value.tileWidth != defaults.tileWidth)
        {
            command += " --avif-tile-width " + QString::number(value.tileWidth);
        }
        if (value.tileHeight != defaults.tileHeight)
        {
            command += " --avif-tile-height " + QString::number(value.tileHeight);
        }
        if (value.workers != defaults.workers)
        {
            command += " --avif-workers " + QString::number(value.workers);
        }
        if (value.threadsPerWorker != defaults.threadsPerWorker)
        {
            command += " --avif-threads-per-worker " + QString::number(value.threadsPerWorker);
        }
        if (value.tileRowsLog2 != defaults.tileRowsLog2)
        {
            command += " --avif-tile-rows-log2 " + QString::number(value.tileRowsLog2);
        }
        if (value.tileColsLog2 != defaults.tileColsLog2)
        {
            command += " --avif-tile-cols-log2 " + QString::number(value.tileColsLog2);
        }
        if (value.memoryMiB != defaults.memoryMiB)
        {
            command += " --avif-memory-mib " + QString::number(value.memoryMiB);
        }
        QApplication::clipboard()->setText(command);
    });
    if (dialog.exec() == QDialog::Accepted)
    {
        avifOptions = read();
    }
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
        else if (config.outputFormat == "jpg" || config.outputFormat == "webp" ||
                 mosaicraft::detail::isSingleImageOnlyFormat(config.outputFormat))
        {
            config.jpegQuality = ui->outputQuality->value();
        }
    }
    else if (config.outputMode != OutputMode::Html)
    {
        config.jpegQuality = ui->outputQuality->value();
    }
}

QString MainWindow::outputDestination() const
{
    auto destination = ui->outputPath->text().trimmed();
    destination = QFileInfo(destination.isEmpty() ? suggestedOutput() : destination).absoluteFilePath();
    if (ui->outputMode->currentData().toString() == "html-zip" && !destination.endsWith(".zip", Qt::CaseInsensitive))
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
    if (document.manifest.isEmpty() && !seed.isEmpty() && seed.toULongLong() > 4294967295ULL)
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
        const bool zip = ui->outputMode->currentData().toString() == "html-zip";
        startEditorTask("export", [request, zip](auto &session, auto &runtime)
        {
            runtime.requestOutputPreview();
            if (zip)
            {
                return runDesktopHtmlArchive(request.outputPath, request.overwrite,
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
