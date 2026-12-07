#include "MainWindow.h"
#include "core/ApiJson.h"
#include <QJsonDocument>

#include "LibraryLocation.h"
#include "LibraryDialog.h"
#include "core/ManagedLibrary.h"

#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QHeaderView>
#include <QLocale>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QItemSelectionModel>
#include <QLabel>
#include <QListView>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStandardItemModel>
#include <QTableWidget>
#include <QTextDocument>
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

void MainWindow::setupLibraryWindow()
{
    libraryWindow = new QDialog(this, Qt::Window);
    libraryWindow->setObjectName("libraryWindow");
    libraryWindow->setWindowTitle(tr("图库管理"));
    libraryWindow->setAttribute(Qt::WA_QuitOnClose, false);
    libraryWindow->resize(960, 620);
    libraryContent = new QWidget(libraryWindow);
    auto *windowLayout = new QVBoxLayout(libraryWindow);
    windowLayout->setContentsMargins(0, 0, 0, 0);
    windowLayout->addWidget(libraryContent);
    auto *page = new QVBoxLayout(libraryContent);
    page->setContentsMargins(16, 14, 16, 14);
    auto *columns = new QHBoxLayout;
    columns->setSpacing(16);
    page->addLayout(columns, 1);

    auto *actions = new QVBoxLayout;
    columns->addLayout(actions);
    const auto section = [&](const QString &text) {
        auto *title = new QLabel(text, libraryContent);
        title->setProperty("sectionTitle", true);
        actions->addWidget(title);
    };
    const auto button = [&](const QString &text, const char *name) {
        auto *control = new QPushButton(text, libraryContent);
        control->setObjectName(QString::fromLatin1(name));
        control->setAutoDefault(false);
        actions->addWidget(control);
        return control;
    };
    section(tr("图库"));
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

    libraryViews = new QStackedWidget(libraryContent);
    columns->addWidget(libraryViews, 1);
    libraryOverview = new QWidget(libraryViews);
    libraryViews->addWidget(libraryOverview);
    auto *items = new QVBoxLayout(libraryOverview);
    items->setContentsMargins(0, 0, 0, 0);
    libraryHeading = new QLabel(libraryOverview);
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
    libraryFeedback = new QLabel(libraryContent);
    libraryFeedback->setTextFormat(Qt::PlainText);
    libraryFeedback->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    libraryFeedback->setWordWrap(true);
    // Keep task feedback visible when the report replaces the list.
    page->addWidget(libraryFeedback);

    libraryReportPage = new QWidget(libraryViews);
    auto *report = new QVBoxLayout(libraryReportPage);
    report->setContentsMargins(0, 0, 0, 0);
    auto *header = new QHBoxLayout;
    auto *back = new QPushButton(tr("返回图库"), libraryReportPage);
    back->setAutoDefault(false);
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
                libraryFeedback->setText(tr("系统无法打开图库“%1”的目录“%2”。").arg(entry->name, displayPath(directory)));
            }
        }
    });
    connect(libraryDefault, &QPushButton::clicked, this, [this] {
        const auto id = selection(libraryList);
        if (const auto *entry = libraries.find(id))
        {
            const auto copy = *entry;
            libraryFeedback->setText(libraries.store(copy, true) ? tr("已设置默认图库。")
                : tr("无法将“%1”设为默认图库。\n%2").arg(copy.name, libraries.error()));
            refreshLibraryPage(id);
        }
    });
    connect(libraryRemove, &QPushButton::clicked, this, [this] {
        const auto id = selection(libraryList);
        const auto *entry = libraries.find(id);
        const auto name = entry ? entry->name : QString{};
        if (entry && QMessageBox::question(libraryWindow, tr("移除图库"),
                 tr("从列表移除“%1”？图库文件会保留。").arg(name),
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
                libraryFeedback->setText(tr("无法移除图库“%1”。\n%2").arg(name, libraries.error()));
            }
            refreshLibraryPage();
        }
    });
    libraryFeedback->setText(libraries.error());
    updateLibraryActions();
}

