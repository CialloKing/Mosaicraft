#include "CanvasImageItem.h"
#include "DesktopApplication.h"
#include "Dialogs.h"
#include "LibraryLocation.h"
#include "LibraryPage/LibraryDialog.h"
#include "MainWindow.h"
#include "PreviewImage.h"
#include "core/DesktopPreviewMemory.h"
#include "core/ImageCache.h"
#include "core/MosaicSelection.h"
#include "core/ProcessResources.h"
#include "ui_LibraryWindow.h"
#include "ui_MainWindow.h"

#ifdef Q_OS_WIN
#include "WindowsPortableSettings.h"
#include "WindowsProjectAssociation.h"
#endif

#include <QApplication>
#include <QCheckBox>
#include <QCommandLineParser>
#include <QDialogButtonBox>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGraphicsScene>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLineF>
#include <QLinearGradient>
#include <QLabel>
#include <QLocale>
#include <QLockFile>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QSettings>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTimer>
#include <QTableWidget>
#include <QTranslator>
#include <QInputDialog>

#include <cstdio>
#include <QWheelEvent>

namespace
{
QImage renderCanvasSample(const QImage &image, QSize size, bool smooth = false)
{
    QGraphicsScene scene;
    auto item = new CanvasImageItem(QPixmap::fromImage(image), smooth);
    scene.addItem(item);
    scene.setSceneRect(item->boundingRect());
    QImage result(size, QImage::Format_RGB32);
    result.fill(Qt::black);
    QPainter painter(&result);
    scene.render(&painter, QRectF(result.rect()), scene.sceneRect(), Qt::IgnoreAspectRatio);
    return result;
}

QImage nativePreviewTile(PreviewImage &preview, QSize size, QPoint origin = {})
{
    QImage image(size, QImage::Format_RGB32);
    const auto draw = [&]
    {
        image.fill(Qt::black);
        QPainter painter(&image);
        painter.translate(-origin);
        preview.paint(&painter, QRectF(origin, size), 1);
    };
    draw();
    if (preview.detailPending())
    {
        QEventLoop loop;
        QObject::connect(&preview, &PreviewImage::detailSettled, &loop, &QEventLoop::quit);
        QTimer::singleShot(2000, &loop, &QEventLoop::quit);
        loop.exec();
        draw();
        if (preview.detailPending())
        {
            return {};
        }
    }
    return image;
}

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

QImage makeFixture(int index, const QSize &size)
{
    QImage image(size, QImage::Format_RGB32);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.scale(size.width() / 320.0, size.height() / 240.0);
    const int hue = (195 + index * 23) % 360;
    QLinearGradient gradient(0, 0, 320, 240);
    gradient.setColorAt(0, QColor::fromHsl(hue, 100, 37));
    gradient.setColorAt(1, QColor::fromHsl((hue + 45) % 360, 121, 137));
    painter.fillRect(QRect(0, 0, 320, 240), gradient);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor::fromHsl((hue + 118) % 360, 160, 202));
    painter.drawEllipse(QPointF(164 + (index % 4) * 25, 76), 29, 29);
    painter.setBrush(QColor::fromHsl((hue + 14) % 360, 109, 107));
    painter.drawPolygon(QPolygonF{{0, 172}, {69, 113}, {132, 158}, {210, 104}, {320, 161}, {320, 240}, {0, 240}});
    painter.setBrush(QColor::fromHsl(hue, 112, 47));
    painter.drawPolygon(QPolygonF{{0, 207}, {102, 160}, {190, 202}, {262, 145}, {320, 184}, {320, 240}, {0, 240}});
    return image;
}

}

class DesktopSmokeWindow : public MainWindow
{
public:
    using MainWindow::MainWindow;
    int run(const QString &captureDirectory, const QString &backend);
};

int main(int argc, char *argv[])
{
    mosaicraft::configureOpenCvScheduling();
    QApplication app(argc, argv);
    configureDesktopApplication(app);
    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addOption({"smoke-test", "Run the desktop interaction checks (default)."});
    parser.addOption({"smoke-backend", "Exercise a specific preview or inference backend.", "backend"});
    parser.addOption({"capture-dir", "Save UI captures in this directory.", "directory"});
    parser.process(app);

    // Keep settings and task history in the writable smoke workspace on every platform.
    QTemporaryDir scratch(QDir::current().filePath("desktop-settings-XXXXXX"));
    if (!scratch.isValid())
    {
        qCritical() << scratch.errorString();
        return 1;
    }
    QSettings settings(scratch.filePath("smoke.ini"), QSettings::IniFormat);
    QTranslator translator;
    installDesktopLanguage(app, settings, translator);
    DesktopSmokeWindow window(settings);
    window.show();
    return window.run(parser.value("capture-dir"), parser.value("smoke-backend"));
}

