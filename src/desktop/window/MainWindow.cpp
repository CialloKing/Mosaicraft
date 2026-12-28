#include "MainWindow.h"
#include "app/DesktopTheme.h"
#include "core/ApiJson.h"
#include "core/DesktopPreviewMemory.h"
#include "core/ApiRequestParser.h"
#include "libraries/LibraryLocation.h"
#include "dialogs/Dialogs.h"
#include "pages/edit/DimensionEdit.h"
#include "ui_LibraryWindow.h"
#include "ui_MainWindow.h"

#include <QAbstractButton>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QDialog>
#include <QDir>
#include <QDragEnterEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGraphicsScene>
#include <QIcon>
#include "canvas/PreviewImage.h"
#include "core/ImageSource.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeySequence>
#include <QMessageBox>
#include <QMimeData>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QSaveFile>
#include <QSettings>
#include <QTemporaryDir>
#include <QSignalBlocker>
#include <QUrl>
#include <QVersionNumber>

#include <algorithm>

namespace
{
constexpr auto projectSuffix = ".mscproj";
constexpr auto projectType = "mosaicraft-desktop-project";

const QString repositoryUrl = QStringLiteral("https://github.com/CialloKing/Mosaicraft");
const QUrl releasePage(repositoryUrl + QStringLiteral("/releases/latest"));

QJsonObject readDocument(const QString &path, qint64 sizeLimit)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) && file.size() <= sizeLimit
        ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject{};
}

QSize sizeFromArray(const QJsonValue &value)
{
    const auto array = value.toArray();
    return array.size() == 2 ? QSize(array[0].toInt(), array[1].toInt()) : QSize{};
}

bool isImage(const QFileInfo &file)
{
    static const QStringList suffixes{"png", "jpg", "jpeg", "webp", "tif", "tiff", "bmp", "jxl", "avif"};
    return file.isFile() && (suffixes.contains(file.suffix().toLower()) ||
        !mosaicraft::imageFileFormat(file.absoluteFilePath().toStdString()).empty());
}

void applyProgramMemoryLimit(const QSettings &settings)
{
    if (!mosaicraft::setDesktopMemoryPercent(programMemoryPercent(settings)))
    {
        qWarning("Could not update the Windows working set limit. The application memory budget is still active.");
    }
}

QString nativePath(const QString &path)
{
    return QDir::toNativeSeparators(path);
}
}

QPixmap loadPreviewImage(const QString &path, QSize limit, QSize *sourceSize)
{
    if (path.isEmpty())
    {
        if (sourceSize)
        {
            *sourceSize = {};
        }
        return {};
    }
    try
    {
        const auto source = mosaicraft::openImageSource(path.toStdString());
        const auto size = source->metadata().size();
        if (sourceSize)
        {
            *sourceSize = {size.width, size.height};
        }
        const auto max = limit.isEmpty() ? QSize(4096, 4096) : limit;
        const auto pixels = source->readThumbnail({max.width(), max.height()});
        return QPixmap::fromImage(displayPixels(std::make_shared<const cv::Mat>(pixels)));
    }
    catch (const std::exception &)
    {
        return {};
    }
}

MainWindow::MainWindow(QSettings &settings, QWidget *parent)
    : QMainWindow(parent), ui(std::make_unique<Ui::MainWindow>()), settings(settings), libraries(settings),
      canvasScene(new QGraphicsScene(this)), compareScene(new QGraphicsScene(this)),
      network(new QNetworkAccessManager(this)),
      tasks(*this, QFileInfo(settings.fileName()).dir().filePath("desktop-task-history.sqlite3"))
{
    applyProgramMemoryLimit(settings);
    desktopTheme().restore(settings);
    ui->setupUi(this);
    desktopTheme().bindStyle(this, QStringLiteral(":/styles/MainWindow.qss"));
    ui->brandMark->setPixmap(windowIcon().pixmap(ui->brandMark->size(), ui->brandMark->devicePixelRatioF()));
    setAcceptDrops(true);
    recentFiles = settings.value("general/recentFiles").toStringList();
    setupMenu();
    setupEditor();
    setupExport();
    setupLibraryWindow();
    setupLogWindow();
    setupDocumentOptions();
    setupPreviewSession();
    setupTaskDialog();
    showDocument(-1);
    appendLog(tr("就绪"));
}

