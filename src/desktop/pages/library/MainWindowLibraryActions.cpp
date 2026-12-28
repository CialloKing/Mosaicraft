#include "window/MainWindow.h"
#include "libraries/LibraryLocation.h"
#include "pages/library/widgets/LibraryIcons.h"
#include "LibraryPageData.h"
#include "pages/library/materials/LibraryMaterialsWidget.h"
#include "pages/library/settings/LibrarySettingsWidget.h"
#include "ui_LibraryWindow.h"
#include "ui_MainWindow.h"

#include <QAction>
#include <QDesktopServices>
#include <QFileInfo>
#include <QMenu>
#include <QMessageBox>
#include <QPoint>
#include <QString>
#include <QUrl>

#include <algorithm>

using library_page::displayPath;

void MainWindow::updateLibraryActions()
{
    const bool isBusy = busy();
    const auto *entry = libraries.find(selectedLibraryId);
    const bool hasEntry = entry != nullptr;
    const QString db = hasEntry ? libraryDatabaseAt(entry->root, entry->managed) : QString{};
    const bool available = hasEntry && !db.isEmpty();

    libraryUi->libraryNewButton->setEnabled(!isBusy);
    libraryUi->libraryImportButton->setEnabled(!isBusy);
    libraryUi->emptyNewButton->setEnabled(!isBusy);
    libraryUi->emptyImportButton->setEnabled(!isBusy);
    ui->normalizeImagesButton->setEnabled(!isBusy);

    if (hasEntry)
    {
        const bool canPrimary = entry->managed ? !entry->source.isEmpty() : available;
        libraryUi->detailPrimaryAction->setEnabled(!isBusy && canPrimary);
        libraryUi->detailOpenDirButton->setEnabled(!isBusy && QFileInfo(entry->root).isDir());
        libraryUi->checkSplitButton->setEnabled(!isBusy && available);
        libraryUi->checkDropButton->setEnabled(!isBusy && available);
        libraryUi->overviewPurgeButton->setEnabled(!isBusy && available);
        libraryUi->unavailableRemoveButton->setEnabled(!isBusy);
        libraryUi->unavailableSettingsButton->setEnabled(!isBusy);
    }
    if (libraryMaterialsWidget) libraryMaterialsWidget->setBusy(isBusy);
    if (librarySettingsWidget) librarySettingsWidget->setBusy(isBusy);
}

void MainWindow::setDefaultLibraryById(const QString &id)
{
    if (busy() || id == libraries.defaultId())
    {
        return;
    }
    if (const auto *entry = libraries.find(id))
    {
        const auto copy = *entry;
        libraryUi->libraryFeedback->setText(libraries.store(copy, true)
            ? tr("已将“%1”设为默认图库。").arg(copy.name)
            : tr("无法将“%1”设为默认图库。\n%2").arg(copy.name, libraries.error()));
        refreshLibraryPage(id);
    }
}

void MainWindow::openLibraryDirectoryById(const QString &id)
{
    if (const auto *entry = libraries.find(id))
    {
        const auto database = libraryDatabaseAt(entry->root, entry->managed);
        const auto directory = database.isEmpty() ? entry->root : QFileInfo(database).absolutePath();
        if (!QDesktopServices::openUrl(QUrl::fromLocalFile(directory)))
        {
            libraryUi->libraryFeedback->setText(
                tr("系统无法打开图库“%1”的目录“%2”。").arg(entry->name, displayPath(directory)));
        }
    }
}

