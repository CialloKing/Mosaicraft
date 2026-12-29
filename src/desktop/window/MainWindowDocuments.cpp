#include "window/MainWindow.h"
#include "libraries/LibraryLocation.h"
#include "dialogs/Dialogs.h"
#include "canvas/PreviewImage.h"
#include "core/image/ImageSource.h"
#include "pages/edit/DimensionEdit.h"
#include "ui_MainWindow.h"

#include <QAction>
#include <QCloseEvent>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QIODevice>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMessageBox>
#include <QPixmap>
#include <QSettings>
#include <QSignalBlocker>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QStringLiteral>

#include <algorithm>
#include <utility>

namespace
{
constexpr auto projectSuffix = ".mscproj";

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

QString nativePath(const QString &path)
{
    return QDir::toNativeSeparators(path);
}
} // namespace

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
    const auto database = document.manifest.isEmpty() ? documentLibrary(document) : QString{};
    DesktopProject project;
    project.body = {{"target", document.target}, {"portableProject", document.manifest},
                    {"library", database.isEmpty() ? document.library : database},
                    {"libraryId", document.libraryId}, {"libraryRoot", document.libraryRoot},
                    {"libraryManaged", document.libraryManaged}, {"layout", document.layout},
                    {"edits", document.edits}, {"options", document.options}};
    if (document.preview && document.previewInfo && document.previewIds &&
        (index == activeDocument ? matchesSnapshotOptions(document) : document.previewOptionsCurrent))
    {
        project.preview = document.previewInfo;
        project.imageIds = document.previewIds;
        project.overview = document.preview->overview.toImage();
    }
    QString error;
    if (!writeDesktopProject(path, project, error))
    {
        QMessageBox::warning(this, windowTitle(), tr("无法保存工程。%1").arg(error));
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
    QImage savedOverview;
    if (desktopProject)
    {
        auto project = readDesktopProject(absolute);
        const auto &body = project.body;
        if (body.isEmpty())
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
        if (project.damagedPreview)
        {
            appendLog(tr("工程预览快照损坏，已跳过预览。"));
        }
        if (project.preview)
        {
            document.previewInfo = std::move(project.preview);
            document.previewIds = std::move(project.imageIds);
            document.previewGrid = document.previewInfo->grid;
            savedOverview = std::move(project.overview);
            document.preview = PreviewImage::openOverview(document.previewGrid, document.previewInfo->tile,
                                                           QPixmap::fromImage(savedOverview));
            document.view = ViewMode::Result;
        }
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
        if ((manifest["type"].toString() != "mosaicraft-project" || target.isEmpty()) && !document.preview)
        {
            QMessageBox::warning(this, windowTitle(), tr("未找到有效的便携工程或包内目标图。ZIP 必须先解压。"));
            return false;
        }
        const auto grid = manifest["grid"].toObject();
        document.target = manifest["type"].toString() == "mosaicraft-project" ? target : QString{};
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
        if (!document.target.isEmpty())
            document.options["seedEdit"] = seed >= 0 && seed <= 4294967295LL ? QString::number(seed) : QString{};
    }
    if (document.target.isEmpty() && !document.preview)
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
    if (!savedOverview.isNull())
    {
        auto &opened = documents[activeDocument];
        opened.previewOptionsCurrent = matchesSnapshotOptions(opened);
        if (opened.previewOptionsCurrent && opened.targetPreview &&
            (restorePreview || !documentLibrary(opened).isEmpty()))
        {
            startPreview(savedOverview);
        }
        else
        {
            appendLog(tr("仅显示已保存的预览总览。请检查目标图、素材库或工程参数。"));
        }
    }
    else if (restorePreview && previewPortable)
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