MainWindow::~MainWindow()
{
    tasks.shutdown();
    // The library widgets cancel their tasks during destruction. Their queue must still exist.
    libraryWindow->removeEventFilter(this);
    delete libraryWindow;
}

void MainWindow::setupMenu()
{
    ui->menuBar->setNativeMenuBar(false);
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() == QStringLiteral("windows"))
    {
        setupWindowsTitleBar();
    }
#endif
    connect(ui->actionNew, &QAction::triggered, this, &MainWindow::newDocument);
    connect(ui->actionOpen, &QAction::triggered, this, &MainWindow::chooseDocument);
    connect(ui->actionSave, &QAction::triggered, this, [this] { saveDocument(activeDocument, false); });
    connect(ui->actionSaveAs, &QAction::triggered, this, [this] { saveDocument(activeDocument, true); });
    connect(ui->actionProjectTools, &QAction::triggered, this, &MainWindow::managePortableProject);
    connect(ui->actionInspectTarget, &QAction::triggered, this, &MainWindow::inspectTarget);
    connect(ui->actionTaskHistory, &QAction::triggered, this, &MainWindow::showTaskHistory);
    connect(ui->actionExport, &QAction::triggered, this, [this] { switchWorkspace(Workspace::Export); });
    const auto openSettings = [this](SettingsPage page) {
        if (editSettings(this, settings, page, deviceProbe()))
        {
            applyProgramMemoryLimit(settings);
            updateRecentMenu();
            refreshPreviewMemory();
            updateEditorControls();
            updateOutputControls();
            updateSummaries();
            appendLog(tr("设置已保存"));
            updateLogWindow();
        }
    };
    connect(ui->actionGeneralSettings, &QAction::triggered, this, [openSettings] { openSettings(SettingsPage::General); });
    connect(ui->actionPerformance, &QAction::triggered, this, [openSettings]
    {
        openSettings(SettingsPage::Performance);
    });
    connect(ui->actionLanguage, &QAction::triggered, this, [openSettings] { openSettings(SettingsPage::Language); });
    ui->libraryManagementButton->setToolTip(QStringLiteral("%1 (%2)").arg(
        ui->libraryManagementButton->accessibleName(),
        ui->actionLibrarySettings->shortcut().toString(QKeySequence::NativeText)));
    addAction(ui->actionLibrarySettings);
    connect(ui->libraryManagementButton, &QToolButton::clicked, ui->actionLibrarySettings, &QAction::trigger);
    connect(ui->actionLibrarySettings, &QAction::enabledChanged, ui->libraryManagementButton, &QToolButton::setEnabled);
    connect(ui->actionLibrarySettings, &QAction::triggered, this, &MainWindow::showLibraryWindow);
    connect(ui->normalizeImagesButton, &QToolButton::clicked, this, &MainWindow::normalizeLibraryImages);
    connect(ui->actionLibrarySettings, &QAction::enabledChanged, ui->normalizeImagesButton, &QToolButton::setEnabled);
    connect(ui->actionDeveloperOptions, &QAction::triggered, this, [openSettings] { openSettings(SettingsPage::Developer); });
    connect(ui->actionAbout, &QAction::triggered, this, &MainWindow::showAbout);
    connect(ui->actionCheckUpdates, &QAction::triggered, this, &MainWindow::checkUpdates);
    connect(ui->editWorkspaceButton, &QToolButton::clicked, this, [this] { switchWorkspace(Workspace::Edit); });
    connect(ui->exportWorkspaceButton, &QToolButton::clicked, this, [this] { switchWorkspace(Workspace::Export); });
    updateRecentMenu();
}

