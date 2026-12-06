#include "MainWindow.h"

#include "Dialogs.h"
#include "ui_MainWindow.h"

#include <QCoreApplication>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QGridLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLocale>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollBar>
#include <QSettings>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTextCursor>
#include <QTextDocument>
#include <QTimer>
#include <QVBoxLayout>

#include <utility>

namespace
{
constexpr qint64 responseLimit = 64LL * 1024 * 1024;
constexpr auto cancellationFile = "cancel";
constexpr int shutdownGraceMs = 1800;
constexpr int logCharacterLimit = 256 * 1024;
}

void MainWindow::setupLogWindow()
{
    logWindow = new QDialog(this, Qt::Window);
    logWindow->setObjectName("developerLogWindow");
    logWindow->setWindowTitle(tr("Mosaicraft 日志"));
    logWindow->setAttribute(Qt::WA_QuitOnClose, false);
    logWindow->resize(780, 460);
    logOutput = new QPlainTextEdit(logWindow);
    logOutput->setReadOnly(true);
    logOutput->setLineWrapMode(QPlainTextEdit::NoWrap);
    logOutput->setMaximumBlockCount(1000);
    logOutput->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    auto layout = new QVBoxLayout(logWindow);
    layout->addWidget(logOutput);
    connect(logWindow, &QDialog::finished, this, [this] {
        settings.setValue(openLogWindowSetting, false);
    });
}

void MainWindow::updateLogWindow()
{
    logWindow->setVisible(settings.value(openLogWindowSetting).toBool());
}

void MainWindow::appendLog(const QString &text, bool completeLine)
{
    if (text.isEmpty()) return;
    auto scrollbar = logOutput->verticalScrollBar();
    const bool followTail = scrollbar->value() == scrollbar->maximum();
    auto document = logOutput->document();
    QTextCursor cursor(document);
    cursor.movePosition(QTextCursor::End);
    if (completeLine && cursor.positionInBlock() > 0) cursor.insertBlock();
    cursor.insertText(text.right(logCharacterLimit));
    if (completeLine && cursor.positionInBlock() > 0) cursor.insertBlock();
    const int excess = document->characterCount() - 1 - logCharacterLimit;
    if (excess > 0)
    {
        cursor.setPosition(0);
        cursor.setPosition(excess, QTextCursor::KeepAnchor);
        cursor.removeSelectedText();
    }
    if (followTail) scrollbar->setValue(scrollbar->maximum());
}

QString MainWindow::progressStageLabel(const QString &stage) const
{
    const QHash<QString, QString> labels
    {
        {"validating", tr("正在验证参数…")}, {"scanning", tr("正在扫描来源目录…")},
        {"reading_library", tr("正在读取图库…")}, {"preparing_library", tr("正在准备图库特征…")},
        {"reading_metadata", tr("正在读取图库元数据…")},
        {"loading_crop_models", tr("正在加载裁剪模型…")}, {"normalizing", tr("正在归一化素材…")},
        {"preparing_images", tr("正在归一化素材并提取特征…")}, {"building_index", tr("正在准备搜索索引…")},
        {"matching", tr("正在匹配素材…")}, {"writing_output", tr("正在写入成品…")},
        {"composing_output", tr("正在拼贴成品…")}, {"encoding_output", tr("正在编码成品…")},
        {"writing_preview", tr("正在生成预览图…")}, {"composing_preview", tr("正在合成预览总览…")},
        {"building_pyramid", tr("正在构建缩放图层…")}, {"analyzing", tr("正在汇总结果…")},
        {"reordering_library", tr("正在整理素材编号…")}, {"finalizing", tr("正在完成任务…")},
        {"checking_library", tr("正在检查图库文件和特征…")}, {"checking_features", tr("正在检查图库特征…")},
        {"checking_database", tr("正在检查数据库完整性…")}, {"checking_files", tr("正在检查图库素材文件…")},
        {"checking_source", tr("正在扫描来源目录…")}, {"verifying_source", tr("正在核对来源素材…")},
        {"publishing_library", tr("正在发布新图库…")}, {"reading_colors", tr("正在统计图库覆盖…")},
        {"counting_library_bytes", tr("正在统计目录占用…")}, {"reading_project", tr("正在读取工程…")},
        {"validating_project", tr("正在校验工程资源…")}, {"checking_project", tr("正在校验工程资源…")},
        {"exporting_project", tr("正在导出工程…")}, {"packing_project", tr("正在打包工程…")},
        {"checking_preview", tr("正在核对预览状态…")}, {"loading_candidates", tr("正在加载候选素材…")}
    };
    return labels.value(stage, stage);
}

