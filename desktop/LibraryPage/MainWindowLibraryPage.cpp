#include "MainWindow.h"

#include "LibraryLocation.h"
#include "ui_MainWindow.h"

#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalBlocker>
#include <QUrl>
#include <QVBoxLayout>

namespace
{
QString selection(const QListWidget *list)
{
    const auto *item = list->currentItem();
    return item ? item->data(Qt::UserRole).toString() : QString{};
}

QString displayPath(const QString &path)
{
    return QDir::toNativeSeparators(path);
}
}

void MainWindow::setupLibraryPage()
{
    auto *layout = new QHBoxLayout(ui->libraryPage);
    layout->setContentsMargins(16, 14, 16, 14);
    layout->setSpacing(16);

    auto *actions = new QVBoxLayout;
    layout->addLayout(actions);
    const auto section = [&](const QString &text) {
        auto *title = new QLabel(text, ui->libraryPage);
        title->setProperty("sectionTitle", true);
        actions->addWidget(title);
    };
    const auto button = [&](const QString &text, const char *name) {
        auto *control = new QPushButton(text, ui->libraryPage);
        control->setObjectName(QString::fromLatin1(name));
        actions->addWidget(control);
        return control;
    };
    section(tr("图库管理"));
    auto *import = button(tr("导入图库…"), "libraryImportButton");
    libraryDefault = button(tr("设为默认"), "libraryDefaultButton");
    libraryRemove = button(tr("移除图库…"), "libraryRemoveButton");
    actions->addSpacing(8);
    section(tr("素材操作"));
    libraryOpen = button(tr("打开目录"), "libraryOpenButton");
    actions->addStretch();

    auto *items = new QVBoxLayout;
    layout->addLayout(items, 1);
    libraryHeading = new QLabel(ui->libraryPage);
    libraryHeading->setProperty("sectionTitle", true);
    items->addWidget(libraryHeading);
    libraryList = new QListWidget(ui->libraryPage);
    libraryList->setObjectName("libraryList");
    libraryList->setAccessibleName(tr("我的图库"));
    libraryList->setWordWrap(true);
    libraryList->setSpacing(5);
    libraryList->setStyleSheet("QListWidget::item { padding: 9px 14px; border-radius: 5px; }");
    items->addWidget(libraryList, 1);
    libraryFeedback = new QLabel(ui->libraryPage);
    libraryFeedback->setTextFormat(Qt::PlainText);
    libraryFeedback->setWordWrap(true);
    items->addWidget(libraryFeedback);

    connect(import, &QPushButton::clicked, this, &MainWindow::importLibrary);
    connect(libraryList, &QListWidget::currentItemChanged, this, &MainWindow::updateLibraryActions);
    connect(libraryOpen, &QPushButton::clicked, this, [this] {
        if (const auto *entry = libraries.find(selection(libraryList)))
        {
            const auto database = libraryDatabaseAt(entry->root, entry->managed);
            const auto directory = database.isEmpty() ? entry->root : QFileInfo(database).absolutePath();
            if (!QDesktopServices::openUrl(QUrl::fromLocalFile(directory)))
            {
                libraryFeedback->setText(tr("无法打开图库目录。"));
            }
        }
    });
    connect(libraryDefault, &QPushButton::clicked, this, [this] {
        const auto id = selection(libraryList);
        if (const auto *entry = libraries.find(id))
        {
            const auto copy = *entry;
            libraryFeedback->setText(libraries.store(copy, true) ? tr("已设置默认图库。") : libraries.error());
            refreshLibraryPage(id);
        }
    });
    connect(libraryRemove, &QPushButton::clicked, this, [this] {
        const auto id = selection(libraryList);
        const auto *entry = libraries.find(id);
        if (entry && QMessageBox::question(this, tr("移除图库"),
                 tr("从列表移除“%1”？图库文件会保留。").arg(entry->name),
                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes)
        {
            if (libraries.remove(id))
            {
                librarySummaries.remove(id);
                libraryFeedback->setText(tr("已移除图库。"));
            }
            else
            {
                libraryFeedback->setText(libraries.error());
            }
            refreshLibraryPage();
        }
    });
    libraryFeedback->setText(libraries.error());
    refreshLibraryPage();
}

void MainWindow::refreshLibraryPage(const QString &select)
{
    const auto selected = select.isEmpty() ? selection(libraryList) : select;
    const QSignalBlocker blocker(libraryList);
    libraryList->clear();
    for (const auto &entry : libraries.entries())
    {
        const auto name = entry.id == libraries.defaultId() ? tr("%1（默认）").arg(entry.name) : entry.name;
        const auto type = entry.managed ? tr("托管图库") : tr("独立图库");
        const auto summary = librarySummaries.value(entry.id);
        const auto db = libraryDatabaseAt(entry.root, entry.managed);
        QString detail = db.isEmpty() ? (entry.managed && !entry.source.isEmpty() && !isManagedLibraryRoot(entry.root)
                                            ? tr("待更新") : tr("不可用")) : tr("待读取摘要");
        if (!db.isEmpty() && summary.contains("error"))
        {
            detail = summary["error"].toString();
        }
        else if (!db.isEmpty() && summary.contains("total"))
        {
            detail = tr("%1 × %2 · %L3 张素材").arg(summary["width"].toInt())
                         .arg(summary["height"].toInt()).arg(summary["total"].toInteger());
        }
        auto *item = new QListWidgetItem(tr("%1\n%2\n%3 · %4").arg(name, displayPath(entry.root), type, detail), libraryList);
        item->setToolTip(displayPath(entry.root));
        item->setData(Qt::UserRole, entry.id);
        if (entry.id == selected)
        {
            libraryList->setCurrentItem(item);
        }
    }
    if (libraryList->count() && !libraryList->currentItem())
    {
        libraryList->setCurrentRow(0);
    }
    libraryHeading->setText(tr("我的图库 · %L1 个").arg(libraryList->count()));
    if (libraryList->count() == 0 && libraryFeedback->text().isEmpty())
    {
        libraryFeedback->setText(tr("导入已有图库即可开始。"));
    }
    updateLibraryActions();
}

void MainWindow::updateLibraryActions()
{
    const auto *entry = libraries.find(selection(libraryList));
    const bool enabled = entry && !busy();
    libraryOpen->setEnabled(enabled && QFileInfo(entry->root).isDir());
    libraryDefault->setEnabled(enabled && entry->id != libraries.defaultId() &&
                               !libraryDatabaseAt(entry->root, entry->managed).isEmpty());
    libraryRemove->setEnabled(enabled);
}

void MainWindow::loadLibrarySummaries()
{
    for (const auto &entry : libraries.entries())
    {
        const auto database = libraryDatabaseAt(entry.root, entry.managed);
        if (!database.isEmpty() && librarySummaries.value(entry.id)["database"].toString() != database)
        {
            runLibraryTask("library-summary", {{"dbPath", database}}, {}, entry);
            return;
        }
    }
}

void MainWindow::importLibrary()
{
    const auto directory = QFileDialog::getExistingDirectory(this, tr("选择要导入的图库目录"));
    if (directory.isEmpty())
    {
        return;
    }
    if (const auto *entry = libraries.findRoot(directory))
    {
        libraryFeedback->setText(tr("该图库已在列表中。"));
        refreshLibraryPage(entry->id);
        return;
    }
    const auto entry = LibraryRegistry::draft(directory, isManagedLibraryRoot(directory));
    const auto database = libraryDatabaseAt(entry.root, entry.managed);
    if (database.isEmpty())
    {
        libraryFeedback->setText(tr("该目录没有可用的图库。"));
        return;
    }
    runLibraryTask("library-import", {{"dbPath", database}}, tr("正在读取图库…"), entry);
}

void MainWindow::finishLibraryTask(const JobState &task, bool ok, const QJsonObject &result, const QString &message)
{
    const auto &entry = task.libraryEntry;
    const auto operation = task.libraryOperation;
    if (operation == "library-summary")
    {
        librarySummaries.insert(entry.id, ok ? result : QJsonObject{{"database", result["database"].toString(
            libraryDatabaseAt(entry.root, entry.managed))}, {"error", message}});
        refreshLibraryPage();
        loadLibrarySummaries();
    }
    else if (operation == "library-import")
    {
        if (ok && libraries.store(entry))
        {
            librarySummaries.insert(entry.id, result);
            libraryFeedback->setText(tr("已导入图库。"));
            refreshLibraryPage(entry.id);
        }
        else
        {
            libraryFeedback->setText(ok ? libraries.error() : message);
            refreshLibraryPage();
        }
    }

    updateEditorControls();
    updateOutputControls();
    updateLibraryActions();
}
