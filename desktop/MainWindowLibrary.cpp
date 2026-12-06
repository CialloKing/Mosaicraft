#include "MainWindow.h"

#include "LibraryLocation.h"
#include "ui_MainWindow.h"

#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QJsonDocument>
#include <QListWidget>
#include <QMessageBox>
#include <QProcess>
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
    const auto cli = resolveCli();
    if (cli.isEmpty())
    {
        libraryFeedback->setText(tr("未找到 Mosaicraft CLI。请在「设置 → 通用设置」选择桌面版的程序。"));
        return false;
    }

    job.type = Job::Library;
    job.libraryOperation = operation;
    job.libraryEntry = entry;
    job.makeDefault = makeDefault;
    if (!message.isEmpty())
    {
        setTaskMessage(message);
    }
    updateEditorControls();
    updateOutputControls();
    updateLibraryActions();
    prepareTaskProcess(process);
    const QJsonObject payload{{"op", operation}, {"request", request}};
    process->start(cli, {"desktop-worker"}, QIODevice::ReadWrite);
    process->write(QJsonDocument(payload).toJson(QJsonDocument::Compact) + '\n');
    process->closeWriteChannel();
    return true;
}
