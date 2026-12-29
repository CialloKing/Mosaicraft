#include "window/MainWindow.h"
#include "libraries/LibraryLocation.h"
#include "LibraryDialog.h"
#include "core/library/BuildService.h"
#include "core/output/OutputPublication.h"
#include "pages/library/settings/LibrarySettingsWidget.h"
#include "LibraryPageData.h"
#include "ui_LibraryWindow.h"

#include <QFileDialog>
#include <QFileInfo>
#include <QMessageBox>
#include <QSize>
#include <QString>
#include <QWidget>

#include <algorithm>
#include <utility>

using library_page::displayPath;
using library_page::withSourceWarnings;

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
        libraryUi->libraryFeedback->setText(tr("目录“%1”已登记为图库“%2”。").arg(displayPath(existing->root), existing->name));
        return;
    }
    runLibraryTask(entry.managed ? "create-managed-library" : "build-library", libraryBuildRequest(entry),
                   tr("正在建库…"), entry, makeDefault);
}

void MainWindow::normalizeLibraryImages()
{
    if (busy())
    {
        return;
    }
    LibraryEntry entry;
    bool makeDefault = false;
    if (!editLibraryEntry(this, entry, true, makeDefault, deviceProbe(), true))
    {
        return;
    }
    auto request = libraryBuildRequest(entry);
    request.normalizeOnly = true;
    runNormalization(std::move(request), entry);
}

void MainWindow::runNormalization(mosaicraft::BuildRequest request, const LibraryEntry &entry)
{
    auto record = buildTaskRecord("normalize-library", request, entry);
    runToolTask(false, tr("正在归一化图片…"), [request = std::move(request)](auto &, auto &runtime) mutable
    {
        mosaicraft::OutputPublication output(request.outputDir, true, false, {request.inputDir});
        request.outputDir = output.workPath();
        request.stagedNormalization = true;
        auto status = mosaicraft::BuildService().run(request, runtime);
        if (status.ok)
        {
            output.commit(runtime);
            status.runtime = runtime.snapshot();
        }
        return DesktopToolResult{std::move(status), {}};
    }, [this, directory = entry.root](const DesktopToolResult &result)
    {
        const auto notice = withSourceWarnings(tr("图片归一化完成。输出目录为“%1”。").arg(displayPath(directory)),
                                               result.status.runtime);
        appendLog(notice);
        if (libraryWindow->isVisible())
        {
            libraryUi->libraryFeedback->setText(notice);
        }
        else
        {
            QMessageBox::information(this, tr("批量图片归一化"), notice);
        }
    }, std::move(record));
}

void MainWindow::restoreLibraryParameters(const QString &type, mosaicraft::BuildRequest request,
                                          const QString &id, const QString &name)
{
    using namespace mosaicraft;
    const auto source = QString::fromStdString(request.inputDir);
    if (type == "append-library" || type == "maintain-library")
    {
        const auto *entry = libraries.find(id);
        if (!entry)
        {
            return;
        }
        auto restored = *entry;
        const bool append = type == "append-library";
        const auto operation = append ? tr("追加素材") : tr("同步图库");
        const auto folder = QFileDialog::getExistingDirectory(libraryWindow, operation, source);
        if (folder.isEmpty() || QMessageBox::question(libraryWindow, operation,
            tr("使用历史参数处理图库“%1”？\n素材目录 %2").arg(restored.name, displayPath(folder)),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        {
            return;
        }
        restored.source = folder;
        request.inputDir = folder.toStdString();
        if (append)
        {
            request.dbPath = libraryDatabaseAt(restored.root, false).toStdString();
            if (request.dbPath.empty())
            {
                QMessageBox::warning(libraryWindow, operation, libraryDatabaseUnavailable(restored));
                return;
            }
        }
        runLibraryTask(type, std::move(request), operation, restored);
        return;
    }

    auto entry = LibraryRegistry::draft(QString::fromStdString(request.outputDir), type == "create-managed-library");
    entry.name = name;
    entry.source = source;
    entry.options = {{request.normalizeWidth, request.normalizeHeight}, request.recursive,
                     request.encoding.jpgQuality, request.encoding.pngLevel, request.encoding.webpQuality.value_or(0),
                     QString::fromStdString(cropModeName(request.cropMode)),
                     QString::fromStdString(cropDeviceName(request.cropDevice.value_or(CropDevice::Auto)))};
    bool makeDefault = false;
    QWidget *parent = request.normalizeOnly ? static_cast<QWidget *>(this) : static_cast<QWidget *>(libraryWindow);
    if (!editLibraryEntry(parent, entry, true, makeDefault, deviceProbe(), request.normalizeOnly))
    {
        return;
    }
    auto edited = libraryBuildRequest(entry);
    edited.threads = request.threads;
    edited.backend = request.backend;
    edited.device = request.device;
    edited.resourceMonitor = request.resourceMonitor;
    edited.benchmark = request.benchmark;
    edited.normalizeOnly = request.normalizeOnly;
    if (edited.cropMode == request.cropMode && edited.cropDevice == request.cropDevice)
    {
        edited.cudaSessions = request.cudaSessions;
        edited.cudaRetune = request.cudaRetune;
    }
    if (edited.normalizeOnly)
    {
        runNormalization(std::move(edited), entry);
    }
    else
    {
        runLibraryTask(entry.managed ? "create-managed-library" : "build-library", std::move(edited),
                       tr("正在建库…"), entry, makeDefault);
    }
}

void MainWindow::editLibrary()
{
    if (!libraries.find(selectedLibraryId))
    {
        return;
    }
    setLibraryTab(4);
}

bool MainWindow::saveLibrarySettings(const LibraryEntry &edited)
{
    const auto *current = libraries.find(edited.id);
    if (!current)
    {
        refreshLibraryPage();
        return false;
    }
    auto updated = edited;
    // Keep a check that completed while editing settings.
    updated.check = current->check;
    const bool saved = libraries.store(updated);
    if (saved && !updated.checkOnStartup)
    {
        cancelStartupLibraryCheck(updated.id);
    }
    libraryUi->libraryFeedback->setText(saved ? tr("图库设置已保存。")
        : tr("无法保存图库“%1”的设置。\n%2").arg(updated.name, libraries.error()));
    if (saved && librarySettingsWidget)
    {
        const auto summary = librarySummaries.value(updated.id);
        const QSize fallbackSize = summary.contains("width")
            ? QSize(summary["width"].toInt(), summary["height"].toInt()) : QSize{};
        librarySettingsWidget->setEntry(updated, fallbackSize);
    }
    refreshLibraryPage(updated.id);
    return saved;
}

void MainWindow::appendLibrary()
{
    const auto *entry = libraries.find(selectedLibraryId);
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
    const auto *entry = libraries.find(selectedLibraryId);
    if (!entry || !entry->managed)
    {
        return;
    }
    if (!QFileInfo(entry->source).isDir())
    {
        const auto reason = entry->source.isEmpty() ? tr("尚未设置原始素材目录。请在图库设置中选择来源。")
            : tr("原始素材目录“%1”不存在或无法访问。请在图库设置中重新选择来源。").arg(displayPath(entry->source));
        libraryUi->libraryFeedback->setText(libraryTaskFailure("maintain-library", *entry, {}, reason));
        return;
    }
    runLibraryTask("maintain-library", libraryBuildRequest(*entry), tr("正在同步来源…"), *entry);
}