void MainWindow::showLibraryWindow()
{
    const bool opening = !libraryWindow->isVisible();
    if (opening)
    {
        refreshLibraryPage();
    }
    if (libraryWindow->isMinimized())
    {
        libraryWindow->setWindowState(libraryWindow->windowState() & ~Qt::WindowMinimized);
    }
    libraryWindow->show();
    libraryWindow->raise();
    libraryWindow->activateWindow();
    if (opening)
    {
        loadLibrarySummaries();
    }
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
        const auto summaryError = summary["error"].toString();
        const auto db = libraryDatabaseAt(entry.root, entry.managed);
        QString detail = db.isEmpty() ? (entry.managed && !entry.source.isEmpty() && !isManagedLibraryRoot(entry.root)
                                            ? tr("待更新") : tr("不可用")) : tr("待读取摘要");
        if (!db.isEmpty() && !summaryError.isEmpty())
        {
            detail = summaryError.section('\n', 0, 0);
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
        item->setToolTip(Qt::convertFromPlainText(db.isEmpty() ? libraryDatabaseUnavailable(entry)
                                                             : summaryError.isEmpty() ? displayPath(db) : summaryError));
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
            runLibraryTask("library-summary", libraryReadRequest(database), {}, entry);
            return;
        }
    }
}

void MainWindow::importLibrary()
{
    const auto directory = QFileDialog::getExistingDirectory(libraryWindow, tr("选择要导入的图库目录"));
    if (directory.isEmpty())
    {
        return;
    }
    if (const auto *entry = libraries.findRoot(directory))
    {
        libraryFeedback->setText(tr("目录“%1”已登记为图库“%2”。").arg(displayPath(entry->root), entry->name));
        refreshLibraryPage(entry->id);
        return;
    }
    const auto entry = LibraryRegistry::draft(directory, isManagedLibraryRoot(directory));
    const auto database = libraryDatabaseAt(entry.root, entry.managed);
    if (database.isEmpty())
    {
        libraryFeedback->setText(libraryTaskFailure("library-import", entry, {}, libraryDatabaseUnavailable(entry)));
        return;
    }
    runLibraryTask("library-import", libraryReadRequest(database), tr("正在读取图库…"), entry);
}

void MainWindow::finishLibraryTask(const JobState &task, const mosaicraft::DesktopLibraryResult &result, const QString &message)
{
    const bool ok = result.status.ok;
    const auto &entry = task.libraryEntry;
    const auto operation = task.libraryOperation;
    const auto error = [&] {
        return task.cancelRequested ? message : libraryTaskFailure(operation, entry, task.destination,
                                                                   libraryFailure(result.status, message));
    };
    if (operation == "library-summary")
    {
        auto summary = ok ? QJsonObject{{"width", result.width}, {"height", result.height}, {"total", result.total}}
                          : QJsonObject{{"error", error()}};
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
            registered.options.size = {result.width, result.height};
        }
        if (ok && libraries.store(registered, task.makeDefault))
        {
            if (operation == "library-import")
            {
                QJsonObject summary{{"width", result.width}, {"height", result.height}, {"total", result.total}};
                summary["stamp"] = libraryStamp(task.destination);
                librarySummaries.insert(entry.id, summary);
            }
            const auto notice = operation == "library-import" ? tr("已导入图库。") : tr("图库已建成。");
            libraryFeedback->setText(notice);
            appendLog(notice);
            refreshLibraryPage(entry.id);
            loadLibrarySummaries();
        }
        else
        {
            const auto reason = operation == "library-import" ? libraries.error()
                : tr("图库文件已生成，可从该目录重新导入。\n%1").arg(libraries.error());
            libraryFeedback->setText(ok ? libraryTaskFailure(operation, entry, task.destination, reason) : error());
            refreshLibraryPage();
        }
    }
    else if (operation == "maintain-library" || operation == "append-library")
    {
        const bool appended = operation == "append-library";
        const bool changed = appended || result.rebuilt.value_or(false);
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
                    appendLog(tr("无法清除图库“%1”的旧检查记录。\n%2").arg(entry.name, libraries.error()));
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
            libraryFeedback->setText(error());
        }
        refreshLibraryPage(entry.id);
        if (changed && !task.cancelRequested)
        {
            loadLibrarySummaries();
        }
    }
    else if (operation == "report-library")
    {
        if (ok && result.stats)
        {
            const auto stats = QJsonDocument::fromJson(QByteArray::fromStdString(
                mosaicraft::databaseStatsToJson(*result.stats).dump())).object();
            libraryReports.insert(entry.id, {{"stamp", libraryStamp(task.destination)}, {"stats", stats}});
            renderLibraryReport(entry, stats);
            libraryFeedback->clear();
        }
        else
        {
            libraryFeedback->setText(error());
        }
    }
    else if (operation == "check-library")
    {
        libraryFeedback->setText(task.cancelRequested && !ok ? message
            : saveLibraryCheck(entry.id, task.destination, ok, result, message));
    }
    updateEditorControls();
    updateOutputControls();
    updateLibraryActions();
}

