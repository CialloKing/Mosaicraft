#include "window/MainWindow.h"
#include "libraries/LibraryLocation.h"
#include "LibraryMaterialsWidget.h"
#include "pages/library/stitch/LibraryStitchWidget.h"
#include "core/library/DatabaseService.h"
#include "ui_LibraryWindow.h"

#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QJsonArray>
#include <QMessageBox>

using namespace mosaicraft;

void MainWindow::showLibraryMaterials()
{
    if (!libraries.find(selectedLibraryId))
    {
        return;
    }
    setLibraryTab(1);
}

void MainWindow::exportLibraryUsage(const QString &database, const QString &selectionMode)
{
    if (database.isEmpty() || busy())
    {
        return;
    }
    const auto directory = QFileDialog::getSaveFileName(libraryWindow, tr("指定素材导出目录"), {}, tr("所有文件 (*)"),
        nullptr, QFileDialog::DontConfirmOverwrite);
    if (directory.isEmpty())
    {
        return;
    }
    if (QFileInfo::exists(directory))
    {
        QMessageBox::warning(libraryWindow, tr("导出筛选素材"), tr("请选择尚不存在的目录。"));
        return;
    }
    DatabaseUsageExportRequest request{selectionMode.toStdString(), database.toStdString(), directory.toStdString(), true};
    runToolTask(true, tr("正在导出图库素材…"), [request](auto &, auto &runtime)
    {
        auto result = DatabaseService().exportUsage(request, &runtime);
        if (result.exportInfo.failedCount && !result.exportInfo.errors.empty())
        {
            result.status.message += "\n" + result.exportInfo.errors.front();
        }
        return DesktopToolResult{std::move(result.status), {{"count", result.exportInfo.exportedCount},
                                                           {"skipped", result.exportInfo.skippedCount}}};
    }, [this](const DesktopToolResult &value)
    {
        libraryUi->libraryFeedback->setText(tr("已导出 %L1 张素材，跳过 %L2 张。")
            .arg(value.data["count"].toInt()).arg(value.data["skipped"].toInt()));
    });
}

void MainWindow::purgeLibraryRecords()
{
    const auto *entry = libraries.find(selectedLibraryId);
    if (!entry)
    {
        return;
    }
    DatabasePurgeRequest request;
    request.dbPath = libraryDatabaseAt(entry->root, entry->managed).toStdString();
    if (request.dbPath.empty())
    {
        return;
    }
    request.complete = true;
    runToolTask(true, tr("正在查找缺失素材…"), [request](auto &, auto &runtime)
    {
        auto result = DatabaseService().purge(request, &runtime);
        QJsonArray rows;
        for (const auto &item : result.purge.orphanPreview)
        {
            rows.append(QJsonObject{{"id", item.id}, {"path", QString::fromStdString(item.filePath)}});
        }
        return DesktopToolResult{std::move(result.status), {{"rows", rows},
            {"key", QString::fromStdString(result.purge.assetKey)}}};
    }, [this, entry = *entry, request](const DesktopToolResult &result) mutable
    {
        const auto rows = result.data["rows"].toArray();
        if (rows.isEmpty())
        {
            libraryUi->libraryFeedback->setText(tr("没有确认缺失的素材记录。"));
            return;
        }
        request.dryRun = false;
        request.confirm = true;
        request.assetKey = result.data["key"].toString().toStdString();
        request.approvedIds.emplace();
        QStringList paths;
        for (const auto &value : rows)
        {
            const auto item = value.toObject();
            request.approvedIds->push_back(item["id"].toInt());
            paths.append(QDir::toNativeSeparators(item["path"].toString()));
        }
        QMessageBox confirm(QMessageBox::Warning, tr("清理缺失记录"),
            tr("清理以下 %L1 张缺失素材的记录及其使用统计？").arg(rows.size()),
            QMessageBox::Yes | QMessageBox::No, libraryWindow);
        confirm.setDetailedText(paths.join('\n'));
        confirm.setDefaultButton(QMessageBox::No);
        if (confirm.exec() != QMessageBox::Yes)
        {
            return;
        }
        runToolTask(true, tr("正在清理缺失记录…"), [request = std::move(request)](auto &, auto &runtime)
        {
            auto result = DatabaseService().purge(request, &runtime);
            return DesktopToolResult{std::move(result.status), {{"removed", result.purge.removedCount}}};
        }, [this, entry](const DesktopToolResult &value)
        {
            libraryMaterialsChanged(entry, tr("已清理 %L1 条缺失记录。").arg(value.data["removed"].toInt()));
        });
    });
}

void MainWindow::libraryMaterialsChanged(const LibraryEntry &entry, const QString &notice)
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
    auto updated = entry;
    updated.check = {};
    if (!libraries.store(updated))
    {
        appendLog(libraries.error());
    }
    libraryUi->libraryFeedback->setText(notice);
    refreshLibraryPage(entry.id);
    loadLibrarySummaries();
    loadLibraryThumbnails();
    requestLibraryReport(false);
}
