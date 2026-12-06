#include "MainWindow.h"

#include "LibraryLocation.h"
#include "LibraryDialog.h"
#include "ui_MainWindow.h"

#include <QDateTime>
#include <QDesktopServices>
#include <QHeaderView>
#include <QLocale>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QItemSelectionModel>
#include <QListView>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStandardItemModel>
#include <QTableWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <numeric>

namespace
{
QString selection(const QListView *list)
{
    return list->currentIndex().data(Qt::UserRole).toString();
}

QJsonObject libraryStamp(const QString &database)
{
    const QFileInfo info(database), wal(database + "-wal");
    return {{"path", database}, {"size", info.size()}, {"mtime", info.lastModified().toMSecsSinceEpoch()},
            {"walSize", wal.size()}, {"walTime", wal.lastModified().toMSecsSinceEpoch()}};
}

QString displayPath(const QString &path)
{
    return QDir::toNativeSeparators(path);
}
}

void MainWindow::setupLibraryPage()
{
    auto *page = new QVBoxLayout(ui->libraryPage);
    page->setContentsMargins(16, 14, 16, 14);
    auto *columns = new QHBoxLayout;
    columns->setSpacing(16);
    page->addLayout(columns, 1);

    auto *actions = new QVBoxLayout;
    columns->addLayout(actions);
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
    libraryNew = button(tr("新建图库…"), "libraryNewButton");
    libraryImport = button(tr("导入图库…"), "libraryImportButton");
    libraryDefault = button(tr("设为默认"), "libraryDefaultButton");
    libraryRemove = button(tr("移除图库…"), "libraryRemoveButton");
    actions->addSpacing(8);
    section(tr("素材操作"));
    libraryAppend = button(tr("追加素材…"), "libraryAppendButton");
    libraryOpen = button(tr("打开目录"), "libraryOpenButton");
    actions->addSpacing(8);
    section(tr("图库维护"));
    libraryReport = button(tr("图库报告"), "libraryReportButton");
    libraryCheck = button(tr("完整性检查"), "libraryCheckButton");
    librarySync = button(tr("同步来源"), "librarySyncButton");
    librarySettings = button(tr("图库设置…"), "librarySettingsButton");
    actions->addStretch();

    libraryViews = new QStackedWidget(ui->libraryPage);
    columns->addWidget(libraryViews, 1);
    libraryOverview = new QWidget(libraryViews);
    libraryViews->addWidget(libraryOverview);
    auto *items = new QVBoxLayout(libraryOverview);
    items->setContentsMargins(0, 0, 0, 0);
    libraryHeading = new QLabel(ui->libraryPage);
    libraryHeading->setProperty("sectionTitle", true);
    items->addWidget(libraryHeading);
    libraryList = new QListView(libraryOverview);
    libraryModel = new QStandardItemModel(libraryList);
    libraryList->setModel(libraryModel);
    libraryList->setEditTriggers(QAbstractItemView::NoEditTriggers);
    libraryList->setObjectName("libraryList");
    libraryList->setAccessibleName(tr("我的图库"));
    libraryList->setWordWrap(true);
    libraryList->setSpacing(5);
    libraryList->setStyleSheet("QListView::item { padding: 9px 14px; border-radius: 5px; }");
    items->addWidget(libraryList, 1);
    libraryFeedback = new QLabel(ui->libraryPage);
    libraryFeedback->setTextFormat(Qt::PlainText);
    libraryFeedback->setWordWrap(true);
    // Keep task feedback visible when the report replaces the list.
    page->addWidget(libraryFeedback);

    libraryReportPage = new QWidget(libraryViews);
    auto *report = new QVBoxLayout(libraryReportPage);
    report->setContentsMargins(0, 0, 0, 0);
    auto *header = new QHBoxLayout;
    auto *back = new QPushButton(tr("返回图库"), libraryReportPage);
    reportHeading = new QLabel(libraryReportPage);
    reportHeading->setTextFormat(Qt::PlainText);
    reportHeading->setProperty("sectionTitle", true);
    header->addWidget(back);
    header->addWidget(reportHeading, 1);
    report->addLayout(header);
    reportHealth = new QLabel(libraryReportPage);
    reportHealth->setWordWrap(true);
    report->addWidget(reportHealth);
    auto *plots = new QHBoxLayout;
    const auto table = [&](const QString &label, const QStringList &labels, bool showRows) {
        auto *panel = new QVBoxLayout;
        auto *title = new QLabel(label, libraryReportPage);
        title->setProperty("sectionTitle", true);
        panel->addWidget(title);
        auto *table = new QTableWidget(0, labels.size(), libraryReportPage);
        table->setAccessibleName(label);
        table->setHorizontalHeaderLabels(labels);
        table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
        table->verticalHeader()->setVisible(showRows);
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->setSelectionMode(QAbstractItemView::NoSelection);
        table->setAlternatingRowColors(true);
        panel->addWidget(table);
        plots->addLayout(panel, showRows ? 2 : 1);
        return table;
    };
    reportColors = table(tr("平均 LAB 色相分布"), {tr("色系"), tr("数量"), tr("占比")}, false);
    QStringList bands;
    for (int band = 0; band < 8; ++band)
    {
        bands.append(tr("%1–%2").arg(band * 12.5).arg((band + 1) * 12.5));
    }
    reportCoverage = table(tr("亮度 L* 与色系覆盖"), bands, true);
    report->addLayout(plots, 1);
    libraryViews->addWidget(libraryReportPage);
    connect(back, &QPushButton::clicked, this, [this] {
        libraryViews->setCurrentWidget(libraryOverview);
        updateLibraryActions();
    });

    connect(libraryImport, &QPushButton::clicked, this, &MainWindow::importLibrary);
    connect(libraryNew, &QPushButton::clicked, this, &MainWindow::createLibrary);
    connect(librarySettings, &QPushButton::clicked, this, &MainWindow::editLibrary);
    connect(libraryAppend, &QPushButton::clicked, this, &MainWindow::appendLibrary);
    connect(librarySync, &QPushButton::clicked, this, &MainWindow::syncLibrary);
    connect(libraryReport, &QPushButton::clicked, this, &MainWindow::showLibraryReport);
    connect(libraryCheck, &QPushButton::clicked, this, &MainWindow::checkSelectedLibrary);
    connect(libraryList->selectionModel(), &QItemSelectionModel::currentChanged, this, &MainWindow::updateLibraryActions);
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
                cancelStartupLibraryCheck(id);
                librarySummaries.remove(id);
                libraryReports.remove(id);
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
    updateLibraryActions();
}

