#include "MainWindow.h"

#include "libraries/LibraryLocation.h"

#include <QDir>
#include <QGuiApplication>
#include <QStatusBar>
#include <QTimer>

#include <utility>

void MainWindow::start(const QString &path)
{
    const auto runStartupTasks = [this, path]
    {
        if (!isVisible())
        {
            return;
        }
        if (!path.isEmpty())
        {
            openPath(path);
        }
        startLibraryChecks();
    };
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() == QStringLiteral("windows") &&
        firstFrame.prepare(internalWinId(), runStartupTasks))
    {
        show();
        firstFrame.requestPaint(*this);
        return;
    }
#endif
    show();
    QTimer::singleShot(0, this, runStartupTasks);
}

#ifdef Q_OS_WIN
void MainWindow::paintEvent(QPaintEvent *event)
{
    QMainWindow::paintEvent(event);
    firstFrame.painted(*this);
}
#endif

void MainWindow::startLibraryChecks()
{
    startupChecksCompleted = 0;
    for (const auto &entry : libraries.entries())
    {
        if (entry.checkOnStartup)
        {
            startupLibraryChecks.append(entry.id);
        }
    }
    if (startupLibraryChecks.isEmpty())
    {
        return;
    }

    checkNextStartupLibrary();
}

void MainWindow::checkNextStartupLibrary()
{
    if (startupTask || startupLibraryChecks.isEmpty() || !isVisible() || closing)
    {
        return;
    }
    if (busy())
    {
        QTimer::singleShot(250, this, &MainWindow::checkNextStartupLibrary);
        return;
    }
    while (!startupLibraryChecks.isEmpty())
    {
        const auto *entry = libraries.find(startupLibraryChecks.takeFirst());
        if (!entry || !entry->checkOnStartup)
        {
            continue;
        }
        const auto database = libraryDatabaseAt(entry->root, entry->managed);
        if (database.isEmpty())
        {
            appendLog(libraryTaskFailure("check-library", *entry, {}, libraryDatabaseUnavailable(*entry)));
            ++startupChecksCompleted;
            continue;
        }
        startupLibraryId = entry->id;
        startupLibraryDatabase = database;
        auto request = libraryReadRequest(database, entry->root);
        startupTask = submitTask([request = std::move(request)](auto &, auto &runtime)
        {
            return mosaicraft::runDesktopLibrary({mosaicraft::DesktopLibraryOperation::Check, request}, runtime);
        }, [this](quint64 id, DesktopTaskResult result)
        {
            finishStartupLibraryCheck(id, std::move(result));
        }, true);
        showTaskProgress(startupTask, {"checking_library"});
        return;
    }
}

void MainWindow::finishStartupLibraryCheck(quint64 task, DesktopTaskResult result)
{
    if (task != startupTask)
    {
        return;
    }
    startupTask = 0;
    if (closing)
    {
        finishClosing();
        return;
    }
    if (job.libraryOperation != "library-summary")
    {
        statusBar()->hide();
    }
    const auto id = std::exchange(startupLibraryId, QString{});
    if (!id.isEmpty())
    {
        ++startupChecksCompleted;
    }
    if (const auto *entry = libraries.find(id); entry && entry->checkOnStartup)
    {
        const auto *library = std::get_if<mosaicraft::DesktopLibraryResult>(&result);
        auto reply = library ? *library : mosaicraft::DesktopLibraryResult{std::get<mosaicraft::ServiceResult>(result)};
        const auto name = entry->name;
        const auto message = saveLibraryCheck(id, startupLibraryDatabase, reply.status.ok, reply,
                                              QString::fromStdString(reply.status.message));
        if (!message.isEmpty())
        {
            appendLog(tr("启动时检查“%1”：%2").arg(name, message));
        }
    }
    if (job.libraryOperation == "library-summary")
    {
        showTaskProgress(jobTask, {"reading_library"});
    }
    QTimer::singleShot(0, this, &MainWindow::checkNextStartupLibrary);
}

void MainWindow::yieldStartupCheck()
{
    if (!startupLibraryId.isEmpty())
    {
        const auto id = startupLibraryId;
        cancelStartupLibraryCheck(id);
        startupLibraryChecks.prepend(id);
    }
}

void MainWindow::cancelStartupLibraryCheck(const QString &id)
{
    startupLibraryChecks.removeAll(id);
    if (!id.isEmpty() && startupLibraryId == id)
    {
        startupLibraryId.clear();
        statusBar()->hide();
        tasks.cancel(startupTask);
    }
}
