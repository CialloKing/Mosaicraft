#include "window/MainWindow.h"
#include "libraries/LibraryLocation.h"
#include "core/api/ApiJson.h"
#include "core/library/DatabaseService.h"
#include "core/library/LibraryStitch.h"
#include "LibraryPageData.h"
#include "pages/library/widgets/LibraryCardWidget.h"
#include "ui_LibraryWindow.h"

#include <QByteArray>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPixmap>
#include <QPointer>
#include <QString>

#include <algorithm>
#include <utility>

using library_page::libraryStamp;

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

void MainWindow::loadLibraryThumbnails()
{
    for (const auto &entry : libraries.entries())
    {
        const auto db = libraryDatabaseAt(entry.root, entry.managed);
        if (db.isEmpty() || libraryThumbTasks.contains(entry.id))
        {
            continue;
        }
        const auto stamp = libraryStamp(db);
        if (const auto it = libraryThumbs.constFind(entry.id); it != libraryThumbs.cend() && it->stamp == stamp)
        {
            continue;
        }
        const QString id = entry.id;
        const std::string dbStd = db.toStdString();
        auto pixels = std::make_shared<cv::Mat>();
        const QPointer<MainWindow> self(this);
        const quint64 taskId = tasks.submit([dbStd, pixels](auto &, auto &runtime)
        {
            mosaicraft::LibraryStitchLayout layout;
            const auto plan = mosaicraft::planLibraryStitch(dbStd, {"16:9", 0}, layout);
            if (!plan.ok || layout.columns <= 0 || layout.rows <= 0)
            {
                return plan;
            }
            *pixels = mosaicraft::renderLibraryStitchPreview(layout, cv::Rect(0, 0, layout.columns, layout.rows), 560, &runtime);
            return mosaicraft::ServiceResult::success();
        }, [self, id, stamp, pixels](quint64 finishedId, DesktopTaskResult result)
        {
            if (!self || self->libraryThumbTasks.value(id) != finishedId)
            {
                return;
            }
            self->libraryThumbTasks.remove(id);
            if (!std::get<mosaicraft::ServiceResult>(result).ok || pixels->empty())
            {
                return;
            }
            const QImage img = QImage(pixels->data, pixels->cols, pixels->rows, pixels->step, QImage::Format_BGR888).copy();
            const QPixmap px = QPixmap::fromImage(img);
            self->libraryThumbs.insert(id, {stamp, px});
            if (auto *card = self->libraryCards.value(id))
            {
                card->setThumbnail(px);
            }
            if (auto *mini = self->libraryMiniButtons.value(id))
            {
                mini->setThumbnail(px);
            }
            if (self->selectedLibraryId == id && self->overviewStitchCanvas)
            {
                self->overviewStitchCanvas->setPixmap(px);
            }
        }, {}, {}, true);
        libraryThumbTasks.insert(id, taskId);
    }
}

void MainWindow::requestLibraryReport(bool foreground)
{
    const auto *entry = libraries.find(selectedLibraryId);
    if (!entry)
    {
        return;
    }
    const auto database = libraryDatabaseAt(entry->root, entry->managed);
    if (database.isEmpty())
    {
        return;
    }
    const int neutralChroma = libraryUi->reportNeutralChromaSlider->value();
    const auto stamp = libraryStamp(database);
    const auto cached = libraryReports.value(entry->id);
    const int cachedChroma = cached["stats"].toObject()["colors"].toObject()["neutralChroma"].toInt(-1);
    if (cached["stamp"] == stamp && cachedChroma == neutralChroma)
    {
        renderLibraryOverview(*entry, cached["stats"].toObject());
        renderLibraryReport(*entry, cached["stats"].toObject());
        return;
    }
    if (foreground)
    {
        tasks.cancel(libraryReportTask);
        libraryReportTask = 0;
        mosaicraft::DatabaseRequest read;
        read.neutralChroma = neutralChroma;
        runLibraryTask("report-library", libraryReadRequest(database), tr("正在统计图库覆盖…"), *entry, false, read);
        return;
    }
    tasks.cancel(libraryReportTask);
    const QString id = entry->id;
    const std::string dbStd = database.toStdString();
    const QPointer<MainWindow> self(this);
    libraryReportTask = tasks.submit([dbStd, neutralChroma](auto &, auto &runtime)
    {
        mosaicraft::DatabaseRequest req;
        req.dbPath = dbStd;
        req.neutralChroma = neutralChroma;
        auto res = mosaicraft::DatabaseService().stats(req, &runtime);
        QJsonObject data;
        if (res.status.ok)
        {
            data = QJsonDocument::fromJson(QByteArray::fromStdString(
                mosaicraft::databaseStatsToJson(res.stats).dump())).object();
        }
        return DesktopToolResult{std::move(res.status), std::move(data)};
    }, [self, id, stamp](quint64 finishedId, DesktopTaskResult result)
    {
        if (!self || self->libraryReportTask != finishedId)
        {
            return;
        }
        self->libraryReportTask = 0;
        const auto &tool = std::get<DesktopToolResult>(result);
        if (!tool.status.ok || tool.data.isEmpty())
        {
            return;
        }
        self->libraryReports.insert(id, {{"stamp", stamp}, {"stats", tool.data}});
        if (self->selectedLibraryId == id)
        {
            if (const auto *current = self->libraries.find(id))
            {
                self->renderLibraryOverview(*current, tool.data);
                self->renderLibraryReport(*current, tool.data);
            }
        }
    }, {}, {}, true);
}