void MainWindow::refreshLibraryPage(const QString &select)
{
    if (!select.isEmpty() && select != selection(libraryList))
    {
        libraryViews->setCurrentWidget(libraryOverview);
    }
    const auto selected = select.isEmpty() ? selection(libraryList) : select;
    const QSignalBlocker blocker(libraryList->selectionModel());
    libraryModel->clear();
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
            const auto width = summary["width"].toInt();
            const auto height = summary["height"].toInt();
            const auto divisor = std::gcd(width, height);
            detail = tr("%1 × %2 · %L3 张素材").arg(width).arg(height).arg(summary["total"].toInteger());
            if (divisor > 0)
            {
                detail += QStringLiteral(" · %1:%2").arg(width / divisor).arg(height / divisor);
            }
        }
        QString checked = tr("尚未检查");
        const auto check = entry.check;
        if (!db.isEmpty() && check["database"].toString() == db)
        {
            const auto time = QDateTime::fromString(check["at"].toString(), Qt::ISODate).toLocalTime();
            checked = tr("%1 · %2").arg(check["ok"].toBool() ? tr("检查通过") : tr("检查有异常"),
                                        QLocale().toString(time, QLocale::ShortFormat));
            if (check.contains("bytes"))
            {
                checked += tr(" · %1").arg(QLocale().formattedDataSize(check["bytes"].toInteger()));
            }
        }
        auto *item = new QStandardItem(tr("%1\n%2\n%3 · %4\n%5")
            .arg(name, displayPath(entry.root), type, detail, checked));
        item->setToolTip(displayPath(entry.root));
        item->setData(entry.id, Qt::UserRole);
        libraryModel->appendRow(item);
        if (entry.id == selected)
        {
            libraryList->setCurrentIndex(item->index());
        }
    }
    const auto count = libraryModel->rowCount();
    if (count && !libraryList->currentIndex().isValid())
    {
        libraryList->setCurrentIndex(libraryModel->index(0, 0));
    }
    libraryHeading->setText(tr("我的图库 · %L1 个").arg(count));
    const auto emptyHint = tr("新建或导入图库即可开始。");
    if (count == 0 && libraryFeedback->text().isEmpty())
    {
        libraryFeedback->setText(emptyHint);
    }
    else if (count != 0 && libraryFeedback->text() == emptyHint)
    {
        libraryFeedback->clear();
    }
    updateLibraryActions();
}