QString MainWindow::saveLibraryCheck(const QString &id, const QString &database, bool ok, const mosaicraft::DesktopLibraryResult &result,
                                    const QString &message)
{
    const auto *entry = libraries.find(id);
    if (!entry)
    {
        return {};
    }
    const auto current = libraryDatabaseAt(entry->root, entry->managed);
    if (current != database)
    {
        const auto reason = current.isEmpty() ? libraryDatabaseUnavailable(*entry)
            : tr("检查期间图库数据库已更换为“%1”。请重新检查。").arg(displayPath(current));
        return libraryTaskFailure("check-library", *entry, database, reason);
    }
    if (!result.health || (!ok && result.status.runtime.diagnostic.code != "library_integrity_failed"))
    {
        return libraryTaskFailure("check-library", *entry, database, libraryFailure(result.status, message));
    }

    const auto health = QJsonDocument::fromJson(QByteArray::fromStdString(
        mosaicraft::databaseHealthToJson(*result.health).dump())).object();
    auto checked = *entry;
    checked.check = {{"ok", ok}, {"at", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
                     {"database", database}, {"health", health}};
    if (result.bytes)
    {
        checked.check.insert("bytes", qint64(*result.bytes));
    }
    const auto saved = libraries.store(checked);
    if (saved)
    {
        startupLibraryChecks.removeAll(id);
    }
    if (libraryWindow->isVisible())
    {
        refreshLibraryPage();
    }
    if (saved && selection(libraryList) == id && libraryViews->currentWidget() == libraryReportPage &&
        libraryReports.contains(id))
    {
        renderLibraryReport(checked, libraryReports.value(id)["stats"].toObject());
    }
    if (!saved)
    {
        return tr("已检查图库“%1”，但检查结果未保存。\n%2").arg(checked.name, libraries.error());
    }
    if (ok)
    {
        return tr("图库完整性检查通过。");
    }
    return tr("图库“%1”发现完整性异常。缺失文件 %L2 个，无法读取 %L3 个，损坏图像 %L4 张，无效特征 %L5 条。详情见图库报告。")
        .arg(checked.name).arg(health["missingFiles"].toInteger()).arg(health["unreadableFiles"].toInteger())
        .arg(health["corruptImages"].toInteger()).arg(health["invalidFeatures"].toInteger());
}

void MainWindow::createLibrary()
{
    LibraryEntry entry;
    bool makeDefault = false;
    if (!editLibraryEntry(libraryWindow, entry, true, makeDefault, deviceProbe()))
    {
        return;
    }
    if (const auto *existing = libraries.findRoot(entry.root))
    {
        libraryFeedback->setText(tr("目录“%1”已登记为图库“%2”。").arg(displayPath(existing->root), existing->name));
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
    if (editLibraryEntry(libraryWindow, edited, false, makeDefault, deviceProbe()))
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
        libraryFeedback->setText(saved ? tr("图库设置已保存。")
            : tr("无法保存图库“%1”的设置。\n%2").arg(edited.name, libraries.error()));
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
    const auto source = QFileDialog::getExistingDirectory(libraryWindow, tr("选择要追加的素材目录"), append.source);
    if (source.isEmpty() ||
        QMessageBox::question(libraryWindow, tr("追加素材"),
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
        const auto reason = entry->source.isEmpty() ? tr("尚未设置原始素材目录。请在图库设置中选择来源。")
            : tr("原始素材目录“%1”不存在或无法访问。请在图库设置中重新选择来源。").arg(displayPath(entry->source));
        libraryFeedback->setText(libraryTaskFailure("maintain-library", *entry, {}, reason));
        return;
    }
    runLibraryTask("maintain-library", libraryBuildRequest(*entry), tr("正在同步来源…"), *entry);
}

QString MainWindow::libraryFailure(const mosaicraft::ServiceResult &result, const QString &message) const
{
    const auto &diagnostic = result.runtime.diagnostic;
    const auto code = QString::fromStdString(diagnostic.code);
    QStringList details;
    if (code == "library_incompatible")
    {
        details.append(tr("图库数据库结构或特征与当前版本不兼容。若来自旧版，请在新目录重建图库。"));
    }
    else if (code == "library_lock_access_denied")
    {
        details.append(tr("系统拒绝访问图库操作锁。请检查程序是否有权限在图库目录创建文件及读写锁文件。"));
    }
    else if (code == "library_lock_busy")
    {
        details.append(tr("图库操作锁被其他任务占用。请等待检查、建库或同步等操作结束后重试。"));
    }
    else if (code == "library_lock_sharing_violation")
    {
        details.append(tr("其他程序打开了图库锁文件，并限制共享访问。请关闭占用该文件的程序后重试。"));
    }
    else if (code == "library_lock_read_only")
    {
        details.append(tr("图库所在的存储位置为只读。请将图库移到可写位置后重试。"));
    }
    else if (code == "library_lock_disk_full")
    {
        details.append(tr("图库所在位置的可用空间不足。请释放空间或检查磁盘配额后重试。"));
    }
    else if (code == "library_lock_path_invalid")
    {
        details.append(tr("无法定位图库操作锁。请检查目录路径、盘符或网络共享是否仍然可用。"));
    }
    else if (code == "library_lock_path_conflict")
    {
        details.append(tr("图库锁文件的位置存在同名目录。请检查下方路径并处理命名冲突。"));
    }
    else if (code == "library_lock_open_failed")
    {
        details.append(tr("无法创建或打开图库锁文件。请查看下方的系统错误和文件路径。"));
    }
    else if (code == "library_lock_failed")
    {
        details.append(tr("图库锁文件已打开，但系统无法加锁。请查看下方的系统错误。"));
    }
    const auto detail = QString::fromStdString(diagnostic.message);
    if (!message.isEmpty())
    {
        details.append(message);
    }
    if (!detail.isEmpty() && !message.contains(detail))
    {
        details.append(detail);
    }
    QStringList identifiers;
    if (!code.isEmpty())
    {
        identifiers.append(tr("错误代码 %1").arg(code));
    }
    const auto stage = QString::fromStdString(diagnostic.stage);
    if (!stage.isEmpty())
    {
        identifiers.append(tr("阶段 %1").arg(stage));
    }
    const auto field = QString::fromStdString(diagnostic.field);
    if (!field.isEmpty())
    {
        identifiers.append(tr("字段 %1").arg(field));
    }
    if (!identifiers.isEmpty())
    {
        details.append(identifiers.join(QStringLiteral(" · ")));
    }
    const auto path = QString::fromStdString(diagnostic.path);
    if (!path.isEmpty())
    {
        details.append(tr("错误涉及的路径“%1”。").arg(displayPath(path)));
    }
    return details.join('\n');
}

QString MainWindow::libraryTaskFailure(const QString &operation, const LibraryEntry &entry, const QString &database,
                                      const QString &reason) const
{
    const QPair<QString, QString> actions[] =
    {
        {"library-summary", tr("读取摘要")},
        {"library-import", tr("导入")},
        {"build-library", tr("新建")},
        {"create-managed-library", tr("新建")},
        {"append-library", tr("追加素材")},
        {"maintain-library", tr("同步来源")},
        {"report-library", tr("生成报告")},
        {"check-library", tr("完整性检查")}
    };
    auto action = operation;
    for (const auto &[key, label] : actions)
    {
        if (key == operation)
        {
            action = label;
            break;
        }
    }

    QStringList details{tr("图库“%1”的%2操作失败。").arg(entry.name, action)};
    if (!entry.root.isEmpty())
    {
        details.append(tr("图库目录“%1”。").arg(displayPath(entry.root)));
    }
    if (!database.isEmpty())
    {
        details.append(tr("数据库“%1”。").arg(displayPath(database)));
    }
    if (!entry.source.isEmpty() && (operation == "build-library" || operation == "create-managed-library" ||
                                    operation == "maintain-library" || operation == "append-library"))
    {
        details.append(tr("素材目录“%1”。").arg(displayPath(entry.source)));
    }
    details.append(reason);
    return details.join('\n');
}

QString MainWindow::libraryDatabaseUnavailable(const LibraryEntry &entry) const
{
    using namespace mosaicraft::managed_library;
    if (!QFileInfo(entry.root).isDir())
    {
        return tr("图库目录“%1”不存在或无法访问。").arg(displayPath(entry.root));
    }
    if (entry.managed)
    {
        const auto pointer = QDir(entry.root).filePath(QString(managedDirectory) + '/' + activeLibraryFile);
        return tr("无法通过“%1”定位有效的托管图库数据库。请检查活动版本文件及其指向的数据库。")
            .arg(displayPath(pointer));
    }
    return tr("图库目录中找不到可用的数据库“%1”。").arg(displayPath(QDir(entry.root).filePath(databaseFile)));
}

void MainWindow::checkSelectedLibrary()
{
    if (const auto *entry = libraries.find(selection(libraryList)))
    {
        const auto database = libraryDatabaseAt(entry->root, entry->managed);
        if (!database.isEmpty())
        {
            runLibraryTask("check-library", libraryReadRequest(database, entry->root),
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
        runLibraryTask("report-library", libraryReadRequest(database), tr("正在统计图库覆盖…"), *entry);
    }
}
