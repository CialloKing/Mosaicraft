#include "MainWindow.h"

#include "LibraryLocation.h"
#include "core/DatabaseService.h"
#include "ui_LibraryWindow.h"

#include <QComboBox>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSortFilterProxyModel>
#include <QStandardItemModel>
#include <QTableView>
#include <QUrl>
#include <QVBoxLayout>

namespace
{
using namespace mosaicraft;

QJsonArray materialRows(const std::vector<UnusedItem> &items)
{
    QJsonArray rows;
    for (const auto &item : items)
    {
        rows.append(QJsonObject{{"id", item.id}, {"path", QString::fromStdString(item.filePath)}});
    }
    return rows;
}

class MaterialFilter : public QSortFilterProxyModel
{
public:
    using QSortFilterProxyModel::QSortFilterProxyModel;
    int usage = 0;

    void setUsage(int value)
    {
        usage = value;
        invalidate();
    }

protected:
    bool filterAcceptsRow(int row, const QModelIndex &parent) const override
    {
        const bool used = sourceModel()->index(row, 0, parent).data(Qt::UserRole + 1).toBool();
        return usage == 0 || used == (usage == 1);
    }
};

void setupTable(QTableView &table)
{
    table.setSelectionMode(QAbstractItemView::ExtendedSelection);
    table.setSelectionBehavior(QAbstractItemView::SelectRows);
    table.setEditTriggers(QAbstractItemView::NoEditTriggers);
    table.verticalHeader()->setVisible(false);
    table.horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
}
}