void MainWindow::updateLibraryActions()
{
    const auto *entry = libraries.find(selection(libraryList));
    const bool enabled = entry && !busy();
    const bool management = libraryViews->currentWidget() == libraryOverview;
    libraryOpen->setEnabled(enabled && QFileInfo(entry->root).isDir());
    libraryDefault->setEnabled(enabled && management && entry->id != libraries.defaultId() &&
                               !libraryDatabaseAt(entry->root, entry->managed).isEmpty() &&
                               !librarySummaries.value(entry->id).contains("error"));
    libraryRemove->setEnabled(enabled && management);
    librarySettings->setEnabled(enabled && management);
    libraryAppend->setEnabled(enabled && management && !entry->managed && !libraryDatabaseAt(entry->root, false).isEmpty());
    librarySync->setEnabled(enabled && management && entry->managed && !entry->source.isEmpty());
    libraryNew->setEnabled(!busy() && management);
    libraryImport->setEnabled(!busy() && management);
    const bool available = enabled && !libraryDatabaseAt(entry->root, entry->managed).isEmpty();
    libraryReport->setEnabled(available && management);
    libraryCheck->setEnabled(available);
}

void MainWindow::loadLibrarySummaries()
{
    for (const auto &entry : libraries.entries())
    {
        const auto database = libraryDatabaseAt(entry.root, entry.managed);
        if (!database.isEmpty() && librarySummaries.value(entry.id)["stamp"] != libraryStamp(database))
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
        auto summary = ok ? result : QJsonObject{{"error", libraryFailure(result, message)}};
        summary["stamp"] = libraryStamp(task.destination);
        librarySummaries.insert(entry.id, summary);
        refreshLibraryPage();
        loadLibrarySummaries();
    }
    else if (operation == "library-import" || operation == "build-library" || operation == "create-managed-library")
    {
        auto registered = entry;
        if (operation == "library-import")
        {
            registered.options.size = {result["width"].toInt(), result["height"].toInt()};
        }
        if (ok && libraries.store(registered, task.makeDefault))
        {
            if (operation == "library-import")
            {
                auto summary = result;
                summary["stamp"] = libraryStamp(task.destination);
                librarySummaries.insert(entry.id, summary);
            }
            libraryFeedback->setText(operation == "library-import" ? tr("已导入图库。") : tr("图库已建成。"));
            refreshLibraryPage(entry.id);
            loadLibrarySummaries();
        }
        else
        {
            libraryFeedback->setText(ok && operation != "library-import"
                ? tr("图库已建成，可重新导入。%1").arg(libraries.error()) : (ok ? libraries.error() : libraryFailure(result, message)));
            refreshLibraryPage();
        }
    }
    else if (operation == "maintain-library" || operation == "append-library")
    {
        const bool appended = operation == "append-library";
        const bool changed = appended || result["state"].toString() == "rebuilt";
        if (changed)
        {
            // Append recovery can change paths even when processing new files fails.
            invalidateLibraryPreviews(entry.root);
            librarySummaries.remove(entry.id);
            libraryReports.remove(entry.id);
            if (!entry.check.isEmpty())
            {
                auto updated = entry;
                updated.check = {};
                if (!libraries.store(updated))
                {
                    appendLog(libraries.error());
                }
            }
            libraryViews->setCurrentWidget(libraryOverview);
        }
        if (ok)
        {
            libraryFeedback->setText(appended ? tr("素材已追加。") :
                                     (changed ? tr("图库已同步。") : tr("来源未变更。")));
        }
        else
        {
            libraryFeedback->setText(message);
        }
        refreshLibraryPage(entry.id);
        if (changed && !task.cancelRequested)
        {
            loadLibrarySummaries();
        }
    }
    else if (operation == "report-library")
    {
        if (ok)
        {
            libraryReports.insert(entry.id, {{"stamp", libraryStamp(task.destination)}, {"stats", result["stats"]}});
            renderLibraryReport(entry, result["stats"].toObject());
            libraryFeedback->clear();
        }
        else
        {
            libraryFeedback->setText(message);
        }
    }
    else if (operation == "check-library")
    {
        libraryFeedback->setText(saveLibraryCheck(entry.id, task.destination, ok, result, message));
    }
    updateEditorControls();
    updateOutputControls();
    updateLibraryActions();
}