void MainWindow::switchWorkspace(Workspace workspace)
{
    ui->workspaces->setCurrentIndex(static_cast<int>(workspace));
    const QList<QToolButton *> buttons{ui->editWorkspaceButton, ui->exportWorkspaceButton};
    buttons[static_cast<int>(workspace)]->setChecked(true);
    if (workspace == Workspace::Export)
    {
        updateSummaries();
        refreshExportPreview();
    }
}

void MainWindow::newDocument()
{
    if (busy()) return;
    const auto path = QFileDialog::getOpenFileName(this, tr("选择目标图"), {},
        tr("图片 (*.png *.jpg *.jpeg *.webp *.tif *.tiff *.bmp *.jxl *.avif);;所有文件 (*)"));
    if (path.isEmpty()) return;

    LibraryEntry selected;
    if (chooseProjectLibrary(selected, true, libraries.defaultId()))
    {
        openBoundPath(path, &selected);
    }
}

void MainWindow::addDocument(Document document)
{
    document.id = nextDocumentId++;
    QString format;
    try
    {
        auto source = mosaicraft::openImageSource(document.target.toStdString());
        const auto &meta = source->metadata();
        format = QString::fromStdString(meta.format);
        document.sourceSize = {int(meta.width), int(meta.height)};
        document.targetPreview = PreviewImage::openImageSource(std::move(source));
    }
    catch (const std::exception &error)
    {
        appendLog(QString::fromUtf8(error.what()));
    }
    auto &options = document.options;
    if (document.projectTile.isValid() && !options.contains("tileWidth"))
    {
        options["tileWidth"] = document.projectTile.width();
        options["tileHeight"] = document.projectTile.height();
    }
    if (document.sourceSize.isValid())
    {
        if (!options.contains("targetWidth"))
        {
            options["targetWidth"] = document.sourceSize.width();
        }
        if (!options.contains("targetHeight"))
        {
            options["targetHeight"] = document.sourceSize.height();
        }
    }
    if (options["outputFormat"].toString().isEmpty())
    {
        options["outputFormat"] = QStringList{"jpg", "webp", "tiff", "jxl", "avif"}.contains(format)
            ? format : QStringLiteral("png");
    }
    const auto caption = documentName(document);
    documents.append(std::move(document));
    const QSignalBlocker blocked(ui->projectTabs);
    const int index = ui->projectTabs->addTab(caption);
    ui->projectTabs->setCurrentIndex(index);
    showDocument(index);
    switchWorkspace(Workspace::Edit);
}

QString MainWindow::documentName(const Document &document) const
{
    QString name = tr("未命名工程");
    if (!document.file.isEmpty())
    {
        name = QFileInfo(document.file).completeBaseName();
    }
    else if (!document.manifest.isEmpty())
    {
        name = QFileInfo(document.manifest).dir().dirName();
    }
    else if (!document.target.isEmpty())
    {
        name = QFileInfo(document.target).completeBaseName();
    }
    return document.dirty ? name + " *" : name;
}

void MainWindow::showDocument(int index)
{
    activeDocument = index >= 0 && index < documents.size() ? index : -1;
    const auto document = activeDocument >= 0 ? &documents[activeDocument] : nullptr;
    refreshPreviewMemory();
    applyOptions(document ? document->options : defaultOptions);
    if (document) documents[activeDocument].selectedTile = -1;
    ui->candidateList->clear();
    updateEditorControls();
    updateOutputControls();
    updateSummaries();
    refreshCanvas();
    refreshExportPreview();
    if (document) updateTab();
    else setWindowTitle(QStringLiteral("Mosaicraft"));
}

void MainWindow::updateTab()
{
    if (activeDocument < 0)
    {
        return;
    }
    const auto caption = documentName(documents[activeDocument]);
    ui->projectTabs->setTabText(activeDocument, caption);
    ui->projectTabs->setTabToolTip(activeDocument, documents[activeDocument].file);
    setWindowTitle(tr("%1 — Mosaicraft").arg(caption));
}