void MainWindow::removeLibraryById(const QString &id)
{
    if (busy())
    {
        return;
    }
    const auto *entry = libraries.find(id);
    if (!entry)
    {
        return;
    }
    const auto name = entry->name;
    if (QMessageBox::question(libraryWindow, tr("移除图库"),
            tr("从列表移除“%1”？图库文件会保留。").arg(name),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
    {
        return;
    }
    if (libraries.remove(id))
    {
        cancelStartupLibraryCheck(id);
        if (const auto taskId = libraryThumbTasks.take(id))
        {
            tasks.cancel(taskId);
        }
        libraryThumbs.remove(id);
        librarySummaries.remove(id);
        libraryReports.remove(id);
        if (selectedLibraryId == id)
        {
            selectedLibraryId.clear();
            if (librarySettingsWidget)
            {
                librarySettingsWidget->resetToLoaded();
            }
        }
        libraryUi->libraryFeedback->setText(tr("已移除图库。"));
    }
    else
    {
        libraryUi->libraryFeedback->setText(tr("无法移除图库“%1”。\n%2").arg(name, libraries.error()));
    }
    refreshLibraryPage();
}

void MainWindow::showLibraryCardMenu(const QString &id, const QPoint &globalPos)
{
    const auto *entry = libraries.find(id);
    if (!entry)
    {
        return;
    }
    const auto db = libraryDatabaseAt(entry->root, entry->managed);
    const bool available = !db.isEmpty();
    const bool isBusy = busy();
    const bool isDefault = entry->id == libraries.defaultId();

    QMenu menu(libraryWindow);
    auto *primaryAct = menu.addAction(entry->managed ? library_icons::sync() : library_icons::append(),
                                      entry->managed ? tr("同步来源") : tr("追加素材…"));
    primaryAct->setEnabled(!isBusy && (entry->managed ? !entry->source.isEmpty() : available));
    auto *defaultAct = menu.addAction(library_icons::pin(isDefault), tr("设为默认"));
    defaultAct->setEnabled(!isBusy && available && !isDefault && !librarySummaries.value(id).contains("error"));
    auto *openAct = menu.addAction(library_icons::folder(), tr("打开目录"));
    openAct->setEnabled(!isBusy && QFileInfo(entry->root).isDir());
    menu.addSeparator();
    auto *checkBasicAct = menu.addAction(tr("普通完整性检查"));
    checkBasicAct->setEnabled(!isBusy && available);
    auto *checkDeepAct = menu.addAction(tr("深度完整性检查"));
    checkDeepAct->setEnabled(!isBusy && available);
    auto *purgeAct = menu.addAction(tr("清理缺失记录…"));
    purgeAct->setEnabled(!isBusy && available);
    auto *stitchAct = menu.addAction(tr("拼接预览与导出"));
    stitchAct->setEnabled(available);
    menu.addSeparator();
    auto *settingsAct = menu.addAction(library_icons::gear(), tr("图库设置"));
    settingsAct->setEnabled(!isBusy);
    auto *removeAct = menu.addAction(tr("从列表移除…"));
    removeAct->setEnabled(!isBusy);

    connect(primaryAct, &QAction::triggered, this, [this, id]
    {
        selectLibrary(id);
        if (const auto *e = libraries.find(id))
        {
            if (e->managed) syncLibrary();
            else appendLibrary();
        }
    });
    connect(defaultAct, &QAction::triggered, this, [this, id] { setDefaultLibraryById(id); });
    connect(openAct, &QAction::triggered, this, [this, id] { openLibraryDirectoryById(id); });
    connect(checkBasicAct, &QAction::triggered, this, [this, id] { selectLibrary(id); setLibraryTab(0); checkSelectedLibrary(false); });
    connect(checkDeepAct, &QAction::triggered, this, [this, id] { selectLibrary(id); setLibraryTab(0); checkSelectedLibrary(true); });
    connect(purgeAct, &QAction::triggered, this, [this, id] { selectLibrary(id); purgeLibraryRecords(); });
    connect(stitchAct, &QAction::triggered, this, [this, id] { selectLibrary(id); setLibraryTab(3); });
    connect(settingsAct, &QAction::triggered, this, [this, id] { selectLibrary(id); setLibraryTab(4); });
    connect(removeAct, &QAction::triggered, this, [this, id] { removeLibraryById(id); });
    menu.exec(globalPos);
}

void MainWindow::checkSelectedLibrary(bool deep)
{
    if (const auto *entry = libraries.find(selectedLibraryId))
    {
        const auto database = libraryDatabaseAt(entry->root, entry->managed);
        if (!database.isEmpty())
        {
            mosaicraft::DatabaseRequest read;
            read.deep = deep;
            runLibraryTask("check-library", libraryReadRequest(database, entry->root),
                           tr("正在检查图库文件和特征…"), *entry, false, read);
        }
    }
}

void MainWindow::showLibraryReport()
{
    if (!libraries.find(selectedLibraryId))
    {
        return;
    }
    setLibraryTab(2);
    requestLibraryReport(true);
}
