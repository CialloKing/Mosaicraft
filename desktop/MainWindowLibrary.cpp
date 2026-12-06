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
#include <QProcess>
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

bool MainWindow::runLibraryTask(const QString &operation, const QJsonObject &request, const QString &message,
                                const LibraryEntry &entry, bool makeDefault)
{
    if (busy())
    {
        return false;
    }
    const auto database = request["dbPath"].toString();
    const auto cli = resolveCli();
    if (cli.isEmpty())
    {
        libraryFeedback->setText(libraryTaskFailure(operation, entry, database, libraryCliUnavailable()));
        return false;
    }

    job.type = Job::Library;
    job.libraryOperation = operation;
    job.destination = database;
    job.libraryEntry = entry;
    job.makeDefault = makeDefault;
    prepareTaskProcess(process);
    if (!libraryTaskControl->isValid())
    {
        const auto reason = tr("无法在“%1”创建图库任务临时目录。%2")
                                .arg(QDir::toNativeSeparators(QStandardPaths::writableLocation(QStandardPaths::TempLocation)),
                                     libraryTaskControl->errorString());
        job = {};
        libraryTaskControl.reset();
        libraryFeedback->setText(libraryTaskFailure(operation, entry, database, reason));
        return false;
    }
    if (!entry.id.isEmpty() && startupLibraryId == entry.id &&
        (operation == "append-library" || operation == "maintain-library" || operation == "check-library"))
    {
        cancelStartupLibraryCheck(entry.id);
        startupLibraryChecks.prepend(entry.id);
    }
    if (!message.isEmpty())
    {
        taskCancel->setEnabled(true);
        taskCancel->show();
        setTaskMessage(message);
    }
    else if (operation == "library-summary")
    {
        showTaskProgress(process, {{"stage", "reading_library"}});
    }
    updateEditorControls();
    updateOutputControls();
    updateLibraryActions();
    startLibraryWorker(process, cli, operation, request);
    return true;
}

QString MainWindow::libraryCliUnavailable() const
{
    const auto configured = settings.value("general/cli").toString();
    if (!configured.isEmpty())
    {
        const QFileInfo file(configured);
        return tr("命令行程序“%1”%2。请在「设置 → 通用设置」重新选择程序。")
            .arg(QDir::toNativeSeparators(file.absoluteFilePath()),
                 file.exists() ? tr("不是可执行文件") : tr("不存在"));
    }
    return tr("在客户端目录“%1”和系统 PATH 中均未找到 Mosaicraft CLI。请在「设置 → 通用设置」选择程序。")
        .arg(QDir::toNativeSeparators(QCoreApplication::applicationDirPath()));
}

void MainWindow::startLibraryWorker(QProcess *child, const QString &cli, const QString &operation,
                                    const QJsonObject &request)
{
    const QJsonObject payload{{"op", operation}, {"request", request}, {"progress", true}, {"progressRequestId", 1}};
    child->start(cli, {"desktop-worker"}, QIODevice::ReadWrite);
    child->write(QJsonDocument(payload).toJson(QJsonDocument::Compact) + '\n');
    child->closeWriteChannel();
}

QJsonObject MainWindow::libraryBuildRequest(const LibraryEntry &entry, bool append) const
{
    const auto &options = entry.options;
    QJsonObject request{{"inputDir", entry.source}, {"outputDir", entry.root}, {"recursive", options.recursive},
                        {"jpgQuality", options.jpegQuality}, {"pngLevel", options.pngLevel},
                        {"threads", qBound(0, settings.value("preferences/threads", 0).toInt(), 256)},
                        {"backend", settings.value("preferences/backend", "auto").toString()}};
    const auto device = settings.value("preferences/device").toString();
    if (!device.isEmpty())
    {
        request.insert("device", device);
    }
    if (options.webpQuality > 0)
    {
        request.insert("webpQuality", options.webpQuality);
    }
    if (append)
    {
        request.insert("dbPath", libraryDatabaseAt(entry.root, false));
        request.insert("appendMode", true);
    }
    else
    {
        request.insert("normalizeWidth", options.size.width());
        request.insert("normalizeHeight", options.size.height());
        if (options.cropMode != "center")
        {
            request.insert("cropMode", options.cropMode);
            request.insert("cropDevice", options.cropDevice);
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
