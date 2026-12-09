#include "MainWindow.h"

#include "LibraryLocation.h"
#include "ui_MainWindow.h"

#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QJsonDocument>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QVBoxLayout>

QString MainWindow::documentLibraryRoot(const Document &document) const
{
    if (const auto *entry = libraries.find(document.libraryId))
    {
        return entry->root;
    }
    return document.libraryRoot.isEmpty() && QFileInfo(document.library).isDir()
        ? document.library : document.libraryRoot;
}

QString MainWindow::documentLibrary(const Document &document) const
{
    const auto root = documentLibraryRoot(document);
    if (const auto *entry = libraries.find(document.libraryId))
    {
        return libraryDatabaseAt(root, entry->managed);
    }
    if (document.libraryManaged || document.library.isEmpty())
    {
        return libraryDatabaseAt(root, document.libraryManaged);
    }
    // Legacy projects can point to a database whose filename differs from mosaicraft.db.
    return QFileInfo(document.library).isFile() ? normalizedLibraryPath(document.library)
                                                 : libraryDatabaseAt(root);
}

void MainWindow::bindLibrary(Document &document, const LibraryEntry &entry) const
{
    document.libraryId = entry.id;
    document.libraryRoot = entry.root;
    document.libraryManaged = entry.managed;
    document.library = libraryDatabaseAt(entry.root, entry.managed);
}

bool MainWindow::chooseProjectLibrary(LibraryEntry &entry, bool allowEmpty, const QString &selected)
{
    QDialog dialog(this);
    dialog.setWindowTitle(tr("选择工程图库"));
    dialog.resize(560, 320);
    auto *layout = new QVBoxLayout(&dialog);
    auto *list = new QListWidget(&dialog);
    list->setAccessibleName(dialog.windowTitle());
    layout->addWidget(list);
    for (const auto &library : libraries.entries())
    {
        const auto name = library.id == libraries.defaultId() ? tr("%1（默认）").arg(library.name) : library.name;
        const bool available = !libraryDatabaseAt(library.root, library.managed).isEmpty();
        auto *item = new QListWidgetItem(tr("%1\n%2").arg(available ? name : tr("%1（不可用）").arg(name),
                                                         QDir::toNativeSeparators(library.root)), list);
        item->setData(Qt::UserRole, library.id);
        if (!available)
        {
            item->setFlags(item->flags() & ~Qt::ItemIsEnabled);
        }
        if (library.id == selected && available)
        {
            list->setCurrentItem(item);
        }
    }

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    auto *open = buttons->addButton(tr("浏览目录…"), QDialogButtonBox::ActionRole);
    auto *ok = buttons->button(QDialogButtonBox::Ok);
    const auto choose = [&] {
        const auto *current = list->currentItem();
        if (current && current->flags().testFlag(Qt::ItemIsEnabled))
        {
            entry = *libraries.find(current->data(Qt::UserRole).toString());
            dialog.accept();
        }
    };
    connect(buttons, &QDialogButtonBox::accepted, &dialog, choose);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(list, &QListWidget::itemDoubleClicked, &dialog, choose);
    const auto update = [&] {
        const auto *current = list->currentItem();
        ok->setEnabled(current && current->flags().testFlag(Qt::ItemIsEnabled));
    };
    connect(list, &QListWidget::currentItemChanged, &dialog, update);
    connect(open, &QPushButton::clicked, &dialog, [&] {
        const auto root = QFileDialog::getExistingDirectory(&dialog, tr("选择图库目录"));
        if (root.isEmpty())
        {
            return;
        }
        if (libraryDatabaseAt(root).isEmpty())
        {
            QMessageBox::warning(&dialog, windowTitle(), tr("该目录没有可用的图库。"));
            return;
        }
        const auto *registered = libraries.findRoot(root);
        entry = registered ? *registered : LibraryRegistry::draft(root, isManagedLibraryRoot(root));
        if (!registered)
        {
            entry.id.clear();
        }
        dialog.accept();
    });
    if (allowEmpty)
    {
        auto *skip = buttons->addButton(tr("暂不选择"), QDialogButtonBox::ActionRole);
        connect(skip, &QPushButton::clicked, &dialog, [&] {
            entry = {};
            dialog.accept();
        });
    }
    layout->addWidget(buttons);
    update();
    return dialog.exec() == QDialog::Accepted;
}

bool MainWindow::ensureDocumentLibrary(Document &document)
{
    if (!document.manifest.isEmpty() || !documentLibrary(document).isEmpty())
    {
        return true;
    }
    QMessageBox::information(this, windowTitle(), tr("工程的图库不可用。请选择可用的图库后继续。"));
    LibraryEntry entry;
    if (!chooseProjectLibrary(entry, false, libraries.defaultId()))
    {
        return false;
    }
    bindLibrary(document, entry);
    document.dirty = true;
    updateTab();
    updateSummaries();
    return true;
}