bool MainWindow::saveDocument(int index, bool saveAs)
{
    if (index < 0 || index >= documents.size() || busy())
    {
        return false;
    }
    auto &document = documents[index];
    auto path = document.file;
    if (saveAs || path.isEmpty())
    {
        path = QFileDialog::getSaveFileName(this, tr("保存工程"), path, tr("Mosaicraft 工程 (*.mscproj)"));
        if (path.isEmpty())
        {
            return false;
        }
        if (!path.endsWith(projectSuffix, Qt::CaseInsensitive))
        {
            path += projectSuffix;
        }
        const auto duplicate = std::find_if(documents.cbegin(), documents.cend(), [&](const Document &other) {
            return &other != &document && other.file == path;
        });
        if (duplicate != documents.cend())
        {
            QMessageBox::warning(this, windowTitle(), tr("该工程已在另一个标签页打开。"));
            return false;
        }
    }
    QSaveFile file(path);
    const auto database = document.manifest.isEmpty() ? documentLibrary(document) : QString{};
    const auto body = QJsonDocument(QJsonObject{{"type", projectType}, {"schemaVersion", 1},
                                                {"target", document.target}, {"portableProject", document.manifest},
                                                {"library", database.isEmpty() ? document.library : database},
                                                {"libraryId", document.libraryId}, {"libraryRoot", document.libraryRoot},
                                                {"libraryManaged", document.libraryManaged}, {"layout", document.layout},
                                                {"edits", document.edits}, {"options", document.options}}).toJson();
    if (!file.open(QIODevice::WriteOnly) || file.write(body) != body.size() || !file.commit())
    {
        QMessageBox::warning(this, windowTitle(), tr("无法保存工程。%1").arg(file.errorString()));
        return false;
    }
    document.file = QFileInfo(path).absoluteFilePath();
    document.dirty = false;
    ui->projectTabs->setTabText(index, documentName(document));
    rememberFile(document.file);
    updateTab();
    appendLog(tr("工程已保存"));
    return true;
}

void MainWindow::chooseDocument()
{
    if (busy()) return;
    const auto path = QFileDialog::getOpenFileName(this, tr("打开工程或目标图"), {},
        tr("Mosaicraft 工程和图片 (*.mscproj project.json index.html *.png *.jpg *.jpeg *.webp *.tif *.tiff *.bmp *.jxl *.avif);;所有文件 (*)"));
    if (!path.isEmpty())
    {
        openPath(path);
    }
}

bool MainWindow::openPath(const QString &path)
{
    return openBoundPath(path, nullptr);
}