void MainWindow::showTaskProgress(QProcess *child, const QJsonObject &progress)
{
    const bool startup = child == startupLibraryProcess;
    const bool summary = child == process && job.libraryOperation == "library-summary";
    if (closing || (startup && startupLibraryId.isEmpty()) ||
        (child == process && (job.type == Job::None || job.cancelRequested)) ||
        (child == editor && editorOperation.isEmpty()) ||
        (!startup && !summary && taskDialog->isHidden()))
    {
        return;
    }
    const auto stage = progressStageLabel(progress["stage"].toString());
    const auto activities = progress["activities"].toArray();
    const QHash<QString, QString> activityLabels
    {
        {"normalization", tr("归一化")}, {"features", tr("特征处理")},
        {"matching", tr("匹配")}
    };
    const QHash<QString, QString> units
    {
        {"images", tr("张")}, {"tiles", tr("块")}, {"rows", tr("行")},
        {"files", tr("个文件")}, {"assets", tr("项资源")}
    };
    QStringList counts;
    int percent = -1;
    bool unknownTotal = false;
    for (const auto &value : activities)
    {
        const auto item = value.toObject();
        const auto completed = item["completed"].toInteger(-1);
        const auto total = item["total"].toInteger(-1);
        if (completed < 0)
        {
            continue;
        }
        const auto label = activityLabels.value(item["id"].toString());
        auto count = total > 0 ? tr("%L1 / %L2").arg(completed).arg(total) : QLocale().toString(completed);
        const auto unit = units.value(item["unit"].toString());
        if (!unit.isEmpty())
        {
            count = tr("%1 %2").arg(count, unit);
        }
        if (total <= 0)
        {
            count = tr("已处理 %1").arg(count);
            unknownTotal = true;
        }
        const auto rate = item["ratePerSecond"].toDouble();
        if (rate > 0 && !unit.isEmpty())
        {
            const auto speed = rate < 0.1 ? tr("小于 %1").arg(QLocale().toString(0.1, 'f', 1))
                                          : QLocale().toString(rate, 'f', rate < 100 ? 1 : 0);
            count = tr("%1（%2 %3/秒）").arg(count, speed, unit);
        }
        counts.append(label.isEmpty() ? count : tr("%1 %2").arg(label, count));
        if (total > 0)
        {
            const int activityPercent = int(100.0 * qMin(completed, total) / total);
            // 并行建库时，归一化处理完仍可能需要等待特征提取。
            percent = percent < 0 ? activityPercent : qMin(percent, activityPercent);
        }
    }
    if (unknownTotal && percent == 100)
    {
        percent = -1;
    }
    const auto setBar = [percent](QProgressBar *bar)
    {
        bar->setRange(0, percent < 0 ? 0 : 100);
        if (percent >= 0)
        {
            bar->setValue(percent);
        }
    };
    const auto detail = counts.join(QStringLiteral(" · "));
    if (startup || summary)
    {
        // A summary may run while a startup check is already shown in the status bar.
        if (summary && !startupLibraryId.isEmpty())
        {
            return;
        }
        const auto *entry = startup ? libraries.find(startupLibraryId) : &job.libraryEntry;
        if (entry)
        {
            const auto text = startup ? tr("启动检查“%1” · %2").arg(entry->name, stage)
                                      : tr("图库“%1” · %2").arg(entry->name, stage);
            backgroundProgressLabel->setText(detail.isEmpty() ? text : tr("%1 · %2").arg(text, detail));
            setBar(backgroundProgressBar);
            statusBar()->show();
        }
        return;
    }
    if (!stage.isEmpty())
    {
        taskMessage->setText(stage);
    }
    taskCounts->setText(detail);
    taskCounts->setVisible(!detail.isEmpty());
    setBar(taskProgress);
    if (job.type == Job::Export || editorOperation == "export" ||
        (editorOperation == "preview" && !pendingExport.isEmpty()))
    {
        setBar(ui->exportProgress);
        ui->summaryState->setText(detail.isEmpty() ? taskMessage->text() : tr("%1 · %2").arg(taskMessage->text(), detail));
    }
}