QString MainWindow::saveLibraryCheck(const QString &id, const QString &database, bool ok, const QJsonObject &result,
                                    const QString &message)
{
    const auto *entry = libraries.find(id);
    if (!entry || libraryDatabaseAt(entry->root, entry->managed) != database)
    {
        return {};
    }
    if (!result.contains("health") || (!ok && result["diagnostic"].toObject()["code"] != "library_integrity_failed"))
    {
        return libraryFailure(result, message);
    }

    auto checked = *entry;
    checked.check = {{"ok", ok}, {"at", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
                     {"database", database}, {"health", result["health"]}};
    if (result.contains("bytes"))
    {
        checked.check.insert("bytes", result["bytes"]);
    }
    const auto saved = libraries.store(checked);
    if (saved)
    {
        startupLibraryChecks.removeAll(id);
    }
    if (ui->workspaces->currentWidget() == ui->libraryPage)
    {
        refreshLibraryPage();
        if (saved && selection(libraryList) == id && libraryViews->currentWidget() == libraryReportPage &&
            libraryReports.contains(id))
        {
            renderLibraryReport(checked, libraryReports.value(id)["stats"].toObject());
        }
    }
    return saved ? (ok ? tr("图库完整性检查通过。") : tr("发现文件或特征异常，详情见图库报告。")) : libraries.error();
}

void MainWindow::createLibrary()
{
    LibraryEntry entry;
    bool makeDefault = false;
    if (!editLibraryEntry(this, entry, true, makeDefault, resolveCli()))
    {
        return;
    }
    if (libraries.findRoot(entry.root))
    {
        libraryFeedback->setText(tr("该图库已在列表中。"));
        return;
    }
    runLibraryTask(entry.managed ? "create-managed-library" : "build-library", libraryBuildRequest(entry),
                   tr("正在建库…"), entry, makeDefault);
}

void MainWindow::editLibrary()
{
    const auto *entry = libraries.find(selection(libraryList));
    if (!entry)
    {
        return;
    }
    auto edited = *entry;
    const auto summary = librarySummaries.value(edited.id);
    if (edited.managed && edited.source.isEmpty() && summary.contains("width"))
    {
        edited.options.size = {summary["width"].toInt(), summary["height"].toInt()};
    }
    bool makeDefault = false;
    if (editLibraryEntry(this, edited, false, makeDefault, resolveCli()))
    {
        const auto *current = libraries.find(edited.id);
        if (!current)
        {
            refreshLibraryPage();
            return;
        }
        // Keep a check that completed while the settings dialog was open.
        edited.check = current->check;
        const auto saved = libraries.store(edited);
        if (saved && !edited.checkOnStartup)
        {
            cancelStartupLibraryCheck(edited.id);
        }
        libraryFeedback->setText(saved ? tr("图库设置已保存。") : libraries.error());
        refreshLibraryPage(edited.id);
    }
}

void MainWindow::appendLibrary()
{
    const auto *entry = libraries.find(selection(libraryList));
    if (!entry || entry->managed)
    {
        return;
    }
    auto append = *entry;
    const auto source = QFileDialog::getExistingDirectory(this, tr("选择要追加的素材目录"), append.source);
    if (source.isEmpty() ||
        QMessageBox::question(this, tr("追加素材"),
            tr("将素材追加到“%1”？已有编号文件名可能重排，素材 ID 和使用统计会保留。").arg(append.name),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
    {
        return;
    }
    append.source = normalizedLibraryPath(source);
    runLibraryTask("append-library", libraryBuildRequest(append, true), tr("正在追加素材…"), append);
}

void MainWindow::syncLibrary()
{
    const auto *entry = libraries.find(selection(libraryList));
    if (!entry || !entry->managed)
    {
        return;
    }
    if (!QFileInfo(entry->source).isDir())
    {
        libraryFeedback->setText(tr("原始素材目录不可用。请在图库设置中选择来源。"));
        return;
    }
    runLibraryTask("maintain-library", libraryBuildRequest(*entry), tr("正在同步来源…"), *entry);
}

QString MainWindow::libraryFailure(const QJsonObject &result, const QString &message) const
{
    if (result["code"] == "library_incompatible" ||
        result["diagnostic"].toObject()["code"] == "library_incompatible")
    {
        return tr("图库结构不兼容或已损坏。旧版文件式图库请在新目录重建。%1").arg(message);
    }
    return message;
}

void MainWindow::checkSelectedLibrary()
{
    if (const auto *entry = libraries.find(selection(libraryList)))
    {
        const auto database = libraryDatabaseAt(entry->root, entry->managed);
        if (!database.isEmpty())
        {
            runLibraryTask("check-library", {{"dbPath", database}, {"root", entry->root}},
                           tr("正在检查图库文件和特征…"), *entry);
        }
    }
}

void MainWindow::showLibraryReport()
{
    if (const auto *entry = libraries.find(selection(libraryList)))
    {
        const auto database = libraryDatabaseAt(entry->root, entry->managed);
        if (database.isEmpty())
        {
            return;
        }
        const auto cached = libraryReports.value(entry->id);
        if (cached["stamp"] == libraryStamp(database))
        {
            renderLibraryReport(*entry, cached["stats"].toObject());
            updateLibraryActions();
            return;
        }
        runLibraryTask("report-library", {{"dbPath", database}}, tr("正在统计图库覆盖…"), *entry);
    }
}