bool MainWindow::openBoundPath(const QString &path, const LibraryEntry *binding, bool previewPortable)
{
    if (busy())
    {
        return false;
    }
    const QFileInfo info(path);
    const auto filename = info.fileName();
    const bool desktopProject = !info.isDir() && filename.endsWith(projectSuffix, Qt::CaseInsensitive);
    const bool portable = info.isDir() || filename == "project.json" || filename == "index.html";
    if (!desktopProject && !portable && !isImage(info))
    {
        QMessageBox::warning(this, windowTitle(), tr("无法打开此文件。请选择 .mscproj 工程、便携工程清单或图片。"));
        return false;
    }

    Document document;
    const auto absolute = info.absoluteFilePath();
    bool hasStoredBinding = false;
    if (desktopProject)
    {
        const auto body = readDocument(absolute, 16LL * 1024 * 1024);
        if (body["type"].toString() != projectType || body["schemaVersion"].toInt() != 1)
        {
            QMessageBox::warning(this, windowTitle(), tr("工程文件无效或版本不受支持。"));
            return false;
        }
        document.file = absolute;
        document.target = body["target"].toString();
        document.manifest = body["portableProject"].toString();
        document.options = body["options"].toObject();
        document.options.remove("brightnessJitter");
        document.library = body["library"].toString();
        document.libraryId = body["libraryId"].toString();
        document.libraryRoot = body["libraryRoot"].toString();
        hasStoredBinding = body.contains("libraryRoot");
        document.libraryManaged = body["libraryManaged"].toBool();
        if (!document.library.isEmpty() && document.libraryRoot.isEmpty())
        {
            document.libraryRoot = QFileInfo(document.library).isDir()
                ? normalizedLibraryPath(document.library) : libraryRootForDatabase(document.library);
            document.libraryManaged = isManagedLibraryRoot(document.libraryRoot) ||
                (!QFileInfo(document.library).isDir() &&
                 !sameLibraryPath(QFileInfo(document.library).absolutePath(), document.libraryRoot));
            if (const auto *entry = libraries.findRoot(document.libraryRoot);
                entry && (document.libraryManaged || QFileInfo(document.library).isDir() ||
                          sameLibraryPath(document.library, libraryDatabaseAt(entry->root, entry->managed))))
            {
                document.libraryId = entry->id;
            }
        }
        document.edits = body["edits"].toArray();
        document.layout = body["layout"].toString();
    }
    else if (portable)
    {
        document.manifest = info.isDir() ? QDir(absolute).filePath("project.json") : info.dir().filePath("project.json");
    }
    else
    {
        document.target = absolute;
        document.dirty = true;
    }
    for (int index = 0; index < documents.size(); ++index)
    {
        const auto &other = documents[index];
        if ((desktopProject && other.file == absolute) || (portable && other.manifest == document.manifest && other.file.isEmpty()))
        {
            ui->projectTabs->setCurrentIndex(index);
            rememberFile(absolute);
            switchWorkspace(Workspace::Edit);
            return true;
        }
    }
    if (!document.manifest.isEmpty())
    {
        const auto manifest = readDocument(document.manifest, 128LL * 1024 * 1024);
        const auto target = containedFile(QFileInfo(document.manifest).absolutePath(), manifest["target"].toString());
        if (manifest["type"].toString() != "mosaicraft-project" || target.isEmpty())
        {
            QMessageBox::warning(this, windowTitle(), tr("未找到有效的便携工程或包内目标图。ZIP 必须先解压。"));
            return false;
        }
        const auto grid = manifest["grid"].toObject();
        document.target = target;
        document.projectGrid = {grid["columns"].toInt(), grid["rows"].toInt()};
        document.projectTile = sizeFromArray(manifest["outputTile"]);
        const auto restore = [&](const char *field, const QJsonValue &value) {
            if (!value.isUndefined() && !document.options.contains(field)) document.options.insert(field, value);
        };
        const auto restoreSize = [&](const char *width, const char *height, QSize size) {
            if (size.isEmpty()) return;
            restore(width, size.width());
            restore(height, size.height());
        };
        restoreSize("targetWidth", "targetHeight", sizeFromArray(manifest["targetPreparation"].toObject()["resize"]));
        restoreSize("matchWidth", "matchHeight", sizeFromArray(grid["matchTile"]));
        const auto appearance = manifest["appearance"].toObject();
        restore("targetBlend", appearance["targetBlend"]);
        const auto seed = manifest["seed"].toInteger(-1);
        // Older desktop files could record a seed override. Only the manifest is authoritative.
        document.options["seedEdit"] = seed >= 0 && seed <= 4294967295LL ? QString::number(seed) : QString{};
    }
    if (document.target.isEmpty())
    {
        QMessageBox::warning(this, windowTitle(), tr("该工程没有目标图。"));
        return false;
    }
    const bool restorePreview = !document.manifest.isEmpty();
    if (!restorePreview && document.libraryRoot.isEmpty() && document.library.isEmpty() &&
        !hasStoredBinding)
    {
        if (const auto *entry = binding ? binding : libraries.find(libraries.defaultId()))
        {
            bindLibrary(document, *entry);
            // Persist the first binding of a legacy project through its normal save flow.
            if (desktopProject)
            {
                document.dirty = true;
            }
        }
    }
    addDocument(std::move(document));
    rememberFile(absolute);
    if (restorePreview && previewPortable)
    {
        generatePreview();
    }
    return true;
}