void MainWindow::readTaskOutput(QProcess *child, bool finished)
{
    const bool startup = child == startupLibraryProcess;
    auto &decoder = startup ? startupOutputDecoder : child == process ? jobOutputDecoder : editorOutputDecoder;
    auto &tail = startup ? startupOutputTail : child == process ? jobOutputTail : editorOutputTail;
    tail += decoder(child->readAllStandardError());
    tail.replace('\r', '\n');
    if (finished && !tail.endsWith('\n'))
    {
        tail += '\n';
    }

    const auto marker = QStringLiteral("MOSAICRAFT_PROGRESS ");
    const auto legacyMarker = QStringLiteral("MOSAICRAFT_STAGE ");
    const int requestId = child == editor ? editorProgressId : (startup || job.type == Job::Library ? 1 : 0);
    QString logs;
    qsizetype start = 0;
    for (auto end = tail.indexOf('\n'); end >= 0; end = tail.indexOf('\n', start))
    {
        const QStringView line = QStringView(tail).mid(start, end - start);
        start = end + 1;
        if (line.startsWith(marker))
        {
            const auto frame = QJsonDocument::fromJson(line.mid(marker.size()).toUtf8()).object();
            // stderr and the final stdout reply may arrive in either order in the persistent preview session.
            if (frame["requestId"].toInt(-1) == requestId)
            {
                const auto progress = frame["progress"].toObject();
                if (!progress.isEmpty())
                {
                    showTaskProgress(child, progress);
                }
            }
        }
        else if (child != editor && line.startsWith(legacyMarker))
        {
            showTaskProgress(child, {{"stage", line.mid(legacyMarker.size()).toString()}});
        }
        else if (!line.isEmpty())
        {
            logs += line;
            logs += '\n';
        }
    }
    tail.remove(0, start);
    if (tail.size() > logCharacterLimit)
    {
        logs += std::exchange(tail, QString{});
    }
    if (startup)
    {
        startupDiagnostics = (startupDiagnostics + logs).right(16000);
    }
    else
    {
        if (child == process)
        {
            job.diagnostics = (job.diagnostics + logs).right(16000);
        }
        appendLog(logs, false);
    }
}

void MainWindow::setupTaskDialog()
{
    // A child overlay leaves the window frame and the Windows caption buttons interactive.
    taskDialog = new QWidget(this);
    taskDialog->setObjectName("taskDialog");
    taskDialog->setAttribute(Qt::WA_StyledBackground);
    taskDialog->setFocusPolicy(Qt::StrongFocus);
    taskDialog->setAccessibleName(tr("任务进度"));
    taskDialog->setStyleSheet(
        "QWidget#taskDialog { background: rgba(0, 0, 0, 116); }"
        "QFrame#taskDialogPanel { background: #303030; border: 1px solid #686868; border-radius: 5px; }");
    auto layout = new QGridLayout(taskDialog);
    auto panel = new QFrame(taskDialog);
    panel->setObjectName("taskDialogPanel");
    panel->setMinimumWidth(330);
    auto panelLayout = new QVBoxLayout(panel);
    panelLayout->setContentsMargins(24, 20, 24, 20);
    panelLayout->setSpacing(14);
    taskMessage = new QLabel(panel);
    taskMessage->setTextFormat(Qt::PlainText);
    taskProgress = new QProgressBar(panel);
    taskProgress->setAccessibleName(tr("当前阶段进度"));
    taskProgress->setObjectName("taskProgress");
    taskProgress->setRange(0, 0);
    taskProgress->setTextVisible(false);
    taskCounts = new QLabel(panel);
    taskCounts->setTextFormat(Qt::PlainText);
    taskCounts->setWordWrap(true);
    taskCounts->hide();
    panelLayout->addWidget(taskMessage);
    panelLayout->addWidget(taskProgress);
    panelLayout->addWidget(taskCounts);
    taskCancel = new QPushButton(tr("取消任务"), panel);
    taskCancel->hide();
    panelLayout->addWidget(taskCancel);
    connect(taskCancel, &QPushButton::clicked, this, &MainWindow::cancelLibraryTask);
    layout->addWidget(panel, 0, 0, Qt::AlignCenter);
    taskDialog->hide();
    ui->workspaceRoot->installEventFilter(this);

    backgroundProgressLabel = new QLabel(this);
    backgroundProgressLabel->setTextFormat(Qt::PlainText);
    backgroundProgressBar = new QProgressBar(this);
    backgroundProgressBar->setObjectName("backgroundProgress");
    backgroundProgressBar->setAccessibleName(tr("后台任务进度"));
    backgroundProgressBar->setTextVisible(false);
    backgroundProgressBar->setFixedWidth(120);
    statusBar()->addWidget(backgroundProgressLabel, 1);
    statusBar()->addPermanentWidget(backgroundProgressBar);
    statusBar()->hide();

    shutdownTimer = new QTimer(this);
    shutdownTimer->setSingleShot(true);
    connect(shutdownTimer, &QTimer::timeout, this, [this] {
        for (auto child : {process, editor})
        {
            if (child->state() != QProcess::NotRunning) child->kill();
        }
    });
    for (auto child : {process, editor})
    {
        connect(child, &QProcess::stateChanged, this, [this](QProcess::ProcessState state) {
            if (closing && state == QProcess::NotRunning)
                QTimer::singleShot(0, this, &MainWindow::finishClosing);
        });
    }
}