int DesktopSmokeWindow::run(const QString &captureDirectory, const QString &backend)
{
    mosaicraft::setDesktopMemoryTestSample({16 * mosaicraft::hostGiB, 12 * mosaicraft::hostGiB});
    const auto require = [](bool passed, const char *label) {
        if (!passed)
        {
            std::fprintf(stderr, "Desktop smoke check failed: %s\n", label);
        }
        return passed;
    };
    const auto scratchPattern = QDir::current().filePath("desktop-smoke-XXXXXX");
    QTemporaryDir scratch(scratchPattern);
    if (!require(scratch.isValid(), "smoke workspace"))
    {
        return 1;
    }
    const QDir root(scratch.path());
    const auto waitUntil = [&](const auto &start, const auto &done)
    {
        QEventLoop wait;
        QTimer poll;
        connect(&poll, &QTimer::timeout, &wait, [&]
        {
            if (auto *message = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            {
                message->reject();
            }
            if (done())
            {
                wait.quit();
            }
        });
        poll.start(25);
        QTimer::singleShot(100000, &wait, &QEventLoop::quit);
        start();
        if (!done())
        {
            wait.exec();
        }
        return done();
    };
    const auto waitForWork = [&](const auto &start)
    {
        return waitUntil(start, [&] { return !busy(); });
    };
    const auto testSmartCrop = [&](const QString &cropDevice, const QString &cropMode, bool managedCrop)
    {
        settings.setValue("preferences/backend", "cpu");
        settings.setValue("preferences/threads", 2);
        const auto name = cropDevice + "-" + cropMode;
        const auto library = root.filePath(name + "-library");
        const auto source = root.filePath(name + "-source");
        const bool dual = cropDevice == "cuda+vulkan";
        const int inferenceCount = dual ? 12 : 1;
        if (!require(QDir().mkpath(source), "smart crop fixture directory"))
        {
            return false;
        }
        for (int i = 0; i < inferenceCount; ++i)
        {
            if (!require(makeFixture(i, {320, 240}).save(QDir(source).filePath(QString("%1.png").arg(i))),
                         "smart crop material fixture"))
            {
                return false;
            }
        }
        // A matching size and format is indexed without running inference.
        if (!dual && !require(makeFixture(9, {180, 320}).save(QDir(source).filePath("matching.png")),
                              "already normalized smart crop fixture"))
        {
            return false;
        }
        QTimer configureDialog;
        connect(&configureDialog, &QTimer::timeout, this, [&]
        {
            auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            auto *crop = dialog ? dialog->findChild<QComboBox *>("libraryCropMode") : nullptr;
            auto *device = dialog ? dialog->findChild<QComboBox *>("libraryCropDevice") : nullptr;
            if (!crop || !device || crop->findData(cropMode) < 0 || device->findData(cropDevice) < 0)
            {
                return;
            }
            configureDialog.stop();
            auto *type = dialog->findChild<QComboBox *>("libraryType");
            type->setCurrentIndex(type->findData(managedCrop));
            dialog->findChild<QLineEdit *>("libraryName")->setText(name);
            dialog->findChild<QLineEdit *>("librarySource")->setText(source);
            dialog->findChild<QLineEdit *>("libraryDirectory")->setText(library);
            crop->setCurrentIndex(crop->findData(cropMode));
            device->setCurrentIndex(device->findData(cropDevice));
            dialog->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save)->click();
        });
        QTimer dialogTimeout;
        dialogTimeout.setSingleShot(true);
        connect(&dialogTimeout, &QTimer::timeout, this, []
        {
            if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                dialog && dialog->findChild<QComboBox *>("libraryCropDevice"))
            {
                dialog->reject();
            }
        });
        configureDialog.start(25);
        dialogTimeout.start(10000);
        if (dual)
        {
            settings.setValue("preferences/threads", 4);
        }
        // Extraction stays on CPU so a successful build checks the selected inference policy independently.
        const auto logStart = logOutput->toPlainText().size();
        const bool built = waitForWork([&] { createLibrary(); });
        settings.setValue("preferences/threads", 2);
        const auto *entry = libraries.findRoot(library);
        const auto database = libraryDatabaseAt(library, managedCrop);
        const auto health = mosaicraft::DatabaseService().health({database.toStdString(), true});
        const auto &report = health.health;
        const auto inference = QRegularExpression("CPU (\\d+).*CUDA (\\d+).*Vulkan (\\d+)")
            .match(logOutput->toPlainText(), logStart);
        const int cpu = inference.captured(1).toInt();
        const int cuda = inference.captured(2).toInt();
        const int vulkan = inference.captured(3).toInt();
        if (!require(built && entry && entry->managed == managedCrop && entry->options.cropMode == cropMode &&
                     entry->options.cropDevice == cropDevice &&
                     health.status.ok && report.total == (dual ? inferenceCount : inferenceCount + 1) &&
                     report.missingFiles == 0 && report.unreadableFiles == 0 &&
                     report.invalidFeatures == 0 && report.corruptImages == 0 && inference.hasMatch() &&
                     (cpu > 0) == (cropDevice == "cpu") && (cuda > 0) == (dual || cropDevice == "cuda") &&
                     (vulkan > 0) == (dual || cropDevice == "vulkan") && cpu + cuda + vulkan == inferenceCount,
                     "new Qt library stores features and uses the selected smart crop devices"))
        {
            qWarning().noquote() << logOutput->toPlainText();
            return false;
        }
        qInfo().noquote() << "Qt smart crop library passed" << name << "with" << report.total
                          << "records and inference counts" << inference.captured(0);
        return true;
    };
    if (backend == "cpu")
    {
        // Keep the package check focused on the Qt dialog and both models.
        return testSmartCrop("cpu", "smart-real", false) && testSmartCrop("cpu", "smart-anime", true) ? 0 : 1;
    }
    if (!captureDirectory.isEmpty() && !require(QDir().mkpath(captureDirectory), "capture directory"))
    {
        return 1;
    }
    const auto capture = [&](const QString &name, QWidget *widget) {
        QApplication::processEvents();
        return captureDirectory.isEmpty() || widget->grab().save(QDir(captureDirectory).filePath(name + ".png"));
    };
    if (!require(!windowIcon().pixmap(32, 32).isNull(), "embedded application icon") ||
        !require(!ui->brandMark->pixmap().isNull(), "workspace application icon"))
    {
        return 1;
    }
    for (const auto *button : {ui->targetModeButton, ui->resultModeButton, ui->compareModeButton, ui->libraryManagementButton})
    {
        if (!require(!button->icon().pixmap(button->iconSize()).isNull(), "embedded editor view icon") ||
            !require(!button->toolTip().isEmpty(), "editor view icon tooltip"))
        {
            return 1;
        }
    }
    if (QApplication::platformName() == QStringLiteral("windows"))
    {
        const auto icon = qobject_cast<QLabel *>(ui->menuBar->cornerWidget(Qt::TopLeftCorner));
        if (!require(icon && !icon->pixmap().isNull() && icon->testAttribute(Qt::WA_TransparentForMouseEvents),
                     "left caption icon with mouse pass-through"))
        {
            return 1;
        }
    }
    if (!require(statusBar()->isHidden() && logWindow->isHidden() && libraryWindow->isHidden(),
                 "background progress and auxiliary windows are hidden by default"))
    {
        return 1;
    }

    QImage checker(2, 2, QImage::Format_RGB32);
    checker.fill(Qt::black);
    checker.setPixelColor(0, 0, Qt::white);
    const auto enlarged = renderCanvasSample(checker, {10, 10});
    for (int y = 0; y < enlarged.height(); ++y)
    {
        for (int x = 0; x < enlarged.width(); ++x)
        {
            if (!require(enlarged.pixel(x, y) == checker.pixel(x / 5, y / 5), "nearest-neighbor enlargement")) return 1;
        }
    }
    const auto gridded = renderCanvasSample(checker, {12, 12});
    if (!require(gridded.pixelColor(2, 2) == Qt::white && gridded.pixelColor(9, 2) == Qt::black &&
                 gridded.pixelColor(6, 2) != Qt::black && gridded.pixelColor(6, 2) != Qt::white,
                 "pixel grid at 600 percent"))
    {
        return 1;
    }
    const auto smooth = renderCanvasSample(checker, {10, 10}, true);
    if (!require(smooth.pixelColor(4, 2).red() > 0 && smooth.pixelColor(4, 2).red() < 255,
                 "smooth image-viewer enlargement")) return 1;
    QImage stripe(4, 4, QImage::Format_RGB32);
    stripe.fill(Qt::black);
    for (int y = 0; y < stripe.height(); ++y) stripe.setPixelColor(0, y, Qt::white);
    const int filtered = renderCanvasSample(stripe, {1, 1}).pixelColor(0, 0).red();
    if (!require(filtered >= 60 && filtered <= 65, "area-filtered reduction"))
    {
        return 1;
    }

    QTranslator english;
    if (!require(english.load(":/i18n/mosaicraft_en.qm") && english.translate("MainWindow", "文件") == "File" &&
                 english.translate("SettingsDialog", "通用设置") == "General" &&
                 english.translate("SettingsDialog", "性能") == "Performance" &&
                 english.translate("MainWindow", "图库管理") == "Manage Libraries" &&
                 english.translate("MainWindow", "图库管理…") == "Manage Libraries…" &&
                 english.translate("LibraryWindow", "图库管理") == "Manage Libraries" &&
                 english.translate("LibraryWindow", "返回图库") == "Back to Libraries",
                 "English translations"))
    {
        return 1;
    }
    {
        // Isolate two cold canvases from the main window's repaint and memory timers.
        const auto snapshot = std::make_shared<QTemporaryDir>(root.filePath("tile-snapshot-XXXXXX"));
        const auto makePreview = [&](const QString &name, QColor color, bool inMemory)
        {
            const auto file = snapshot->filePath(name);
            QImage tile(24, 32, QImage::Format_RGB32);
            tile.fill(color);
            if (!tile.save(file, "PNG"))
            {
                return std::shared_ptr<PreviewImage>{};
            }
            auto raster = std::make_shared<mosaicraft::EditorTileRaster>();
            raster->file = file.toStdU16String();
            raster->width = 24;
            raster->height = 32;
            mosaicraft::EditorTileSpan span{0, uint64_t(QFileInfo(file).size())};
            if (inMemory)
            {
                QFile encoded(file);
                if (!encoded.open(QIODevice::ReadOnly))
                {
                    return std::shared_ptr<PreviewImage>{};
                }
                const auto bytes = encoded.readAll();
                span = mosaicraft::EditorTileSpan::fromMemory(std::vector<uint8_t>(bytes.begin(), bytes.end()));
                raster->file.clear();
            }
            tile.fill(Qt::black);
            return PreviewImage::openMosaic(snapshot, {1, 1}, tile.size(), QPixmap::fromImage(tile), raster,
                                            {1}, {{}, std::move(span)});
        };
        const auto old = makePreview("old.png", Qt::red, false);
        const auto current = makePreview("active.png", Qt::green, true);
        if (!require(old && current, "viewport switch fixtures"))
        {
            return 1;
        }
        bool lateTile = false;
        connect(old.get(), &PreviewImage::tileReady, this, [&] { lateTile = true; });
        {
            QImage frame(24, 32, QImage::Format_RGB32);
            QPainter painter(&frame);
            old->paint(&painter, QRectF(frame.rect()), 1);
        }
        const bool queuedBeforeSwitch = old->detailPending();
        const auto switched = nativePreviewTile(*current, {24, 32});
        if (!require(queuedBeforeSwitch && !old->detailPending() && !lateTile && !switched.isNull() &&
                     switched.pixelColor(0, 0) == Qt::green, "viewport switch discards old detail and repaints active pixels"))
        {
            return 1;
        }

        // Move before processing the worker's GUI callback. Both cells use the same snapshot bytes.
        const auto repeated = PreviewImage::openMosaic(snapshot, {4, 1}, {24, 32}, old->overview, old->raster,
                                                       {1, 1, 1, 1}, old->spans);
        QImage frame(24, 32, QImage::Format_RGB32);
        {
            QPainter painter(&frame);
            for (int x = 0; x < 96; x += 24)
            {
                repeated->paint(&painter, QRectF(x, 0, 24, 32), 1);
            }
        }
        const auto moved = nativePreviewTile(*repeated, frame.size(), {72, 0});
        if (!require(repeated->mosaicTiles.totalCost() == 0 && repeated->detailJobsStarted == 1 &&
                     !moved.isNull() && moved.pixelColor(0, 0) == Qt::red,
                     "fast panning reuses in-flight detail with zero reusable budget"))
        {
            return 1;
        }

        QFile green(snapshot->filePath("active.png"));
        QFile bundle(snapshot->filePath("old.png"));
        const auto offset = old->spans[1].bytes;
        if (!green.open(QIODevice::ReadOnly) || !bundle.open(QIODevice::Append) ||
            bundle.write(green.readAll()) != green.size() || !bundle.flush())
        {
            return 1;
        }
        const auto bytes = uint64_t(green.size());
        bundle.close();
        auto blend = std::make_shared<mosaicraft::EditorTileRaster>(*old->raster);
        blend->columns = blend->rows = 1;
        blend->overlay = 0.5;
        blend->reference = std::make_shared<const cv::Mat>(32, 24, CV_8UC3, cv::Scalar());
        const auto edited = PreviewImage::openMosaic(snapshot, {1, 1}, frame.size(), old->overview, blend,
                                                     {1}, old->spans);
        {
            QPainter painter(&frame);
            edited->paint(&painter, frame.rect(), 1);
        }
        const bool replaced = edited->replaceTile(0, 2, {offset, bytes}, old->overview);
        const auto after = nativePreviewTile(*edited, frame.size());
        if (!require(replaced && edited->detailJobsStarted == 2 && !after.isNull() &&
                     after.pixelColor(0, 0) == QColor(0, 128, 0),
                     "late mixed detail cannot overwrite a replacement"))
        {
            return 1;
        }

        const auto prefetched = PreviewImage::openMosaic(snapshot, {6, 1}, frame.size(), old->overview, old->raster,
                                                         {1, 2, 0, 0, 0, 0}, {{}, {0, offset}, {offset, bytes}});
        prefetched->prefetchEnabled = true;
        prefetched->setCacheLimitKiB(64);
        prefetched->setPrefetchPaused(true);
        const auto foreground = nativePreviewTile(*prefetched, frame.size());
        const bool paused = prefetched->detailJobsStarted == 1;
        prefetched->setPrefetchPaused(false);
        QEventLoop warmup;
        QTimer poll;
        connect(&poll, &QTimer::timeout, &warmup, [&]
        {
            if (prefetched->mosaicTiles.contains(2))
            {
                warmup.quit();
            }
        });
        poll.start(5);
        QTimer::singleShot(2000, &warmup, &QEventLoop::quit);
        warmup.exec();
        const bool readyBeforePan = prefetched->mosaicTiles.contains(2);
        const auto revealed = nativePreviewTile(*prefetched, frame.size(), {24, 0});
        if (!require(paused && readyBeforePan && !foreground.isNull() && foreground.pixelColor(0, 0) == Qt::red &&
                     prefetched->detailJobsStarted == 2 && !revealed.isNull() && revealed.pixelColor(0, 0) == Qt::green &&
                     prefetched->mosaicTiles.contains(1), "prefetch respects pause and keeps the foreground cached"))
        {
            return 1;
        }

        prefetched->releaseViewport(nullptr);
        prefetched->setCacheLimitKiB(0);
        prefetched->setCacheLimitKiB(64);
        {
            QPainter painter(&frame);
            prefetched->paint(&painter, frame.rect(), 0.1);
        }
        const bool overviewStartsCold = prefetched->detailJobsStarted == 2;
        QTimer::singleShot(2000, &warmup, &QEventLoop::quit);
        warmup.exec();
        if (!require(overviewStartsCold && prefetched->mosaicTiles.contains(1) && prefetched->mosaicTiles.contains(2),
                     "an idle overview can warm the entire small snapshot"))
        {
            return 1;
        }
    }
    {
        const auto registryPath = root.filePath("libraries.json");
        QFile invalid(registryPath);
        const auto readError = [&](const QByteArray &contents) {
            if (!invalid.open(QIODevice::WriteOnly))
            {
                return QString{};
            }
            invalid.write(contents);
            invalid.close();
            QSettings registrySettings(root.filePath("registry.ini"), QSettings::IniFormat);
            return LibraryRegistry(registrySettings).error();
        };
        const auto malformed = readError("{");
        const auto unsupported = readError(R"({"version":99,"libraries":[]})");
        if (!require(malformed.contains("JSON") && malformed.contains("libraries.json") &&
                     unsupported.contains("99") && unsupported.contains("libraries.json") &&
                     malformed != unsupported && invalid.remove(), "library list distinguishes malformed JSON from an unsupported version"))
        {
            return 1;
        }
    }