bool MainWindow::confirmClose(int index)
{
    if (!documents[index].dirty)
    {
        return true;
    }
    const auto reply = QMessageBox::question(this, windowTitle(), tr("要保存“%1”的更改吗？").arg(documentName(documents[index])),
                                            QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
    return reply == QMessageBox::Discard || (reply == QMessageBox::Save && saveDocument(index, false));
}

void MainWindow::closeDocument(int index)
{
    if (busy() || index < 0 || index >= documents.size() || !confirmClose(index))
    {
        return;
    }
    if (documents[index].id == editorOwner) closePreviewSession();
    const int previous = activeDocument;
    {
        const QSignalBlocker blocked(ui->projectTabs);
        documents.removeAt(index);
        ui->projectTabs->removeTab(index);
    }
    if (documents.isEmpty())
    {
        showDocument(-1);
    }
    else
    {
        const int current = qMin(index < previous ? previous - 1 : previous, documents.size() - 1);
        const QSignalBlocker blocked(ui->projectTabs);
        ui->projectTabs->setCurrentIndex(current);
        showDocument(current);
    }
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    if (busy() || startupTask)
    {
        event->ignore();
        if (!closing) stopTasks();
        return;
    }
    for (int index = 0; index < documents.size(); ++index)
    {
        if (!confirmClose(index))
        {
            event->ignore();
            return;
        }
    }
    startupLibraryChecks.clear();
    const auto startupId = startupLibraryId;
    cancelStartupLibraryCheck(startupId);
    libraryWindow->hide();
    logWindow->hide();
    event->accept();
}

void MainWindow::rememberFile(const QString &path)
{
    recentFiles.removeAll(path);
    recentFiles.prepend(path);
    updateRecentMenu();
}

void MainWindow::updateRecentMenu()
{
    const int limit = qBound(0, settings.value("general/recentLimit", 10).toInt(), 30);
    recentFiles.removeIf([](const QString &path) { return path.endsWith(".mosaicdraft", Qt::CaseInsensitive); });
    recentFiles = recentFiles.mid(0, limit);
    settings.setValue("general/recentFiles", recentFiles);
    ui->recentMenu->clear();
    if (recentFiles.isEmpty())
    {
        ui->recentMenu->addAction(ui->actionNoRecent);
        return;
    }
    for (const auto &path : recentFiles)
    {
        auto display = nativePath(path);
        if (display.size() > 90)
        {
            display = display.left(32) + QStringLiteral("…") + display.right(52);
        }
        auto action = ui->recentMenu->addAction(display.replace("&", "&&"));
        action->setToolTip(nativePath(path));
        connect(action, &QAction::triggered, this, [this, path] {
            if (!QFileInfo::exists(path))
            {
                QMessageBox::information(this, windowTitle(), tr("该文件已移动或删除。"));
                recentFiles.removeAll(path);
                updateRecentMenu();
                return;
            }
            openPath(path);
        });
    }
}

bool MainWindow::eventFilter(QObject *object, QEvent *event)
{
    if (event->type() == QEvent::Resize || event->type() == QEvent::Move)
    {
        if (object == ui->workspaceRoot && taskDialog->parentWidget() == this)
        {
            taskDialog->setGeometry(ui->workspaceRoot->geometry());
        }
        else if (object == libraryWindow && taskDialog->parentWidget() == libraryWindow)
        {
            taskDialog->setGeometry(libraryUi->libraryContent->geometry());
        }
    }
    if (object == libraryWindow && event->type() == QEvent::WindowStateChange &&
        libraryWindow->isVisible() && !closing && job.type == Job::Library && !taskDialog->isHidden())
    {
        const bool wasMinimized = static_cast<QWindowStateChangeEvent *>(event)->oldState().testFlag(Qt::WindowMinimized);
        const bool minimized = libraryWindow->isMinimized();
        if (minimized != wasMinimized)
        {
            showTaskDialog(minimized ? this : static_cast<QWidget *>(libraryWindow));
        }
    }
    return handleCanvasEvent(object, event) || QMainWindow::eventFilter(object, event);
}

void MainWindow::dragEnterEvent(QDragEnterEvent *event)
{
    if (!busy() && ui->workspaces->currentWidget() == ui->editPage &&
        event->mimeData()->hasUrls() && event->mimeData()->urls().size() == 1 &&
        event->mimeData()->urls().front().isLocalFile())
    {
        event->acceptProposedAction();
    }
}

void MainWindow::dropEvent(QDropEvent *event)
{
    if (!busy() && event->mimeData()->hasUrls() && event->mimeData()->urls().size() == 1 &&
        openPath(event->mimeData()->urls().front().toLocalFile()))
    {
        event->acceptProposedAction();
    }
}

void MainWindow::setupDocumentOptions()
{
    defaultOptions = captureOptions();
    for (auto field : fields)
    {
        if (const auto dimension = qobject_cast<DimensionEdit *>(field))
        {
            connect(dimension, &DimensionEdit::valueChanged, this, &MainWindow::formChanged);
        }
        else if (const auto edit = qobject_cast<QLineEdit *>(field))
        {
            connect(edit, &QLineEdit::textChanged, this, &MainWindow::formChanged);
        }
        else if (const auto spin = qobject_cast<QSpinBox *>(field))
        {
            connect(spin, &QSpinBox::valueChanged, this, &MainWindow::formChanged);
        }
        else if (const auto decimal = qobject_cast<QDoubleSpinBox *>(field))
        {
            connect(decimal, &QDoubleSpinBox::valueChanged, this, &MainWindow::formChanged);
        }
        else if (const auto combo = qobject_cast<QComboBox *>(field))
        {
            connect(combo, &QComboBox::currentIndexChanged, this, &MainWindow::formChanged);
        }
        else if (const auto button = qobject_cast<QAbstractButton *>(field))
        {
            connect(button, &QAbstractButton::toggled, this, &MainWindow::formChanged);
        }
    }
}

QJsonObject MainWindow::captureOptions() const
{
    QJsonObject options;
    auto avif = nlohmann::json::object();
    mosaicraft::writeAvifOptions(avif, avifOptions);
    if (!avif.empty())
    {
        options["avif"] = QJsonDocument::fromJson(QByteArray::fromStdString(avif.dump())).object();
    }
    for (auto field : fields)
    {
        const auto key = field->objectName();
        if (const auto dimension = qobject_cast<DimensionEdit *>(field)) options[key] = dimension->value();
        else if (const auto edit = qobject_cast<QLineEdit *>(field)) options[key] = edit->text();
        else if (const auto spin = qobject_cast<QSpinBox *>(field)) options[key] = spin->value();
        else if (const auto decimal = qobject_cast<QDoubleSpinBox *>(field)) options[key] = decimal->value();
        else if (const auto combo = qobject_cast<QComboBox *>(field)) options[key] = combo->currentData().toString();
        else if (const auto button = qobject_cast<QAbstractButton *>(field)) options[key] = button->isChecked();
    }
    // 不把随格式变化的默认值保存为手动设置，否则切换格式或恢复文档后会固定旧质量。
    if (!outputQualityExplicit)
    {
        options.remove("outputQuality");
    }
    return options;
}

void MainWindow::applyOptions(const QJsonObject &options)
{
    outputQualityExplicit = options.contains("outputQuality");
    // AVIF options are stored canonically in avifOptions and synchronized with the inline collapsible controls.
    avifOptions = {};
    const auto avif = options.value("avif").toObject();
    if (!avif.isEmpty())
    {
        mosaicraft::AvifEncodingOptions restored;
        mosaicraft::RequestError error;
        const auto values = nlohmann::json::parse(QJsonDocument(avif).toJson(QJsonDocument::Compact).constData());
        if (mosaicraft::readAvifOptions(values, restored, error))
        {
            avifOptions = restored;
        }
    }
    syncAvifControls();
    for (auto field : fields)
    {
        const QSignalBlocker blocked(field);
        const auto key = field->objectName();
        const auto value = options.value(key);
        const auto fallback = defaultOptions.value(key);
        if (const auto dimension = qobject_cast<DimensionEdit *>(field)) dimension->setValue(value.toInt(fallback.toInt()));
        else if (const auto edit = qobject_cast<QLineEdit *>(field)) edit->setText(value.toString(fallback.toString()));
        else if (const auto spin = qobject_cast<QSpinBox *>(field)) spin->setValue(value.toInt(fallback.toInt()));
        else if (const auto decimal = qobject_cast<QDoubleSpinBox *>(field)) decimal->setValue(value.toDouble(fallback.toDouble()));
        else if (const auto combo = qobject_cast<QComboBox *>(field))
        {
            auto choice = value.toString(fallback.toString());
            // Keep saved projects on FP64 instead of falling back to the first item.
            if (combo == ui->scoreMode && choice == QStringLiteral("compatible"))
            {
                choice = QStringLiteral("FP64");
            }
            const int index = combo->findData(choice);
            combo->setCurrentIndex(qMax(0, index));
        }
        else if (const auto button = qobject_cast<QAbstractButton *>(field)) button->setChecked(value.toBool(fallback.toBool()));
    }
    updateEditorAspectRatios();
}

void MainWindow::formChanged()
{
    if (activeDocument < 0)
    {
        return;
    }
    auto &document = documents[activeDocument];
    if (sender() == ui->outputQuality)
    {
        outputQualityExplicit = true;
    }
    const auto savedBlend = document.options.value("targetBlend");
    document.options = captureOptions();
    if (!document.manifest.isEmpty() && sender() != ui->targetBlend && savedBlend.isDouble())
    {
        document.options.insert("targetBlend", savedBlend);
    }
    document.dirty = true;
    if (!previewCurrent() && document.selectedTile >= 0)
    {
        document.selectedTile = -1;
        ui->candidateList->clear();
        refreshCanvas(true);
    }
    updateTab();
    updateEditorControls();
    updateOutputControls();
    updateSummaries();
}

void MainWindow::showAbout()
{
    QMessageBox::about(this, tr("关于 Mosaicraft"),
        QStringLiteral("<p>Mosaicraft Desktop %1</p><p>%2<br>%3</p>"
                       "<p><a href=\"%4\">%5</a></p><p>%6</p>")
            .arg(QCoreApplication::applicationVersion().toHtmlEscaped(),
                 tr("作者：CialloKing、SteveYu000").toHtmlEscaped(),
                 tr("许可证：GNU GPL v3（GPL-3.0-only）").toHtmlEscaped(),
                 repositoryUrl, tr("GitHub 仓库").toHtmlEscaped(),
                 tr("Mosaicraft 对图标与品牌标识保留所有权利，独立使用须经书面许可。").toHtmlEscaped()));
}

void MainWindow::checkUpdates()
{
    ui->actionCheckUpdates->setEnabled(false);
    appendLog(tr("正在检查更新…"));
    QNetworkRequest request(QUrl("https://api.github.com/repos/CialloKing/Mosaicraft/releases/latest"));
    request.setRawHeader("Accept", "application/vnd.github+json");
    request.setHeader(QNetworkRequest::UserAgentHeader, "Mosaicraft Desktop");
    request.setTransferTimeout(10000);
    auto reply = network->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        ui->actionCheckUpdates->setEnabled(true);
        if (closing) return;
        if (reply->error() != QNetworkReply::NoError)
        {
            QMessageBox::warning(this, tr("检查更新"), tr("无法检查更新：%1").arg(reply->errorString()));
            return;
        }
        auto version = QJsonDocument::fromJson(reply->readAll()).object()["tag_name"].toString();
        if (version.startsWith('v')) version.remove(0, 1);
        const auto latest = QVersionNumber::fromString(version);
        const auto current = QVersionNumber::fromString(QCoreApplication::applicationVersion());
        if (latest.isNull())
        {
            QMessageBox::warning(this, tr("检查更新"), tr("没有收到可识别的发布版本。"));
        }
        else if (latest > current)
        {
            if (QMessageBox::question(this, tr("检查更新"), tr("Mosaicraft 已发布 %1。打开发布页？").arg(version)) == QMessageBox::Yes)
            {
                QDesktopServices::openUrl(releasePage);
            }
        }
        else
        {
            QMessageBox::information(this, tr("检查更新"), tr("没有发现更新的 Mosaicraft 发布版本。"));
        }
    });
}
