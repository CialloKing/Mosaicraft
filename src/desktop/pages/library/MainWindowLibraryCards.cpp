#include "window/MainWindow.h"
#include "pages/library/widgets/LibraryCardWidget.h"
#include "libraries/LibraryLocation.h"
#include "pages/library/materials/LibraryMaterialsWidget.h"
#include "pages/library/settings/LibrarySettingsWidget.h"
#include "pages/library/stitch/LibraryStitchWidget.h"
#include "LibraryPageData.h"
#include "ui_LibraryWindow.h"

#include <QFileInfo>
#include <QJsonObject>
#include <QLocale>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QStringLiteral>

#include <algorithm>
#include <numeric>

using library_page::libraryStamp;
using library_page::displayPath;

void MainWindow::refreshLibraryPage(const QString &select)
{
    if (!select.isEmpty())
    {
        selectedLibraryId = select;
    }
    const auto &entries = libraries.entries();
    if (!libraries.find(selectedLibraryId))
    {
        if (!libraries.defaultId().isEmpty() && libraries.find(libraries.defaultId()))
        {
            selectedLibraryId = libraries.defaultId();
        }
        else if (!entries.isEmpty())
        {
            selectedLibraryId = entries.first().id;
        }
        else
        {
            selectedLibraryId.clear();
        }
    }

    // Rebuild sidebar cards & collapsed mini rail
    libraryCards.clear();
    libraryMiniButtons.clear();
    while (libraryUi->libraryCardsLayout->count() > 1)
    {
        auto *item = libraryUi->libraryCardsLayout->takeAt(0);
        if (auto *w = item->widget())
        {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }
    while (libraryUi->miniRailLayout->count() > 1)
    {
        auto *item = libraryUi->miniRailLayout->takeAt(0);
        if (auto *w = item->widget())
        {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }

    const QLocale locale;
    for (const auto &entry : entries)
    {
        const auto db = libraryDatabaseAt(entry.root, entry.managed);
        const bool available = !db.isEmpty();
        const auto summary = librarySummaries.value(entry.id);
        const auto summaryError = summary["error"].toString();
        const auto check = entry.check;
        const bool hasValidCheck = available && check["database"].toString() == db;

        LibraryCardData data;
        data.id = entry.id;
        data.name = entry.name;
        data.managed = entry.managed;
        data.isDefault = entry.id == libraries.defaultId();
        data.available = available;
        data.selected = entry.id == selectedLibraryId;
        data.busy = busy();
        data.canOpenDir = QFileInfo(entry.root).isDir();
        data.canSetDefault = available && !data.isDefault && summaryError.isEmpty();
        data.canPrimaryOp = entry.managed ? !entry.source.isEmpty() : available;
        data.toolTip = !available ? libraryDatabaseUnavailable(entry)
            : summaryError.isEmpty() ? displayPath(db) : summaryError;

        if (!available)
        {
            data.metaText = entry.managed && !entry.source.isEmpty() && !isManagedLibraryRoot(entry.root)
                ? tr("待同步建库") : tr("目录不可用");
            data.statusText = tr("不可用");
            data.statusTone = 3;
        }
        else
        {
            QStringList parts;
            if (!summaryError.isEmpty())
            {
                parts << summaryError.section('\n', 0, 0);
            }
            else if (summary.contains("total"))
            {
                const int w = summary["width"].toInt();
                const int h = summary["height"].toInt();
                const int d = std::gcd(w, h);
                QString dim = QStringLiteral("%1 × %2").arg(w).arg(h);
                if (d > 0)
                {
                    dim += QStringLiteral(" (%1:%2)").arg(w / d).arg(h / d);
                }
                parts << dim << tr("%L1 张").arg(summary["total"].toInteger());
            }
            else
            {
                parts << tr("读取摘要中…");
            }
            if (hasValidCheck && check.contains("bytes"))
            {
                parts << locale.formattedDataSize(check["bytes"].toInteger());
            }
            data.metaText = parts.join(QStringLiteral(" · "));

            if (hasValidCheck)
            {
                if (check["ok"].toBool())
                {
                    data.statusText = tr("正常");
                    data.statusTone = 1;
                }
                else
                {
                    const auto health = check["health"].toObject();
                    const qint64 issues = health["missingFiles"].toInteger() + health["unreadableFiles"].toInteger() +
                                          health["corruptImages"].toInteger() + health["invalidFeatures"].toInteger();
                    data.statusText = issues > 0 ? tr("%L1 项异常").arg(issues) : tr("有异常");
                    data.statusTone = 2;
                }
            }
            else
            {
                data.statusText = tr("未检查");
                data.statusTone = 0;
            }
            if (const auto it = libraryThumbs.constFind(entry.id); it != libraryThumbs.cend() && it->stamp == libraryStamp(db))
            {
                data.thumbnail = it->pixmap;
            }
        }

        auto *card = new LibraryCardWidget(libraryUi->libraryCardsContainer);
        card->setData(data);
        connect(card, &LibraryCardWidget::selected, this, [this](const QString &id) { selectLibrary(id); });
        connect(card, &LibraryCardWidget::setDefaultRequested, this, &MainWindow::setDefaultLibraryById);
        connect(card, &LibraryCardWidget::primaryActionRequested, this, [this](const QString &id)
        {
            selectLibrary(id);
            if (const auto *e = libraries.find(id))
            {
                if (e->managed) syncLibrary();
                else appendLibrary();
            }
        });
        connect(card, &LibraryCardWidget::openDirRequested, this, &MainWindow::openLibraryDirectoryById);
        connect(card, &LibraryCardWidget::settingsRequested, this, [this](const QString &id)
        {
            selectLibrary(id);
            setLibraryTab(4);
        });
        connect(card, &LibraryCardWidget::contextMenuRequested, this, &MainWindow::showLibraryCardMenu);
        libraryUi->libraryCardsLayout->insertWidget(libraryUi->libraryCardsLayout->count() - 1, card);
        libraryCards.insert(entry.id, card);

        auto *mini = new MiniLibraryButton(libraryUi->miniRailContainer);
        mini->setData(data);
        connect(mini, &MiniLibraryButton::selected, this, [this](const QString &id) { selectLibrary(id); });
        connect(mini, &MiniLibraryButton::contextMenuRequested, this, &MainWindow::showLibraryCardMenu);
        libraryUi->miniRailLayout->insertWidget(libraryUi->miniRailLayout->count() - 1, mini, 0, Qt::AlignHCenter);
        libraryMiniButtons.insert(entry.id, mini);
    }

    libraryUi->libraryCountBadge->setText(QString::number(entries.size()));
    libraryUi->workspaceStateStack->setCurrentIndex(entries.isEmpty() ? 0 : 1);

    refreshLibraryDetail();
    updateLibraryActions();
    refreshDocumentLibrarySelector();
    if (libraryWindow->isVisible())
    {
        loadLibraryThumbnails();
    }
}

void MainWindow::refreshLibraryDetail()
{
    const auto *entry = libraries.find(selectedLibraryId);
    if (!entry)
    {
        libraryMaterialsWidget->setLibrary({}, false);
        libraryStitchWidget->setLibrary({}, {}, false);
        return;
    }

    const auto db = libraryDatabaseAt(entry->root, entry->managed);
    const bool available = !db.isEmpty();

    // Header
    libraryUi->detailName->setText(entry->name);
    libraryUi->detailTypeBadge->setText(entry->managed ? tr("托管") : tr("独立"));
    libraryUi->detailDefaultBadge->setVisible(entry->id == libraries.defaultId());
    libraryUi->detailPath->setText(displayPath(entry->root));
    libraryUi->detailPrimaryAction->setText(entry->managed ? tr("同步来源") : tr("追加素材…"));

    // Tab enabled states (Settings tab always enabled so broken paths can be inspected/removed)
    for (int i = 0; i < 4; ++i)
    {
        libraryUi->libraryTabBar->setTabEnabled(i, available);
    }
    libraryUi->libraryTabBar->setTabEnabled(4, true);

    const bool showUnavailable = !available && libraryTabIndex != 4;
    if (showUnavailable)
    {
        libraryUi->unavailableReason->setText(libraryDatabaseUnavailable(*entry));
        libraryUi->libraryTabStack->setCurrentIndex(5);
    }
    else
    {
        libraryUi->libraryTabStack->setCurrentIndex(libraryTabIndex);
    }

    // Settings tab data (preserve dirty user edits if same library)
    const auto summary = librarySummaries.value(entry->id);
    const QSize fallbackSize = summary.contains("width")
        ? QSize(summary["width"].toInt(), summary["height"].toInt()) : QSize{};
    if (!librarySettingsWidget->isDirty())
    {
        librarySettingsWidget->setEntry(*entry, fallbackSize);
    }

    // Materials & Stitch widgets
    libraryMaterialsWidget->setLibrary(db, available && !showUnavailable && libraryTabIndex == 1);
    libraryStitchWidget->setLibrary(entry->name, db, available && !showUnavailable && libraryTabIndex == 3);

    // Overview & Color Analysis stats
    if (available)
    {
        const auto cached = libraryReports.value(entry->id);
        const auto stamp = libraryStamp(db);
        const QJsonObject stats = cached["stamp"] == stamp ? cached["stats"].toObject() : QJsonObject{};
        renderLibraryOverview(*entry, stats);
        if (!stats.isEmpty())
        {
            renderLibraryReport(*entry, stats);
        }
        else if (libraryWindow->isVisible() && (libraryTabIndex == 0 || libraryTabIndex == 2))
        {
            requestLibraryReport(false);
        }
    }
}