#ifdef Q_OS_WIN
    if (scratch.isValid())
    {
        QSettings classes(root.filePath("project-association.ini"), QSettings::IniFormat);
        const auto first = root.filePath(QStringLiteral("旧版 安装/MosaicraftDesktop.exe"));
        const auto second = root.filePath(QStringLiteral("新版 安装/MosaicraftDesktop.exe"));
        const auto handler = QStringLiteral(".mscproj/Default");
        const auto command = QStringLiteral("Mosaicraft.Project/shell/open/command/Default");
        const auto icon = QStringLiteral("Mosaicraft.Project/DefaultIcon/Default");
        if (!require(setProjectFileAssociation(classes, first, true) && classes.value(handler).toString() == "Mosaicraft.Project" &&
                     classes.value(command).toString() == ('"' + QDir::toNativeSeparators(first) + "\" \"%1\"") &&
                     classes.value(icon).toString().endsWith("mosaicraft-project-icon.ico\",0"),
                     "project association quotes Unicode paths and uses the project icon") ||
            !require(setProjectFileAssociation(classes, second, true) && setProjectFileAssociation(classes, first, false) &&
                     classes.value(command).toString().contains(QDir::toNativeSeparators(second)),
                     "uninstalling an older copy preserves the current project handler") ||
            !require(setProjectFileAssociation(classes, second, false) && !classes.contains(handler) && !classes.contains(command),
                     "uninstalling removes the project's registered handler"))
        {
            return 1;
        }
    }