void MainWindow::showLibraryMaterials()
{
    const auto *entry = libraries.find(libraryUi->libraryList->currentIndex().data(Qt::UserRole).toString());
    if (!entry)
    {
        return;
    }
    const auto database = libraryDatabaseAt(entry->root, entry->managed);
    runToolTask(true, tr("正在读取素材使用统计…"), [database](auto &, auto &runtime)
    {
        auto result = DatabaseService().usage({database.toStdString(), 0, true, false, true}, &runtime);
        auto rows = materialRows(result.usage.unusedPreview);
        for (const auto &item : result.usage.top)
        {
            rows.append(QJsonObject{{"id", item.id}, {"path", QString::fromStdString(item.filePath)},
                                    {"targets", item.runs}, {"tiles", item.tiles}});
        }
        return DesktopToolResult{std::move(result.status), {{"rows", rows},
            {"key", QString::fromStdString(result.usage.assetKey)}, {"total", result.usage.total},
            {"used", int(result.usage.top.size())}, {"unused", result.usage.unusedCount}}};
    }, [this, entry = *entry, database](const DesktopToolResult &result)
    {
        QDialog dialog(libraryWindow);
        dialog.setWindowTitle(tr("%1 · 素材与使用统计").arg(entry.name));
        dialog.resize(840, 520);
        auto *layout = new QVBoxLayout(&dialog);
        const int total = result.data["total"].toInt();
        const int used = result.data["used"].toInt();
        layout->addWidget(new QLabel(tr("共 %L1 张 · 已使用 %L2 张 · 未使用 %L3 张 · 使用率 %L4%")
            .arg(total).arg(used).arg(result.data["unused"].toInt())
            .arg(total ? 100.0 * used / total : 0.0, 0, 'f', 1), &dialog));
        auto *filter = new QComboBox(&dialog);
        filter->setAccessibleName(tr("素材使用情况"));
        filter->addItems({tr("全部素材"), tr("已使用素材"), tr("未使用素材")});
        layout->addWidget(filter);
        auto *table = new QTableView(&dialog);
        auto *source = new QStandardItemModel(table);
        source->setHorizontalHeaderLabels({tr("素材"), tr("独立目标数"), tr("累计格数")});
        for (const auto &value : result.data["rows"].toArray())
        {
            const auto row = value.toObject();
            const auto path = row["path"].toString();
            auto *name = new QStandardItem(QFileInfo(path).fileName());
            name->setToolTip(QDir::toNativeSeparators(path));
            name->setData(row["id"].toInt(), Qt::UserRole);
            name->setData(row.contains("targets"), Qt::UserRole + 1);
            auto *targets = new QStandardItem;
            targets->setData(row["targets"].toInt(), Qt::DisplayRole);
            auto *tiles = new QStandardItem;
            tiles->setData(row["tiles"].toInt(), Qt::DisplayRole);
            source->appendRow({name, targets, tiles});
        }
        auto *proxy = new MaterialFilter(table);
        proxy->setSourceModel(source);
        table->setModel(proxy);
        setupTable(*table);
        table->setSortingEnabled(true);
        table->sortByColumn(1, Qt::DescendingOrder);
        layout->addWidget(table);
        connect(filter, &QComboBox::currentIndexChanged, proxy, &MaterialFilter::setUsage);
        connect(table, &QTableView::doubleClicked, &dialog, [table](const QModelIndex &index)
        {
            const auto path = table->model()->index(index.row(), 0).data(Qt::ToolTipRole).toString();
            QDesktopServices::openUrl(QUrl::fromLocalFile(QDir::fromNativeSeparators(path)));
        });

        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
        auto *remove = buttons->addButton(tr("删除选中素材…"), QDialogButtonBox::ActionRole);
        auto *exportButton = buttons->addButton(tr("导出当前筛选…"), QDialogButtonBox::ActionRole);
        remove->setEnabled(false);
        connect(table->selectionModel(), &QItemSelectionModel::selectionChanged, &dialog, [table, remove]
        {
            remove->setEnabled(table->selectionModel()->hasSelection());
        });
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        connect(remove, &QPushButton::clicked, &dialog, [&]
        {
            std::vector<int> ids;
            const auto selected = table->selectionModel()->selectedRows();
            QStringList paths;
            for (const auto &index : selected)
            {
                ids.push_back(index.data(Qt::UserRole).toInt());
                paths.append(index.data(Qt::ToolTipRole).toString());
            }
            QMessageBox confirm(QMessageBox::Warning, tr("删除图库素材"),
                tr("从图库删除 %L1 条素材及其使用记录？磁盘上的图片会保留。").arg(ids.size()),
                QMessageBox::Yes | QMessageBox::No, &dialog);
            if (entry.managed)
            {
                confirm.setInformativeText(tr("同步来源时会重新加入仍在来源目录中的素材。"));
            }
            confirm.setDetailedText(paths.join('\n'));
            confirm.setDefaultButton(QMessageBox::No);
            if (confirm.exec() != QMessageBox::Yes)
            {
                return;
            }
            const auto key = result.data["key"].toString().toStdString();
            dialog.accept();
            runToolTask(true, tr("正在删除选中的图库素材…"), [database, key, ids = std::move(ids)](auto &, auto &runtime)
            {
                return DesktopToolResult{DatabaseService().removeMaterials(database.toStdString(), key, ids, runtime), {}};
            }, [this, entry, count = selected.size()](const DesktopToolResult &)
            {
                libraryMaterialsChanged(entry, tr("已删除 %L1 条图库素材记录。").arg(count));
            });
        });
        connect(exportButton, &QPushButton::clicked, &dialog, [&]
        {
            const auto directory = QFileDialog::getSaveFileName(&dialog, tr("指定素材导出目录"), {}, tr("所有文件 (*)"),
                nullptr, QFileDialog::DontConfirmOverwrite);
            if (directory.isEmpty())
            {
                return;
            }
            if (QFileInfo::exists(directory))
            {
                QMessageBox::warning(&dialog, dialog.windowTitle(), tr("请选择尚不存在的目录。"));
                return;
            }
            const QStringList modes{"all", "used", "unused"};
            DatabaseUsageExportRequest request{modes.at(filter->currentIndex()).toStdString(),
                database.toStdString(), directory.toStdString(), true};
            dialog.accept();
            runToolTask(true, tr("正在导出图库素材…"), [request](auto &, auto &runtime)
            {
                auto result = DatabaseService().exportUsage(request, &runtime);
                if (result.exportInfo.failedCount)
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
        });
        layout->addWidget(buttons);
        dialog.exec();
    });
}

void MainWindow::purgeLibraryRecords()
{
    const auto *entry = libraries.find(libraryUi->libraryList->currentIndex().data(Qt::UserRole).toString());
    if (!entry)
    {
        return;
    }
    DatabasePurgeRequest request;
    request.dbPath = libraryDatabaseAt(entry->root, entry->managed).toStdString();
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
    auto updated = entry;
    updated.check = {};
    if (!libraries.store(updated))
    {
        appendLog(libraries.error());
    }
    libraryUi->libraryFeedback->setText(notice);
    refreshLibraryPage(entry.id);
    loadLibrarySummaries();
}
