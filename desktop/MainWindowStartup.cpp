#include "MainWindow.h"

#include "LibraryLocation.h"

#include <QJsonDocument>
#include <QProcess>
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
    startupLibraryProcess->setStandardErrorFile(QProcess::nullDevice());
    connect(startupLibraryProcess, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        finishStartupLibraryCheck(status == QProcess::NormalExit && code == 0);
    });
    connect(startupLibraryProcess, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
        {
            finishStartupLibraryCheck(false);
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
        appendLog(tr("未找到 Mosaicraft CLI。请在「设置 → 通用设置」选择桌面版的程序。"));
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
            continue;
        }
        startupLibraryId = entry->id;
        startupLibraryDatabase = database;
        startLibraryWorker(startupLibraryProcess, cli, "check-library", {{"dbPath", database}, {"root", entry->root}}, false);
        return;
    }
}

void MainWindow::finishStartupLibraryCheck(bool processSucceeded)
{
    const auto id = std::exchange(startupLibraryId, QString{});
    const auto output = startupLibraryProcess->readAllStandardOutput();
    const auto result = processSucceeded ? QJsonDocument::fromJson(output).object() : QJsonObject{};
    if (const auto *entry = libraries.find(id); entry && entry->checkOnStartup && !closing)
    {
        const auto name = entry->name;
        const auto detail = processSucceeded ? result["message"].toString(tr("未收到有效的任务结果。"))
                                             : startupLibraryProcess->errorString();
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
        startupLibraryProcess->kill();
    }
}