void MainWindow::setTaskMessage(const QString &message)
{
    refreshPreviewMemory();
    appendLog(message);
    taskMessage->setText(message);
    taskProgress->setRange(0, 0);
    taskCounts->clear();
    taskCounts->hide();
    if (!taskDialog->isHidden()) return;

    for (auto action : ui->menuBar->actions()) action->setEnabled(false);
    ui->workspaceRoot->setEnabled(false);
    taskDialog->setGeometry(ui->workspaceRoot->geometry());
    taskDialog->show();
    taskDialog->raise();
    taskDialog->setFocus();
}

void MainWindow::dismissTaskDialog()
{
    taskDialog->hide();
    ui->workspaceRoot->setEnabled(true);
    taskCancel->hide();
    for (auto action : ui->menuBar->actions()) action->setEnabled(true);

}

void MainWindow::prepareTaskProcess(QProcess *child)
{
    auto &decoder = child == process ? jobOutputDecoder : editorOutputDecoder;
    auto &tail = child == process ? jobOutputTail : editorOutputTail;
    decoder.resetState();
    tail.clear();
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("MOSAICRAFT_DESKTOP_PROGRESS", "1");
    auto &control = child == process && job.type == Job::Library ? libraryTaskControl : taskControl;
    if (!control)
    {
        control = std::make_unique<QTemporaryDir>();
    }
    if (!control->isValid())
    {
        child->setProcessEnvironment(environment);
        return;
    }
    environment.insert("MOSAICRAFT_DESKTOP_CANCEL_FILE", control->filePath(cancellationFile));
    child->setProcessEnvironment(environment);
}

void MainWindow::stopTasks()
{
    closing = true;
    setTaskMessage(tr("正在结束任务…"));
    updateOutputControls();
    for (const auto *control : {taskControl.get(), libraryTaskControl.get()})
    {
        if (control && control->isValid())
        {
            QFile request(control->filePath(cancellationFile));
            if (request.open(QIODevice::WriteOnly))
            {
                request.close();
            }
        }
    }
    editor->closeWriteChannel();
    shutdownTimer->start(shutdownGraceMs);
    QTimer::singleShot(0, this, &MainWindow::finishClosing);
}

void MainWindow::finishClosing()
{
    if (!closing || process->state() != QProcess::NotRunning || editor->state() != QProcess::NotRunning) return;

    shutdownTimer->stop();
    job = {};
    editorCommand.clear();
    editorResponse.clear();
    editorRequest = {};
    editorOperation.clear();
    editorOwner = -1;
    pendingExport.clear();
    pendingPreview.reset();
    taskControl.reset();
    libraryTaskControl.reset();
    dismissTaskDialog();
    closing = false;
    updateEditorControls();
    updateOutputControls();
    close();
}

void MainWindow::setupJobProcess()
{
    connect(process, &QProcess::readyReadStandardOutput, this, [this] {
        const auto bytes = process->readAllStandardOutput();
        if (closing) return;
        if (job.response.size() <= responseLimit)
        {
            job.response.append(bytes);
        }
    });
    connect(process, &QProcess::readyReadStandardError, this, [this] {
        readTaskOutput(process);
    });
    connect(process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
        {
            finishJob(false, tr("无法启动命令行程序“%1”。%2")
                                .arg(QDir::toNativeSeparators(process->program()), process->errorString()));
        }
    });
    connect(process, &QProcess::finished, this, [this](int exitCode, QProcess::ExitStatus status) {
        readTaskOutput(process, true);
        const auto bytes = process->readAllStandardOutput();
        if (job.response.size() <= responseLimit)
        {
            job.response.append(bytes);
        }
        if (status == QProcess::CrashExit)
        {
            finishJob(false, tr("命令行程序异常退出（退出代码 %1）。").arg(exitCode));
        }
        else
        {
            finishJob(exitCode == 0, exitCode == 0 ? QString{} : tr("命令行程序退出代码为 %1。").arg(exitCode));
        }
    });
}

bool MainWindow::busy() const
{
    return closing || job.type != Job::None || !editorOperation.isEmpty();
}