#endif
    const auto target = root.filePath(QStringLiteral("目标图 · 蓝调.png"));
    const auto library = root.filePath(QStringLiteral("素材图库"));
    resize(1440, 900);
    if (!require(ui->projectTabs->count() == 0 && !ui->parameterContent->isEnabled() &&
                 !ui->canvasViews->isEnabled() && !ui->generatePreviewButton->isEnabled() &&
                 ui->canvasEmpty->findChildren<QLabel *>().isEmpty() && !ui->exportPreview->hasImage(), "empty previews without placeholders") ||
        !require(menuWidget() == ui->menuBar && ui->workspaceBar->parentWidget() == ui->workspaceRoot &&
                 ui->rootLayout->itemAt(0)->widget() == ui->workspaceBar &&
                 ui->workspaceBarLayout->itemAt(3)->widget() == ui->editWorkspaceButton &&
                 ui->workspaceBarLayout->itemAt(4)->widget() == ui->exportWorkspaceButton &&
                 ui->workspaces->count() == 2 && ui->workspaceBarLayout->count() == 6,
                 "menu and two workspace positions") ||
        !require(ui->railLayout->indexOf(ui->libraryRailSeparator) == ui->railLayout->indexOf(ui->compareModeButton) + 1 &&
                 ui->railLayout->indexOf(ui->libraryManagementButton) == ui->railLayout->indexOf(ui->libraryRailSeparator) + 1 &&
                 ui->libraryRailSeparator->isVisible() && ui->libraryManagementButton->isEnabled() &&
                 !ui->compareModeButton->isEnabled(),
                 "the empty editor places the library icon and divider below compare") ||
        !require(capture("00-empty", this), "empty editor capture") ||
        !require(makeFixture(0, {960, 720}).save(target) && QDir().mkpath(library), "image fixture") ||
        !require(containedFile(library, "../" + QFileInfo(target).fileName()).isEmpty(), "portable project directory boundary") ||
        !require(openPath(target), "open target") ||
        !require(ui->projectTabs->count() == 1 && ui->canvasViews->currentIndex() == 1, "editor canvas"))
    {
        return 1;
    }

    const auto panel = ui->parameterContent->grab().toImage();
    const auto dividerVisible = [&](const QWidget *divider) {
        const auto scale = panel.devicePixelRatio();
        const int x = panel.width() / 2;
        const int y = static_cast<int>((divider->y() + divider->height() / 2.0) * scale);
        return panel.pixelColor(x, y).lightness() > panel.pixelColor(x, y - qRound(3 * scale)).lightness() + 30;
    };
    if (!require(!panel.isNull() && dividerVisible(ui->basicSettingsSeparator) && dividerVisible(ui->matchingSettingsSeparator),
                 "visible parameter section dividers"))
    {
        return 1;
    }

    if (!require(!QApplication::testAttribute(Qt::AA_DontUseNativeDialogs), "system file dialogs enabled"))
    {
        return 1;
    }

    documents[activeDocument].libraryRoot = library;
    const auto showsGrid = [this](const QString &grid) {
        const auto text = ui->gridSummary->text();
        return text.contains(QStringLiteral("960 × 720 px")) && text.contains(grid) &&
               text.contains(ui->summaryCanvas->text());
    };
    if (!require(ui->targetWidth->value() == 960 && ui->targetHeight->value() == 720 &&
                 ui->targetLock->isChecked() && ui->targetWidth->text() == "960" && showsGrid(QStringLiteral("107 × 45")),
                 "source dimensions, aspect lock and rounded-up grid"))
    {
        return 1;
    }
    ui->targetWidth->setText("480");
    if (!require(ui->targetHeight->value() == 360 && showsGrid(QStringLiteral("54 × 23")),
                 "locked target dimensions update the grid without changing the source size"))
    {
        return 1;
    }
    ui->targetHeight->setValue(720);
    if (!require(ui->targetWidth->value() == 960, "height follows original aspect"))
    {
        return 1;
    }
    ui->adaptiveWeights->setChecked(true);
    if (!require(!ui->neighborWindow->isEnabled() && !ui->labWeight->isEnabled(), "automatic weights disable manual controls"))
    {
        return 1;
    }
    ui->adaptiveWeights->setChecked(false);
    ui->matchWidth->setValue(12);
    if (!require(showsGrid(QStringLiteral("80 × 45")), "match tile size updates the grid"))
    {
        return 1;
    }
    ui->tileWidth->setValue(24);
    ui->tileHeight->setValue(32);
    const auto expectedCanvas = tr("%1 × %2 px").arg(QLocale().toString(1920), QLocale().toString(1440));
    if (!require(showsGrid(QStringLiteral("80 × 45")) && ui->summaryCanvas->text() == expectedCanvas,
                 "output tile size updates the canvas dimensions"))
    {
        return 1;
    }
    ui->seedEdit->setText("1024");
    const auto project = root.filePath(QStringLiteral("蓝调作品.mscproj"));
    documents[activeDocument].file = project;
    if (!require(saveDocument(activeDocument, false), "save project"))
    {
        return 1;
    }
    QFile projectFile(project);
    if (!require(projectFile.open(QIODevice::ReadOnly), "read saved project"))
    {
        return 1;
    }
    const auto contents = projectFile.readAll();
    projectFile.close();
    const auto body = QJsonDocument::fromJson(contents).object();
    auto previousSchema = body;
    previousSchema.remove("libraryId");
    previousSchema.remove("libraryRoot");
    previousSchema.remove("libraryManaged");
    previousSchema["library"] = library;
    auto previousOptions = previousSchema["options"].toObject();
    previousOptions["brightnessJitter"] = 0.04;
    previousSchema["options"] = previousOptions;
    const auto previousContents = QJsonDocument(previousSchema).toJson();
    if (!require(projectFile.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
                 projectFile.write(previousContents) == previousContents.size(), "legacy project binding fixture"))
    {
        return 1;
    }
    projectFile.close();
    closeDocument(activeDocument);
    if (!require(body["type"] == "mosaicraft-desktop-project", "project format") ||
        !require(ui->projectTabs->count() == 0 && !ui->parameterContent->isEnabled(), "closing the last tab") ||
        !require(openPath(project) && ui->matchWidth->value() == 12 && ui->seedEdit->text() == "1024" &&
                 showsGrid(QStringLiteral("80 × 45")), "reopen project options and restore the grid summary") ||
        !require(ui->projectTabs->count() == 1 && ui->summaryLibrary->text() == QDir::toNativeSeparators(library),
                 "legacy project restores its original library path"))
    {
        return 1;
    }
    const auto legacyProject = root.filePath("legacy.mosaicdraft");
    if (!require(QFile::copy(project, legacyProject), "unsupported suffix fixture"))
    {
        return 1;
    }
    recentFiles.prepend(legacyProject);
    updateRecentMenu();
    bool localizedWarning = false;
    QTimer::singleShot(0, this, [&] {
        if (auto dialog = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
        {
            const auto button = dialog->button(QMessageBox::Ok);
            localizedWarning = button && button->text() == QStringLiteral("确定");
            dialog->reject();
        }
    });
    if (!require(!recentFiles.contains(legacyProject) && !openPath(legacyProject), "only the new project suffix is accepted") ||
        !require(localizedWarning, "Chinese warning confirmation button"))
    {
        return 1;
    }
    ui->inspectorTabs->setCurrentIndex(1);
    if (!require(ui->inspectorTabs->currentWidget() == ui->candidatesTab, "candidate tab"))
    {
        return 1;
    }
    ui->inspectorTabs->setCurrentIndex(0);
    if (!require(capture("01-editor", this), "editor capture"))
    {
        return 1;
    }

    const auto jpeg = root.filePath("source.jpg");
    const QSize jpegSize(5120, 256);
    if (!require(makeFixture(2, jpegSize).save(jpeg) && openPath(jpeg) &&
                 ui->outputFormat->currentData() == "jpg" && !ui->outputQuality->isHidden() && ui->outputPng->isHidden(),
                 "source JPEG defaults with corresponding encoding controls"))
    {
        return 1;
    }
    const auto targetItems = canvasScene->items();
    if (!require(targetItems.size() == 1 && targetItems.front()->boundingRect().size() == QSizeF(jpegSize),
                 "target canvas keeps the original pixels past 4096"))
    {
        return 1;
    }
    documents[activeDocument].dirty = false;
    closeDocument(activeDocument);
    ui->actionExport->trigger();
    const auto create = buildMosaicRequest(documents[activeDocument], root.filePath("作品.png"));
    if (!require(ui->workspaces->currentWidget() == ui->exportPage &&
                 create.config.tileW == 12 && create.config.tileH == 16 && create.config.pngCompressionLevel == 6 &&
                 create.config.outputFormat == "png" && create.config.seed.has_value() &&
                 findChild<QWidget *>("brightnessJitter") == nullptr &&
                 !ui->exportPreview->hasImage() && ui->outputQuality->isHidden(), "single image export request") ||
        !require(ui->exportProgress->isVisible() && ui->exportProgress->value() == 0 && !ui->summaryState->wordWrap(),
                 "export shows an idle progress bar and a single task line") ||
        !require(capture("02-export", this), "export capture"))
    {
        return 1;
    }
    ui->outputMode->setCurrentIndex(ui->outputMode->findData("html"));
    const auto html = buildMosaicRequest(documents[activeDocument], root.filePath("html"));
    if (!require(ui->encodingCard->isHidden() && !html.config.formatExplicit && !html.config.generatePreview,
                 "HTML option filtering"))
    {
        return 1;
    }

    settings.setValue("preferences/backend", "cpu");
    settings.setValue("preferences/threads", 2);
    const auto source = root.filePath(QStringLiteral("原始素材"));
    const auto built = root.filePath(QStringLiteral("默认素材库"));
    const auto bitmap = QDir(source).filePath("source.bmp");
    const auto second = QDir(source).filePath("second.png");
    if (!require(QDir().mkpath(source) && makeFixture(2, {320, 240}).save(bitmap) &&
                 makeFixture(9, {180, 320}).save(second), "material source fixtures"))
    {
        return 1;
    }
    auto managed = LibraryRegistry::draft(built, true);
    managed.source = source;
    const auto activeLibrary = [&] { return libraryDatabaseAt(built, true); };
    if (!require(waitForWork([&] {
                     runLibraryTask("create-managed-library", libraryBuildRequest(managed),
                                    tr("正在建库…"), managed, true);
                 }) && QFileInfo(activeLibrary()).isFile() && libraries.defaultId() == managed.id,
                 "managed library is published and registered"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    if (!backend.isEmpty())
    {
        if (!require(backend == "cuda" || backend == "vulkan" || backend == "auto", "requested smoke backend"))
        {
            return 1;
        }
        QStringList cropDevices;
        if (backend == "cuda" && qEnvironmentVariableIntValue("MOSAICRAFT_DESKTOP_SMOKE_CUDA_CROP") == 1)
        {
            cropDevices << "cuda";
        }
        if (backend == "vulkan" && qEnvironmentVariableIntValue("MOSAICRAFT_DESKTOP_SMOKE_VULKAN_CROP") == 1)
        {
            cropDevices << "vulkan";
        }
        if (backend == "cuda" && qEnvironmentVariableIntValue("MOSAICRAFT_DESKTOP_SMOKE_DUAL_CROP") == 1)
        {
            if (mosaicraft::smartCropVulkanCapabilities().cudaVulkan)
            {
                cropDevices << "cuda+vulkan";
            }
            else
            {
                qInfo("Skipped mixed smart crop smoke: no separate CUDA and AMD/Intel Vulkan adapters");
            }
        }
        for (const auto &cropDevice : cropDevices)
        {
            if (!testSmartCrop(cropDevice, "smart-real", cropDevice != "cuda"))
            {
                return 1;
            }
        }
        settings.setValue("preferences/backend", backend);
        QTemporaryDir snapshot(root.filePath("backend-preview-XXXXXX"));
        auto request = buildMosaicRequest(documents[activeDocument], root.filePath("backend.png"), true);
        request.dbPath = activeLibrary().toStdString();
        request.config.outW = 32;
        request.config.outH = 32;
        request.config.tileW = 16;
        request.config.tileH = 16;
        request.config.seed = 9;
        const auto runsOn = [&backend](const std::string &actual)
        {
            if (backend == "cuda")
            {
                return actual == "template_cuda" || actual == "compatible_cuda";
            }
            return actual == (backend == "auto" ? "cpu" : "vulkan");
        };
        std::optional<mosaicraft::EditorPreviewResult> result;
        bool finished = false;
        const bool completed = snapshot.isValid() && waitUntil([&]
        {
            submitTask([request = std::move(request), path = std::filesystem::u8path(snapshot.path().toStdString())]
                       (auto &session, auto &runtime) mutable
            {
                return session.preview({std::move(request), std::move(path)}, runtime);
            }, [&](quint64, DesktopTaskResult reply)
            {
                if (auto *preview = std::get_if<mosaicraft::EditorPreviewResult>(&reply))
                {
                    result = std::move(*preview);
                }
                finished = true;
            });
        }, [&] { return finished; });
        if (result)
        {
            qInfo() << "Preview feature and score backend:" << result->status.runtime.featureBackend
                    << result->status.runtime.scoreBackend << result->status.message;
        }
        const bool hasDiskSpans = result && std::any_of(result->tiles.begin(), result->tiles.end(), [](const auto &span)
        {
            return span.bytes && !span.compressed;
        });
        return require(completed && result && result->status.ok && result->overview && result->reference &&
                       runsOn(result->status.runtime.featureBackend) && runsOn(result->status.runtime.scoreBackend) &&
                       result->raster && result->tiles.size() > 1 &&
                       QFileInfo(QDir(snapshot.path()).filePath("materials.bin")).isFile() == hasDiskSpans,
                       "packaged preview backend") ? 0 : 1;
    }
    // A stale external CLI setting must have no effect on any desktop operation.
    settings.setValue("general/cli", root.filePath("missing-cli.exe"));
    const QList<QAction *> settingActions{ui->actionGeneralSettings, ui->actionPerformance, ui->actionLanguage,
                                          ui->actionDeveloperOptions};
    for (int index = 0; index < settingActions.size(); ++index)
    {
        bool correctPage = false;
        QTimer::singleShot(0, this, [&] {
            auto dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            auto pages = dialog ? dialog->findChild<QStackedWidget *>("settingsPages") : nullptr;
            correctPage = pages && pages->currentIndex() == index;
            if (dialog)
            {
                if (index == 1)
                {
                    const auto device = dialog->findChild<QComboBox *>("defaultDevice");
                    const auto backend = dialog->findChild<QComboBox *>("defaultBackend");
                    const auto useGpu = dialog->findChild<QCheckBox *>("useGpu");
                    const auto detectedGpu = dialog->findChild<QLabel *>("detectedGpuValue");
                    const auto memory = dialog->findChild<QSpinBox *>("previewMemoryPercent");
                    const auto slider = dialog->findChild<QSlider *>("previewMemorySlider");
                    const auto budget = dialog->findChild<QLabel *>("memoryBudgetValue");
                    correctPage = correctPage && device && backend && useGpu && detectedGpu && !device->isEditable() &&
                                  !useGpu->isChecked() && !backend->isEnabled() &&
                                  memory && slider && budget && !budget->text().isEmpty() &&
                                  memory->value() == mosaicraft::defaultEditorMemoryPercent &&
                                  slider->value() == mosaicraft::defaultEditorMemoryPercent &&
                                  memory->minimum() == 0 && slider->minimum() == 0 &&
                                  memory->maximum() == 100 && slider->maximum() == 100;
                    if (correctPage)
                    {
                        QEventLoop wait;
                        QTimer poll;
                        connect(&poll, &QTimer::timeout, &wait, [&]
                        {
                            if (device->property("probeComplete").toBool())
                            {
                                wait.quit();
                            }
                        });
                        poll.start(20);
                        QTimer::singleShot(10000, &wait, &QEventLoop::quit);
                        if (!device->property("probeComplete").toBool())
                        {
                            wait.exec();
                        }
                        useGpu->setChecked(true);
                        correctPage = device->property("probeComplete").toBool() &&
                                      device->count() >= 1 && backend->isEnabled() &&
                                      !detectedGpu->text().isEmpty() && capture("04-performance", dialog);
                        const auto initialBudget = budget->text();
                        slider->setValue(31);
                        correctPage = correctPage && memory->value() == 31 &&
                                      (initialBudget == QStringLiteral("—") || budget->text() != initialBudget);
                        memory->setValue(37);
                        useGpu->setChecked(false);
                        correctPage = correctPage && slider->value() == 37 && !device->isEnabled() && !backend->isEnabled();
                        dialog->accept();
                        return;
                    }
                }
                if (index == 3)
                {
                    const auto option = dialog->findChild<QCheckBox *>("openLogWindow");
                    const auto memory = dialog->findChild<QSpinBox *>("previewMemoryPercent");
                    correctPage = correctPage && option && !option->isChecked() && memory && memory->value() == 37;
                    if (option) option->setChecked(true);
                    dialog->accept();
                    return;
                }
                dialog->reject();
            }
        });
        settingActions[index]->trigger();
        if (!require(correctPage, "settings menu routing and performance controls"))
        {
            return 1;
        }
    }
    settings.sync();
    const QSettings savedSettings(settings.fileName(), settings.format());
    if (!require(previewMemoryPercent(savedSettings) == 37 && savedSettings.value("preferences/backend").toString() == "cpu" &&
                 savedSettings.value("preferences/device").toString().isEmpty(),
                 "performance preferences survive reloading settings") ||
        !require(logWindow->isWindow() && logWindow->isVisible() && !logWindow->isModal() && logOutput->isReadOnly() &&
                 settings.value(openLogWindowSetting).toBool(), "developer option opens a separate modeless log window"))
    {
        return 1;
    }
    const auto settingsMenuActions = ui->settingsMenu->actions();
    if (!require(settingsMenuActions.size() == settingActions.size() + 2 &&
                 settingsMenuActions.at(settingActions.size())->isSeparator() &&
                 settingsMenuActions.back() == ui->actionLibrarySettings &&
                 ui->actionLibrarySettings->text() == QStringLiteral("图库管理…") &&
                 ui->actionLibrarySettings->icon().isNull(),
                 "the settings menu ends with the text-only library management entry below a separator"))
    {
        return 1;
    }
    if (!captureDirectory.isEmpty())
    {
        const auto menuAnchor = ui->menuBar->actionGeometry(ui->settingsMenu->menuAction()).bottomLeft();
        ui->settingsMenu->popup(ui->menuBar->mapToGlobal(menuAnchor));
        const bool captured = capture("03-settings-menu", ui->settingsMenu);
        ui->settingsMenu->hide();
        if (!require(captured, "settings menu capture"))
        {
            return 1;
        }
    }
    ui->actionLibrarySettings->trigger();
    const auto *openedLibraryWindow = libraryWindow;
    if (!require(libraryWindow->isVisible() && libraryWindow->isWindow() && !libraryWindow->isModal() &&
                 libraryWindow->parentWidget() == this && ui->workspaces->currentWidget() == ui->exportPage,
                 "settings opens a modeless library window alongside the export workspace"))
    {
        return 1;
    }
    const bool closedFromSettings = libraryWindow->close() && libraryWindow->isHidden();
    switchWorkspace(Workspace::Edit);
    ui->libraryManagementButton->click();
    if (!require(closedFromSettings && libraryWindow == openedLibraryWindow && libraryWindow->isVisible() &&
                 ui->workspaces->currentWidget() == ui->editPage && ui->editWorkspaceButton->isChecked(),
                 "left toolbar reopens the same library window"))
    {
        return 1;
    }
    const bool closedFromToolbar = libraryWindow->close() && libraryWindow->isHidden();
    switchWorkspace(Workspace::Export);
    QApplication::setActiveWindow(this);
    QKeyEvent libraryShortcut(QEvent::KeyPress, Qt::Key_L, Qt::ControlModifier);
    QApplication::sendEvent(ui->exportPage, &libraryShortcut);
    if (!require(closedFromToolbar && libraryWindow == openedLibraryWindow && libraryWindow->isVisible() &&
                 ui->workspaces->currentWidget() == ui->exportPage && capture("05-library-window", libraryWindow),
                 "Ctrl+L opens the same library window from the export workspace"))
    {
        return 1;
    }
    libraryWindow->close();
    switchWorkspace(Workspace::Edit);
    const auto firstLibrary = activeLibrary();
    {
        auto edited = managed;
        bool makeDefault = false, presetWorks = false;
        QTimer::singleShot(0, this, [&] {
            if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget()))
            {
                auto *presets = dialog->findChild<QComboBox *>("librarySizePreset");
                auto *width = dialog->findChild<QSpinBox *>("libraryNormalizedWidth");
                auto *height = dialog->findChild<QSpinBox *>("libraryNormalizedHeight");
                auto *buttons = dialog->findChild<QDialogButtonBox *>();
                if (!presets || !width || !height || !buttons)
                {
                    dialog->reject();
                    return;
                }
                const bool restored = presets->currentData().toSize() == edited.options.size;
                const QSize landscape(512, 384);
                presets->setCurrentIndex(presets->findData(landscape));
                const bool filled = presets->currentData().toSize() == landscape &&
                                    QSize(width->value(), height->value()) == landscape;
                width->setValue(513);
                width->setValue(512);
                const bool staysCustom = presets->currentIndex() == 0 && height->value() == 384;
                presets->setCurrentIndex(presets->findData(QSize(256, 256)));
                height->setValue(257);
                presetWorks = restored && filled && staysCustom && presets->currentIndex() == 0;
                buttons->button(QDialogButtonBox::Save)->click();
            }
        });
        if (!require(editLibraryEntry(this, edited, false, makeDefault, deviceProbe()) && presetWorks &&
                     edited.options.size == QSize(256, 257), "size presets fill both dimensions and manual edits select Custom"))
        {
            return 1;
        }
    }
    const auto migrationFolder = root.filePath("legacy-config");
    {
        QSettings previous(QDir(migrationFolder).filePath("settings.ini"), QSettings::IniFormat);
        previous.setValue("library/source", source);
        previous.setValue("library/directory", built);
        previous.setValue("library/width", 256);
        LibraryRegistry migrated(previous);
        const auto *entry = migrated.find(migrated.defaultId());
        if (!require(entry && entry->managed && entry->options.size.width() == 256 &&
                     sameLibraryPath(entry->root, built) && migrated.findRoot(built + "/.") == entry &&
                     previous.value("library/width").toInt() == 256, "legacy configuration migrates once and keeps the old values"))
        {
            return 1;
        }
        const auto migratedId = entry->id;
        LibraryRegistry reopened(previous);
        if (!require(reopened.defaultId() == migratedId && reopened.entries().size() == 1, "migration retains a stable library ID"))
        {
            return 1;
        }
#ifdef Q_OS_WIN
        const QDir portable(root.filePath("portable desktop"));
        if (!require(root.mkdir("portable desktop") && windowsPortableSettingsFile(portable).isEmpty(),
                     "an unmarked Windows desktop uses the user settings"))
        {
            return 1;
        }
        QFile marker(portable.filePath("mosaicraft-portable.flag"));
        if (!require(marker.open(QIODevice::WriteOnly), "portable package marker"))
        {
            return 1;
        }
        marker.close();
        const auto localFile = windowsPortableSettingsFile(portable);
        previous.setValue("language/locale", "en");
        previous.sync();
        QString error;
        if (!require(localFile == portable.filePath("mosaicraft.ini") &&
                     migrateWindowsPortableSettings(previous.fileName(), localFile, error), "copy Windows user settings"))
        {
            qWarning().noquote() << error;
            return 1;
        }
        QSettings local(localFile, QSettings::IniFormat);
        const LibraryRegistry localLibraries(local);
        if (!require(local.value("language/locale").toString() == "en" && localLibraries.defaultId() == migratedId &&
                     localLibraries.entries().size() == reopened.entries().size(), "copy settings and library bindings"))
        {
            return 1;
        }
        local.setValue("language/locale", "zh_CN");
        local.sync();
        if (!require(migrateWindowsPortableSettings(previous.fileName(), localFile, error) &&
                     QSettings(localFile, QSettings::IniFormat).value("language/locale").toString() == "zh_CN" &&
                     previous.value("language/locale").toString() == "en", "portable settings remain independent after migration"))
        {
            return 1;
        }
        const auto freshFile = portable.filePath("fresh.ini");
        if (!require(migrateWindowsPortableSettings(root.filePath("missing/user.ini"), freshFile, error) &&
                     QFileInfo(freshFile).isFile(), "portable settings initialize without a Windows user profile"))
        {
            return 1;
        }
#endif
    }
    {
        MainWindow startup(settings);
        if (!require(waitUntil([&] { startup.start(target); }, [&] { return startup.activeDocument == 0; }) &&
                     !startup.jobTask && startup.isVisible() && !startup.busy() &&
                     startup.documents[0].libraryId == managed.id && activeLibrary() == firstLibrary &&
                     startup.libraries.error().isEmpty(), "startup loads the saved binding without maintenance"))
        {
            return 1;
        }
    }
    if (!require(logOutput->toPlainText().contains(tr("图库已建成。")) &&
                 capture("11-developer-log", logWindow), "library process diagnostics appear in the log window"))
    {
        return 1;
    }
    logWindow->close();
    if (!require(logWindow->isHidden() && isVisible() && !settings.value(openLogWindowSetting).toBool(),
                 "closing the log clears its setting and keeps the main window open"))
    {
        return 1;
    }
    bindLibrary(documents[activeDocument], managed);
    const auto independent = LibraryRegistry::draft(root.filePath("independent"), false);
    auto independentBuild = independent;
    independentBuild.source = source;
    const auto independentDb = QDir(independent.root).filePath("mosaicraft.db");
    if (!require(waitForWork([&] {
                     runLibraryTask("build-library", libraryBuildRequest(independentBuild),
                                    tr("正在建库…"), independentBuild, true);
                 }) && QFileInfo(independentDb).isFile() && libraries.defaultId() == independent.id &&
                 documentLibrary(documents[activeDocument]) == firstLibrary,
                 "changing the default leaves the open project's binding intact"))
    {
        return 1;
    }
    auto invalid = LibraryRegistry::draft(root.filePath("invalid"), false);
    const auto invalidDb = QDir(invalid.root).filePath("mosaicraft.db");
    QFile incompatible(invalidDb);
    if (!require(QDir().mkpath(invalid.root) && incompatible.open(QIODevice::WriteOnly) &&
                 incompatible.write("broken database") == 15, "incompatible library fixture"))
    {
        return 1;
    }
    incompatible.close();
    if (!require(waitForWork([&] {
                     runLibraryTask("library-import", libraryReadRequest(invalidDb), tr("正在读取图库…"), invalid);
                 }) && !libraries.find(invalid.id) &&
                 libraryUi->libraryFeedback->text().contains("library_incompatible") &&
                 libraryUi->libraryFeedback->text().contains(QDir::toNativeSeparators(invalidDb)),
                 "an incompatible database is rejected with its diagnostic code and path"))
    {
        return 1;
    }
    const auto blockedLock = invalidDb + ".library.lock";
    if (!require(QFile::remove(blockedLock) && QDir().mkdir(blockedLock) &&
                 waitForWork([&] {
                     runLibraryTask("library-import", libraryReadRequest(invalidDb), tr("正在读取图库…"), invalid);
                 }) && !libraries.find(invalid.id) &&
                 libraryUi->libraryFeedback->text().contains(tr("图库锁文件的位置存在同名目录。请检查下方路径并处理命名冲突。")) &&
                 libraryUi->libraryFeedback->text().contains("library_lock_path_conflict") &&
                 libraryUi->libraryFeedback->text().contains(QFileInfo(blockedLock).fileName()),
                 "import reports a lock path conflict separately from an incompatible database"))
    {
        return 1;
    }
    refreshLibraryPage(independent.id);
    const auto appendInput = root.filePath("append-input");
    auto append = independent;
    append.source = appendInput;
    if (!require(QDir().mkpath(appendInput) && makeFixture(7, {180, 320}).save(QDir(appendInput).filePath("new.png")) &&
                 waitForWork([&] {
                     runLibraryTask("append-library", libraryBuildRequest(append, true), tr("正在追加素材…"), append);
                 }) && librarySummaries.value(independent.id)["total"].toInt() == 3,
                 "append inherits dimensions and updates the card count"))
    {
        return 1;
    }
    showLibraryWindow();
    bool checkProgress = false;
    const auto progressConnection = connect(taskProgress, &QProgressBar::valueChanged, this, [&](int value)
    {
        checkProgress |= taskDialog->parentWidget() == libraryWindow && taskDialog->isVisible() &&
                         taskProgress->maximum() == 100 && value > 0 &&
                         taskCounts->text().contains("3 / 3 张");
    });
    const bool checked = waitForWork([&]
    {
        QTimer::singleShot(0, this, []
        {
            if (auto *mode = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            {
                mode->defaultButton()->click();
            }
        });
        checkSelectedLibrary();
    });
    disconnect(progressConnection);
    if (!require(checked && checkProgress && libraries.find(independent.id)->check["ok"].toBool(),
                 "library check shows completed image counts in its own window"))
    {
        return 1;
    }
    auto canceled = independentBuild;
    canceled.root = root.filePath("canceled-build");
    bool progressReturnedToMain = false;
    if (!require(waitForWork([&] {
                     runLibraryTask("build-library", libraryBuildRequest(canceled), tr("正在建库…"), canceled);
                     libraryWindow->close();
                     progressReturnedToMain = taskDialog->parentWidget() == this && taskCancel->isVisible();
                     taskCancel->click();
                 }) && !QFileInfo::exists(canceled.root) && libraries.find(independent.id) &&
                 progressReturnedToMain && libraryUi->libraryFeedback->text() == tr("任务已取消。"),
                 "closing the library window keeps the active task cancelable from the main window"))
    {
        return 1;
    }
    showLibraryWindow();
    const auto asset = QFileInfo(independentDb).dir().filePath("000000.png");
    const bool removedAsset = QFile::remove(asset);
    const bool checkedMissingAsset = removedAsset && waitForWork([&]
    {
        QTimer::singleShot(0, this, []
        {
            if (auto *mode = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            {
                mode->defaultButton()->click();
            }
        });
        checkSelectedLibrary();
    });
    const auto *checkedLibrary = libraries.find(independent.id);
    const bool missingAssetReported = checkedLibrary && !checkedLibrary->check["ok"].toBool() &&
        checkedLibrary->check["health"].toObject()["missingFiles"].toInt() == 1;
    bool reportOpened = false;
    if (checkedMissingAsset && missingAssetReported)
    {
        QTimer::singleShot(0, this, []
        {
            if (auto *dialog = qobject_cast<QInputDialog *>(QApplication::activeModalWidget()))
            {
                dialog->accept();
            }
        });
        reportOpened = waitForWork([&] { showLibraryReport(); });
    }
    if (!require(removedAsset && checkedMissingAsset && missingAssetReported && reportOpened &&
                 libraryUi->libraryViews->currentWidget() == libraryUi->libraryReportPage,
                 "a failed integrity check retains counts and the report opens"))
    {
        qWarning() << "missing asset check diagnostics" << removedAsset << checkedMissingAsset << missingAssetReported
                   << (checkedLibrary ? checkedLibrary->check : QJsonObject{}) << reportOpened
                   << libraryUi->libraryViews->currentWidget()->objectName();
        return 1;
    }
    qint64 covered = 0;
    for (int row = 0; row < libraryUi->reportCoverage->rowCount(); ++row)
    {
        for (int column = 0; column < libraryUi->reportCoverage->columnCount(); ++column)
        {
            covered += libraryUi->reportCoverage->item(row, column)->data(Qt::UserRole).toLongLong();
        }
    }
    if (!require(covered == 3 && capture("12-library-report", libraryWindow), "coverage matrix counts every library record"))
    {
        return 1;
    }
    libraryUi->reportBackButton->click();
    if (!require(libraryUi->libraryViews->currentWidget() == libraryUi->libraryOverview,
                 "the report back button returns to the library list"))
    {
        return 1;
    }
    refreshLibraryPage(managed.id);
    const auto badImage = QDir(source).filePath("bad.png");
    QFile damaged(badImage);
    if (!require(damaged.open(QIODevice::WriteOnly) && damaged.write("damaged") == 7, "corrupt input fixture"))
    {
        return 1;
    }
    damaged.close();
    if (!require(waitForWork([&] { syncLibrary(); }) && activeLibrary() == firstLibrary && QFileInfo(firstLibrary).isFile() &&
                 QFile::remove(badImage), "failed managed sync keeps the active generation"))
    {
        return 1;
    }
    refreshLibraryPage(independent.id);
    const auto removeSelected = [&] {
        QTimer::singleShot(0, this, [] {
            if (auto *message = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            {
                message->button(QMessageBox::Yes)->click();
            }
        });
        libraryUi->libraryRemoveButton->click();
    };
    {
        const auto lockPath = QFileInfo(settings.fileName()).dir().filePath("libraries.json.lock");
        QLockFile lock(lockPath);
        if (!require(lock.tryLock(), "library registry lock fixture"))
        {
            return 1;
        }
        removeSelected();
        if (!require(libraries.find(independent.id) && libraryUi->libraryFeedback->text().contains(independent.name) &&
                     libraryUi->libraryFeedback->text().contains("libraries.json.lock") &&
                     libraryUi->libraryFeedback->text().contains(QString::number(QApplication::applicationPid())),
                     "removal blocked by a lock reports the affected library, lock path and holder PID"))
        {
            return 1;
        }
    }
    removeSelected();
    LibraryRegistry reopened(settings);
    if (!require(!libraries.find(independent.id) && !reopened.find(independent.id) && reopened.error().isEmpty() &&
                 libraries.defaultId().isEmpty() && reopened.defaultId().isEmpty() && QFileInfo(independentDb).isFile() &&
                 libraries.store(managed, true), "unregistering removes only the default registration"))
    {
        return 1;
    }
    const auto imported = LibraryRegistry::draft(independent.root, false);
    if (!require(waitForWork([&] {
                     runLibraryTask("library-import", libraryReadRequest(independentDb), tr("正在读取图库…"), imported);
                 }) && libraries.findRoot(independent.root + "/.") == libraries.find(imported.id) &&
                 librarySummaries.value(imported.id)["total"].toInt() == 3,
                 "import registers the existing standalone library and normalizes its path"))
    {
        return 1;
    }
    {
        QSettings launchSettings(root.filePath("startup-check/settings.ini"), QSettings::IniFormat);
        LibraryRegistry entries(launchSettings);
        auto optedIn = imported;
        optedIn.checkOnStartup = true;
        if (!require(entries.store(optedIn) && entries.store(managed, true), "startup check preferences fixture"))
        {
            return 1;
        }

        bool backgroundChecked = false;
        MainWindow startup(launchSettings);
        connect(startup.backgroundProgressBar, &QProgressBar::valueChanged, &startup, [&](int value)
        {
            backgroundChecked |= startup.statusBar()->isVisible() && !startup.busy() &&
                                 startup.taskDialog->isHidden() && startup.backgroundProgressBar->maximum() == 100 &&
                                 value > 0 && startup.backgroundProgressLabel->text().contains("张/秒");
        });
        startup.start({});
        if (!require(startup.isVisible() && !startup.busy() && !startup.startupTask &&
                     startup.ui->workspaces->currentWidget() == startup.ui->editPage &&
                     waitUntil([] {}, [&] { return !startup.libraries.find(imported.id)->check.isEmpty(); }) &&
                     backgroundChecked && !startup.statusBar()->isVisible() && !startup.busy() && startup.taskDialog->isHidden() &&
                     startup.libraries.find(managed.id)->check.isEmpty() &&
                     startup.libraries.find(imported.id)->check["health"].toObject()["missingFiles"].toInt() == 1,
                     "startup shows the editor first and checks only the opted-in library in the background"))
        {
            return 1;
        }
        startup.refreshLibraryPage(imported.id);
        bool restored = false;
        QTimer::singleShot(0, &startup, [&] {
            if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget()))
            {
                auto *option = dialog->findChild<QCheckBox *>("libraryCheckOnStartup");
                auto *buttons = dialog->findChild<QDialogButtonBox *>();
                restored = option && option->isChecked() && buttons;
                if (restored)
                {
                    option->setChecked(false);
                    buttons->button(QDialogButtonBox::Save)->click();
                }
                else
                {
                    dialog->reject();
                }
            }
        });
        startup.editLibrary();
        const LibraryRegistry reopened(launchSettings);
        if (!require(restored && !reopened.find(imported.id)->checkOnStartup &&
                     reopened.find(imported.id)->check["health"].isObject(),
                     "turning off startup checks keeps the previous result and persists the preference"))
        {
            return 1;
        }
    }
    libraryWindow->close();
    if (!require(documentLibrary(documents[activeDocument]) == activeLibrary(), "project resolves its bound library"))
    {
        return 1;
    }
    ui->targetWidth->setValue(1598);
    const bool matchLocked = ui->matchLock->isChecked();
    ui->matchLock->setChecked(false);
    ui->matchWidth->setValue(200);
    ui->matchHeight->setValue(240);
    ui->lightnessRange->setValue(255);
    ui->reusePenalty->setValue(0.01);
    ui->outputMode->setCurrentIndex(ui->outputMode->findData("image"));
    previewFiles = std::make_unique<QTemporaryDir>(root.filePath("preview-XXXXXX"));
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
    ui->compareModeButton->click();
    QApplication::processEvents();
    auto right = ui->compareImageView;
    const QPoint wheelPoint = right->viewport()->rect().center() + QPoint(20, 12);
    QWheelEvent wheel(wheelPoint, right->viewport()->mapToGlobal(wheelPoint), {}, {0, 120}, Qt::NoButton,
                      Qt::NoModifier, Qt::NoScrollPhase, false);
    QApplication::sendEvent(right->viewport(), &wheel);
    const auto centersAlign = [&] {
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
    fitCanvas();
    if (!require(capture("06-compare", this), "compare capture"))
    {
        return 1;
    }
    ui->inspectorTabs->setCurrentIndex(1);
    if (!require(waitForWork([&] { selectTile(right, right->mapFromScene(QPointF(12, 16))); }) &&
                 ui->candidateList->count() == 2 && ui->candidateList->selectedItems().size() == 1 &&
                 documents[activeDocument].selectedTile == 0,
                 "candidate score list, clicked position and selected asset"))
    {
        qWarning().noquote() << logOutput->toPlainText();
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
    if (!require(ui->exportPreview->transform().m11() > exportZoom, "export preview wheel zoom")) return 1;
    const auto matchesReplacement = [&expected](const QString &path) {
        const QImage result(path);
        if (result.size() != QSize(192, 160) || expected.isNull()) return false;
        const auto a = expected.pixelColor(12, 16);
        const auto b = result.pixelColor(12, 16);
        return qAbs(a.red() - b.red()) + qAbs(a.green() - b.green()) + qAbs(a.blue() - b.blue()) <= 18;
    };
    bool exporting = false;
    const bool exportIdle = waitForWork([&] {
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
    bool historyTableShown = false;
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
    if (!require(historyTableShown && diagnosticsRequested && diagnosticsValid,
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
    const auto secondOutput = root.filePath(QStringLiteral("导出 重开.png"));
    if (!require(openPath(project) && documents[activeDocument].edits.size() == 1, "restore saved tile replacement"))
    {
        return 1;
    }
    ui->outputPath->setText(secondOutput);
    if (!require(waitForWork([&] { exportDocument(); }) && matchesReplacement(secondOutput),
                 "export saved replacement after reopening project"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return 1;
    }
    ui->targetBlend->setValue(0.35);
    if (!require(waitForWork([&] { generatePreview(); }) && documents[activeDocument].preview,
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
    const auto openPortable = [&](const QString &path) {
        bool previewStarted = false;
        const auto finished = waitForWork([&] {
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
    QFile materialFile(materialPath);
    if (!require(!materialPath.isEmpty() && materialFile.open(QIODevice::ReadOnly),
                 "locate a portable project material for integrity checks"))
    {
        return 1;
    }
    const auto materialBytes = materialFile.readAll();
    materialFile.close();
    const auto runProjectPreview = [&](QTemporaryDir &directory)
    {
        auto request = buildProjectRequest(documents[activeDocument], directory.path(), true);
        mosaicraft::RuntimeContext runtime(false);
        return mosaicraft::ProjectService().preview(request, runtime, previewMemoryPercent(settings), {320, 240});
    };
    const auto failedPreviewCleansSnapshot = [&](const QString &name)
    {
        QTemporaryDir directory(root.filePath(name + "-XXXXXX"));
        const auto result = runProjectPreview(directory);
        return !result.status.ok && !QFileInfo::exists(directory.filePath("materials.bin"));
    };
    if (!require(materialBytes.size() > 1, "portable project has nonempty material bytes"))
    {
        return 1;
    }
    auto damagedBytes = materialBytes;
    damagedBytes[0] = char(damagedBytes[0] ^ 0x01);
    if (!materialFile.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
        materialFile.write(damagedBytes) != damagedBytes.size())
    {
        return 1;
    }
    materialFile.close();
    const bool checksumRejected = failedPreviewCleansSnapshot("checksum-preview");
    if (!materialFile.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
        materialFile.write(materialBytes) != materialBytes.size())
    {
        return 1;
    }
    materialFile.close();
    if (!require(checksumRejected, "checksum failure rejects the import and removes its snapshot"))
    {
        return 1;
    }
    const auto missingPath = materialPath + ".missing";
    const bool moved = QFile::rename(materialPath, missingPath);
    const bool missingRejected = moved && failedPreviewCleansSnapshot("missing-preview");
    const bool restored = moved && QFile::rename(missingPath, materialPath);
    if (!require(missingRejected && restored, "missing material rejects the import and removes its snapshot"))
    {
        return 1;
    }
    if (!materialFile.open(QIODevice::ReadWrite))
    {
        return 1;
    }
    const bool truncated = materialFile.resize(materialBytes.size() - 1);
    materialFile.close();
    const bool sizeRejected = truncated && failedPreviewCleansSnapshot("size-preview");
    if (!materialFile.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
        materialFile.write(materialBytes) != materialBytes.size())
    {
        return 1;
    }
    materialFile.close();
    if (!require(sizeRejected, "size mismatch rejects the import and removes its snapshot"))
    {
        return 1;
    }
    const auto htmlPreview = nativePreviewTile(*documents[activeDocument].preview, {24, 32});
    ui->targetModeButton->click();
    if (!require(canvasScene->sceneRect().size() == QSizeF(960, 720), "portable project retains the original target")) return 1;
    closeDocument(activeDocument);
    if (!require(openPortable(manifest) &&
                 nativePreviewTile(*documents[activeDocument].preview, {24, 32}) == htmlPreview,
                 "open project.json with the same preview and parameters"))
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
    for (auto &document : documents) document.dirty = false;
    if (!require(waitForWork([&] { showLibraryWindow(); }) && libraryWindow->isVisible(),
                 "library window is open when the main window starts closing"))
    {
        return 1;
    }
    const auto libraryBeforeClose = activeLibrary();
    QElapsedTimer closeTime;
    QString canceledPreviewPath;
    if (!require(waitForWork([&] {
                     generatePreview();
                     if (pendingPreview) canceledPreviewPath = pendingPreview->path();
                     closeTime.start();
                     if (auto captionClose = findChild<QToolButton *>("captionClose")) captionClose->click();
                     else close();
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
