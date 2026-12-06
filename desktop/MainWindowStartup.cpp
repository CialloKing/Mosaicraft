#include "MainWindow.h"

#include "LibraryLocation.h"

#include <QDir>
#include <QProcess>
#include <QStatusBar>
#include <QTimer>

#include <utility>

void MainWindow::start(const QString &path)
{
    show();
    QTimer::singleShot(0, this, [this, path] {
        if (!isVisible())
        {
            return;
        }
        if (!path.isEmpty())
        {
            openPath(path);
        }
        startLibraryChecks();
    });
}

void MainWindow::startLibraryChecks()
{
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

    startupLibraryProcess = new QProcess(this);
    connect(startupLibraryProcess, &QProcess::readyReadStandardError, this, [this]
    {
        readTaskOutput(startupLibraryProcess);
    });
    connect(startupLibraryProcess, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        if (status == QProcess::CrashExit)
        {
            finishStartupLibraryCheck(false, tr("命令行程序异常退出（退出代码 %1）。").arg(code));
        }
        else
        {
            finishStartupLibraryCheck(code == 0, code == 0 ? QString{} : tr("命令行程序退出代码为 %1。").arg(code));
        }
    });
    connect(startupLibraryProcess, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
        {
            finishStartupLibraryCheck(false, tr("无法启动命令行程序“%1”。%2")
                                                .arg(QDir::toNativeSeparators(startupLibraryProcess->program()),
                                                     startupLibraryProcess->errorString()));
        }
    });
    checkNextStartupLibrary();
}

void MainWindow::checkNextStartupLibrary()
{
    if (startupLibraryChecks.isEmpty() || !isVisible())
    {
        return;
    }
    if (busy())
    {
        QTimer::singleShot(250, this, &MainWindow::checkNextStartupLibrary);
        return;
    }
    const auto cli = resolveCli();
    if (cli.isEmpty())
    {
        appendLog(tr("无法运行启动时图库检查。\n%1").arg(libraryCliUnavailable()));
        startupLibraryChecks.clear();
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
            continue;
        }
        startupLibraryId = entry->id;
        startupLibraryDatabase = database;
        startupDiagnostics.clear();
        startupOutputTail.clear();
        startupOutputDecoder.resetState();
        showTaskProgress(startupLibraryProcess, {{"stage", "checking_library"}});
        startLibraryWorker(startupLibraryProcess, cli, "check-library", {{"dbPath", database}, {"root", entry->root}});
        return;
    }
}

void MainWindow::finishStartupLibraryCheck(bool processSucceeded, const QString &processError)
{
    readTaskOutput(startupLibraryProcess, true);
    statusBar()->hide();
    const auto id = std::exchange(startupLibraryId, QString{});
    if (job.libraryOperation == "library-summary")
    {
        showTaskProgress(process, {{"stage", "reading_library"}});
    }
    const auto output = startupLibraryProcess->readAllStandardOutput();
    const auto diagnostics = std::exchange(startupDiagnostics, QString{});
    if (const auto *entry = libraries.find(id); entry && entry->checkOnStartup && !closing)
    {
        const auto name = entry->name;
        QJsonObject result;
        const auto detail = taskResultMessage(output, diagnostics, processError, result);
        const auto message = saveLibraryCheck(id, startupLibraryDatabase, processSucceeded && result["ok"].toBool(),
                                              result, detail);
        if (!message.isEmpty())
        {
            appendLog(tr("启动时检查“%1”：%2").arg(name, message));
        }
    }
    QTimer::singleShot(0, this, &MainWindow::checkNextStartupLibrary);
}

void MainWindow::cancelStartupLibraryCheck(const QString &id)
{
    startupLibraryChecks.removeAll(id);
    if (!id.isEmpty() && startupLibraryId == id)
    {
        // This worker only reads the library. Stopping it releases its shared lock for foreground writes.
        startupLibraryId.clear();
        statusBar()->hide();
        startupLibraryProcess->kill();
    }
}