QString MainWindow::resolveCli() const
{
    const auto configured = settings.value("general/cli").toString();
    if (!configured.isEmpty())
    {
        const QFileInfo file(configured);
        return file.isFile() && file.isExecutable() ? file.absoluteFilePath() : QString{};
    }
#ifdef Q_OS_WIN
    const auto filename = QStringLiteral("mosaicraft.exe");
#else
    const auto filename = QStringLiteral("mosaicraft");
#endif
    const QFileInfo adjacent(QDir(QCoreApplication::applicationDirPath()).filePath(filename));
    return adjacent.isFile() && adjacent.isExecutable() ? adjacent.absoluteFilePath() : QStandardPaths::findExecutable(filename);
}

void MainWindow::runJob(Job type, const QStringList &args, const QString &destination)
{
    if (busy()) return;
    const auto cli = resolveCli();
    if (cli.isEmpty())
    {
        QMessageBox::warning(this, windowTitle(), tr("未找到 Mosaicraft CLI。请在「设置 → 通用设置」选择桌面版的程序。"));
        return;
    }
    job = {type, activeDocument, destination, {}, {}};
    updateEditorControls();
    updateOutputControls();
    setTaskMessage(type == Job::Export ? tr("正在导出作品…") : tr("正在生成预览图…"));
    prepareTaskProcess(process);
    process->start(cli, args + QStringList{"--json"}, QIODevice::ReadOnly);
}

void MainWindow::finishJob(bool processSucceeded, const QString &failure)
{
    if (closing || job.type == Job::None)
    {
        return;
    }
    const auto completed = std::exchange(job, JobState{});
    dismissTaskDialog();
    QJsonObject body;
    auto message = taskResultMessage(completed.response, completed.diagnostics, failure, body);
    bool ok = processSucceeded && body["ok"].toBool();
    if (completed.type == Job::Library)
    {
        if (completed.libraryOperation == "library-summary" && startupLibraryId.isEmpty())
        {
            statusBar()->hide();
        }
        libraryTaskControl.reset();
        if (completed.cancelRequested && !ok)
        {
            message = tr("任务已取消。");
        }
        finishLibraryTask(completed, ok, body, message);
        return;
    }
    if (!ok)
    {
        const auto detail = body["diagnostic"].toObject()["message"].toString();
        if (!detail.isEmpty() && detail != body["message"].toString())
        {
            message += '\n' + detail;
        }
    }
    if (completed.type == Job::PortablePreview)
    {
        ok = finishPortablePreview(completed, ok, message);
    }
    if (completed.type == Job::Export)
    {
        finishExport(completed, ok, body);
    }
    if (ok)
    {
        appendLog(completed.type == Job::Export ? tr("导出完成") : tr("预览图已生成"));
    }
    else
    {
        appendLog(tr("任务失败") + '\n' + message);
        updateOutputControls();
        QMessageBox::warning(this, windowTitle(), message);
    }
    updateEditorControls();
    updateOutputControls();
}

QString MainWindow::taskResultMessage(const QByteArray &response, const QString &diagnostics, const QString &processError,
                                      QJsonObject &result) const
{
    QStringList details;
    if (!processError.isEmpty())
    {
        details.append(processError);
    }
    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(response, &parseError);
    if (document.isObject() && document.object()["ok"].isBool())
    {
        result = document.object();
        const auto message = result["message"].toString();
        if (!message.isEmpty())
        {
            details.append(message);
        }
        else if (!result["ok"].toBool() && details.isEmpty() && result["diagnostic"].toObject()["message"].toString().isEmpty())
        {
            details.append(tr("命令行程序报告失败，但未返回原因。"));
        }
    }
    else if (!response.trimmed().isEmpty())
    {
        if (parseError.error != QJsonParseError::NoError)
        {
            details.append(tr("任务结果在字节偏移 %1 处解析失败。%2").arg(parseError.offset).arg(parseError.errorString()));
        }
        else if (!document.isObject())
        {
            details.append(tr("任务结果的顶层必须是 JSON 对象。"));
        }
        else
        {
            details.append(tr("任务结果缺少布尔类型的 ok 字段。"));
        }
    }
    else if (processError.isEmpty())
    {
        details.append(tr("命令行程序未返回任务结果。"));
    }
    if (result.isEmpty() && !diagnostics.trimmed().isEmpty())
    {
        details.append(diagnostics.trimmed().right(1400));
    }
    return details.join('\n');
}

void MainWindow::cancelLibraryTask()
{
    if (job.type != Job::Library || !libraryTaskControl || job.cancelRequested)
    {
        return;
    }
    QFile request(libraryTaskControl->filePath(cancellationFile));
    if (request.open(QIODevice::WriteOnly))
    {
        request.close();
        job.cancelRequested = true;
        taskCancel->setEnabled(false);
        setTaskMessage(tr("正在取消图库任务…"));
    }
}