bool MainWindow::runLibraryTask(const QString &operation, mosaicraft::BuildRequest request, const QString &message,
                                const LibraryEntry &entry, bool makeDefault, mosaicraft::DatabaseRequest read)
{
    if (busy())
    {
        return false;
    }
    using Op = mosaicraft::DesktopLibraryOperation;
    const QHash<QString, Op> operations{{"library-summary", Op::Summary}, {"library-import", Op::Import},
        {"report-library", Op::Report}, {"check-library", Op::Check}, {"create-managed-library", Op::CreateManaged},
        {"build-library", Op::Build}, {"append-library", Op::Append}, {"maintain-library", Op::Maintain}};
    const auto kind = operations.constFind(operation);
    if (kind == operations.cend())
    {
        return false;
    }
    job.type = Job::Library;
    job.libraryOperation = operation;
    job.destination = QString::fromStdString(request.dbPath);
    job.libraryEntry = entry;
    job.makeDefault = makeDefault;
    if (!message.isEmpty())
    {
        taskCancel->setEnabled(true);
        taskCancel->show();
        setTaskMessage(message);
    }
    updateEditorControls();
    updateOutputControls();
    updateLibraryActions();
    read.dbPath = request.dbPath;
    std::optional<DesktopTaskRecord> record;
    if (*kind == Op::Build || *kind == Op::CreateManaged || *kind == Op::Append || *kind == Op::Maintain)
    {
        record = buildTaskRecord(operation, request, entry);
    }
    jobTask = submitTask([input = mosaicraft::DesktopLibraryRequest{*kind, std::move(request), std::move(read)}](auto &, auto &runtime)
    {
        return mosaicraft::runDesktopLibrary(input, runtime);
    }, [this](quint64 id, DesktopTaskResult result)
    {
        finishJob(id, std::move(result));
    }, false, std::move(record));
    if (operation == "library-summary")
    {
        showTaskProgress(jobTask, {"reading_library"});
    }
    return true;
}

mosaicraft::BuildRequest MainWindow::libraryReadRequest(const QString &database, const QString &root)
{
    mosaicraft::BuildRequest request;
    request.dbPath = database.toStdString();
    request.outputDir = root.toStdString();
    return request;
}

mosaicraft::BuildRequest MainWindow::libraryBuildRequest(const LibraryEntry &entry, bool append) const
{
    using namespace mosaicraft;
    const auto &options = entry.options;
    BuildRequest request;
    request.inputDir = entry.source.toStdString();
    request.outputDir = entry.root.toStdString();
    request.recursive = options.recursive;
    request.encoding.jpgQuality = options.jpegQuality;
    request.encoding.pngLevel = options.pngLevel;
    request.threads = qBound(0, settings.value("preferences/threads", 0).toInt(), 256);
    request.backend = parseBackend(settings.value("preferences/backend", "auto").toString().toStdString());
    const auto device = settings.value("preferences/device").toString();
    if (!device.isEmpty())
    {
        request.device = device.toStdString();
    }
    if (options.webpQuality > 0)
    {
        request.encoding.webpQuality = options.webpQuality;
    }
    request.appendMode = append;
    request.resourceMonitor = settings.value("preferences/monitorLibrary", false).toBool();
    request.benchmark = append && settings.value("preferences/benchmarkAppend", false).toBool();
    if (append)
    {
        request.dbPath = libraryDatabaseAt(entry.root, false).toStdString();
    }
    else
    {
        request.normalizeWidth = options.size.width();
        request.normalizeHeight = options.size.height();
        request.cropMode = parseCropMode(options.cropMode.toStdString()).value_or(CropMode::Center);
        if (request.cropMode != CropMode::Center)
        {
            request.cropDevice = parseCropDevice(options.cropDevice.toStdString());
            const auto policy = request.cropDevice.value_or(CropDevice::Auto);
            if (smartCropCudaSessionsAvailable() && (policy == CropDevice::Auto || policy == CropDevice::Cuda))
            {
                const auto sessions = qBound(0, settings.value("preferences/cropSessions", 0).toInt(), 8);
                if (sessions)
                {
                    request.cudaSessions = sessions;
                }
                request.cudaRetune = !sessions && settings.value("preferences/cropRetune", false).toBool();
            }
        }
    }
    return request;
}

void MainWindow::invalidateLibraryPreviews(const QString &root)
{
    bool closeSession = false;
    for (auto &document : documents)
    {
        if (document.manifest.isEmpty() && sameLibraryPath(documentLibraryRoot(document), root))
        {
            document.previewRequest = {};
            document.selectedTile = -1;
            closeSession = closeSession || document.id == editorOwner;
        }
    }
    if (closeSession)
    {
        closePreviewSession();
        refreshCanvas(true);
    }
    updateSummaries();
}
