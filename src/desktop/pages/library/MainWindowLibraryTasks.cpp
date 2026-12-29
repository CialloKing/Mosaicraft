#include "window/MainWindow.h"
#include "libraries/LibraryLocation.h"
#include "core/api/ApiJson.h"
#include "core/library/DatabaseService.h"
#include "LibraryPageData.h"
#include "pages/library/materials/LibraryMaterialsWidget.h"
#include "pages/library/stitch/LibraryStitchWidget.h"
#include "ui_LibraryWindow.h"

#include <QByteArray>
#include <QDateTime>
#include <QFileDialog>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <algorithm>
#include <utility>

using library_page::libraryStamp;
using library_page::displayPath;
using library_page::withSourceWarnings;

void MainWindow::importLibrary()
{
    const auto directory = QFileDialog::getExistingDirectory(libraryWindow, tr("选择要导入的图库目录"));
    if (directory.isEmpty())
    {
        return;
    }
    if (const auto *entry = libraries.findRoot(directory))
    {
        libraryUi->libraryFeedback->setText(tr("目录“%1”已登记为图库“%2”。").arg(displayPath(entry->root), entry->name));
        refreshLibraryPage(entry->id);
        return;
    }
    const auto entry = LibraryRegistry::draft(directory, isManagedLibraryRoot(directory));
    const auto database = libraryDatabaseAt(entry.root, entry.managed);
    if (database.isEmpty())
    {
        libraryUi->libraryFeedback->setText(libraryTaskFailure("library-import", entry, {}, libraryDatabaseUnavailable(entry)));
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
            const auto notice = operation == "library-import" ? tr("已导入图库。") :
                withSourceWarnings(tr("图库已建成。"), result.status.runtime);
            libraryUi->libraryFeedback->setText(notice);
            appendLog(notice);
            refreshLibraryPage(entry.id);
            loadLibrarySummaries();
            loadLibraryThumbnails();
            requestLibraryReport(false);
        }
        else
        {
            const auto reason = operation == "library-import" ? libraries.error()
                : tr("图库文件已生成，可从该目录重新导入。\n%1").arg(libraries.error());
            libraryUi->libraryFeedback->setText(ok ? libraryTaskFailure(operation, entry, task.destination, reason) : error());
            refreshLibraryPage();
        }
    }
    else if (operation == "maintain-library" || operation == "append-library")
    {
        const bool appended = operation == "append-library";
        const bool changed = appended || result.rebuilt.value_or(false);
        if (changed)
        {
            invalidateLibraryPreviews(entry.root);
            librarySummaries.remove(entry.id);
            libraryReports.remove(entry.id);
            libraryThumbs.remove(entry.id);
            if (const auto thumbTask = libraryThumbTasks.take(entry.id))
            {
                tasks.cancel(thumbTask);
            }
            if (libraryMaterialsWidget) libraryMaterialsWidget->invalidate();
            if (libraryStitchWidget) libraryStitchWidget->invalidate();
            if (!entry.check.isEmpty())
            {
                auto updated = entry;
                updated.check = {};
                if (!libraries.store(updated))
                {
                    appendLog(tr("无法清除图库“%1”的旧检查记录。\n%2").arg(entry.name, libraries.error()));
                }
            }
        }
        if (ok)
        {
            const auto notice = withSourceWarnings(appended ? tr("素材已追加。") :
                (changed ? tr("图库已更新。") : tr("来源未变更。")), result.status.runtime);
            libraryUi->libraryFeedback->setText(notice);
            appendLog(notice);
        }
        else
        {
            libraryUi->libraryFeedback->setText(error());
        }
        refreshLibraryPage(entry.id);
        if (changed && !task.cancelRequested)
        {
            loadLibrarySummaries();
            loadLibraryThumbnails();
            requestLibraryReport(false);
        }
    }
    else if (operation == "report-library")
    {
        if (ok && result.stats)
        {
            const auto stats = QJsonDocument::fromJson(QByteArray::fromStdString(
                mosaicraft::databaseStatsToJson(*result.stats).dump())).object();
            libraryReports.insert(entry.id, {{"stamp", libraryStamp(task.destination)}, {"stats", stats}});
            renderLibraryOverview(entry, stats);
            renderLibraryReport(entry, stats);
            libraryUi->libraryFeedback->clear();
        }
        else
        {
            libraryUi->libraryFeedback->setText(error());
        }
    }
    else if (operation == "check-library")
    {
        libraryUi->libraryFeedback->setText(task.cancelRequested && !ok ? message
            : saveLibraryCheck(entry.id, task.destination, ok, result, message));
    }
    if (ok)
    {
        const auto &metrics = result.status.runtime.metrics;
        const auto count = [&](const char *key)
        {
            const auto found = metrics.find(key);
            return found == metrics.end() ? 0 : static_cast<qint64>(found->second);
        };
        const auto cpu = count("smartCropCpuImages");
        const auto cuda = count("smartCropCudaImages");
        const auto vulkan = count("smartCropVulkanImages");
        if (cpu || cuda || vulkan)
        {
            appendLog(tr("智能裁剪推理张数：CPU %1，CUDA %2，Vulkan %3。")
                      .arg(cpu).arg(cuda).arg(vulkan));
        }
    }
    updateEditorControls();
    updateOutputControls();
    updateLibraryActions();
}

QString MainWindow::saveLibraryCheck(const QString &id, const QString &database, bool ok,
                                     const mosaicraft::DesktopLibraryResult &result, const QString &message)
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
    if (!saved)
    {
        return tr("已检查图库“%1”，但检查结果未保存。\n%2").arg(checked.name, libraries.error());
    }
    if (ok)
    {
        return tr("图库完整性检查通过。");
    }
    return tr("图库“%1”发现完整性异常。缺失文件 %L2 个，无法读取 %L3 个，损坏图像 %L4 张，无效特征 %L5 条。")
        .arg(checked.name).arg(health["missingFiles"].toInteger()).arg(health["unreadableFiles"].toInteger())
        .arg(health["corruptImages"].toInteger()).arg(health["invalidFeatures"].toInteger());
}
