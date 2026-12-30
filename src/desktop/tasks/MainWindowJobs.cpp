#include "window/MainWindow.h"

#include "dialogs/Dialogs.h"
#include "core/api/ApiJson.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "ui_LibraryWindow.h"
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
#include <QPointer>
#include "core/normalize/crop/SmartCrop.h"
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
constexpr int logCharacterLimit = 256 * 1024;

QString percentText(double percent)
{
    // 小数取整不能让尚未完成的步骤提前显示 100%。
    const double display = percent < 100 ? qMin(99.9, percent) : 100.0;
    return QLocale().toString(display, 'f', display == static_cast<int>(display) ? 0 : 1) + '%';
}

void setProgressBar(QProgressBar *bar, QLabel *label, std::optional<double> percent)
{
    label->setText(percent ? percentText(*percent) : QString{});
    bar->setRange(0, percent ? 100 : 0);
    if (percent)
    {
        bar->setValue(static_cast<int>(*percent));
    }
}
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
        {"preparing_target", tr("正在准备目标图…")},
        {"reading_library", tr("正在读取图库…")}, {"preparing_library", tr("正在准备图库特征…")},
        {"reading_metadata", tr("正在读取图库元数据…")},
        {"loading_crop_models", tr("正在加载裁剪模型…")}, {"normalizing", tr("正在归一化素材…")},
        {"preparing_images", tr("正在归一化素材并提取特征…")}, {"building_index", tr("正在准备搜索索引…")},
        {"matching", tr("正在匹配素材…")}, {"writing_output", tr("正在写入成品…")},
        {"optimizing_avif_grid", tr("正在优化 AVIF Grid 分块…")},
        {"composing_output", tr("正在拼贴成品…")}, {"encoding_output", tr("正在编码成品…")},
        {"writing_preview", tr("正在生成预览图…")}, {"composing_preview", tr("正在合成预览总览…")},
        {"building_pyramid", tr("正在构建缩放图层…")}, {"analyzing", tr("正在汇总结果…")},
        {"reordering_library", tr("正在读取素材编号…")}, {"finalizing", tr("正在完成任务…")},
        {"checking_color_order", tr("正在核对素材路径和颜色…")},
        {"sorting_library", tr("正在按颜色排序…")}, {"renaming_library", tr("正在重命名素材…")},
        {"saving_index", tr("正在保存搜索索引…")}, {"publishing_output", tr("正在发布输出…")},
        {"finishing_encoding", tr("正在完成编码写入…")},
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

void MainWindow::showTaskProgress(quint64 id, const mosaicraft::ProgressSnapshot &progress)
{
    const bool startup = id && id == startupTask;
    const bool summary = id == jobTask && job.libraryOperation == "library-summary";
    if (closing || (startup && startupLibraryId.isEmpty()) ||
        (id == jobTask && (job.type == Job::None || job.cancelRequested)) ||
        (id == editorTask && editorOperation.isEmpty()) ||
        (!startup && !summary && taskDialog->isHidden()))
    {
        return;
    }
    auto stage = progressStageLabel(QString::fromStdString(progress.stage));
    if (progress.stageIndex > 0)
    {
        stage = tr("阶段 %L1 · %2").arg(progress.stageIndex).arg(stage);
    }
    const auto &activities = progress.activities;
    const QHash<QString, QString> activityLabels
    {
        {"normalization", tr("归一化")}, {"features", tr("特征处理")},
        {"matching", tr("匹配")}, {"database_write", tr("数据库写入")},
        {"index_vectors", tr("整理特征向量")}, {"index_entries", tr("插入索引向量")},
        {"image_version", tr("校验目标图")},
        {"image_decode", tr("解码图片")}, {"image_rows", tr("读取像素行")}, {"image_scale", tr("缩放目标图")},
        {"jxl_pixels", tr("JPEG XL 已解码像素")}, {"avif_items", tr("AVIF 已读取块")},
        {"jxl_blocks", tr("JPEG XL 已读取")}, {"avif_tiles", tr("AVIF 已完成块")},
        {"avif_candidates", tr("AVIF 合并方案")},
        {"avif_encodes", tr("AV1 已编码")}, {"avif_reused", tr("素材编码已复用")}
    };
    const QHash<QString, QString> units
    {
        {"images", tr("张")}, {"tiles", tr("块")}, {"rows", tr("行")},
        {"files", tr("个文件")}, {"assets", tr("项资源")}, {"records", tr("条记录")},
        {"artifacts", tr("个产物")}, {"jxl_blocks", tr("个 8×8 块")}
    };
    QStringList counts;
    for (const auto &item : activities)
    {
        const auto completed = qulonglong(item.completed);
        const auto total = qlonglong(item.total);
        const auto label = activityLabels.value(QString::fromStdString(item.id));
        auto count = total > 0 ? tr("%L1 / %L2").arg(completed).arg(total) : QLocale().toString(completed);
        const auto unit = units.value(QString::fromStdString(item.unit));
        if (!unit.isEmpty())
        {
            count = tr("%1 %2").arg(count, unit);
        }
        if (total <= 0)
        {
            count = tr("已处理 %1").arg(count);
        }
        const auto rate = item.ratePerSecond.value_or(0);
        if (rate > 0 && !unit.isEmpty())
        {
            const auto speed = rate < 0.1 ? tr("小于 %1").arg(QLocale().toString(0.1, 'f', 1))
                                          : QLocale().toString(rate, 'f', rate < 100 ? 1 : 0);
            count = tr("%1（%2 %3/秒）").arg(count, speed, unit);
        }
        if (const auto percent = item.percent(); percent && activities.size() > 1)
        {
            count = tr("%1 · %2").arg(percentText(*percent), count);
        }
        if (const auto remaining = item.remainingSeconds(); remaining && *remaining >= 1)
        {
            count += tr(" · 约剩 %1 秒").arg(QLocale().toString(*remaining, 'f', 0));
        }
        counts.append(label.isEmpty() ? count : tr("%1 %2").arg(label, count));
    }
    const auto percent = progress.stagePercent();
    const auto elapsed = tr("已耗时 %1 秒").arg(QLocale().toString(progress.elapsedSeconds, 'f', 1));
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
            auto text = tr("图库“%1” · %2").arg(entry->name, stage);
            if (startup)
            {
                // 前台任务可以让当前检查重新排队，只有已结束的检查才算入总体进度。
                const auto total = startupChecksCompleted + startupLibraryChecks.size() + 1;
                text = tr("启动检查 %L1/%L2（%3） · “%4” · %5")
                    .arg(startupChecksCompleted).arg(total)
                    .arg(percentText(100.0 * startupChecksCompleted / total), entry->name, stage);
            }
            backgroundProgressLabel->setText(detail.isEmpty() ? tr("%1 · %2").arg(text, elapsed)
                                                               : tr("%1 · %2 · %3").arg(text, detail, elapsed));
            setProgressBar(backgroundProgressBar, backgroundProgressPercent, percent);
            statusBar()->show();
        }
        return;
    }
    if (!stage.isEmpty())
    {
        taskMessage->setText(stage);
    }
    counts.append(elapsed);
    taskCounts->setText(counts.join('\n'));
    taskCounts->setVisible(!counts.isEmpty());
    setProgressBar(taskProgress, taskProgressPercent, percent);
    if (job.type == Job::Export || editorOperation == "export" ||
        (editorOperation == "preview" && !pendingExport.isEmpty()))
    {
        setProgressBar(ui->exportProgress, ui->exportProgressPercent, percent);
        ui->summaryState->setText(detail.isEmpty() ? taskMessage->text() : tr("%1 · %2").arg(taskMessage->text(), detail));
        ui->exportElapsed->setText(elapsed);
        ui->exportElapsed->show();
    }
}

quint64 MainWindow::submitTask(DesktopTasks::Work work, DesktopTasks::Completion done, bool background,
                                std::optional<DesktopTaskRecord> record)
{
    if (!background)
    {
        yieldStartupCheck();
    }
    return tasks.submit(std::move(work), std::move(done),
        [this](quint64 id, const auto &progress)
        {
            if (id == jobTask || id == editorTask || id == startupTask)
            {
                showTaskProgress(id, progress);
            }
        },
        [this](quint64 id, const auto &event)
        {
            if (id == jobTask || id == editorTask || id == startupTask)
            {
                auto message = QString::fromStdString(event.message);
                const auto path = QString::fromStdString(event.path);
                if (!path.isEmpty() && !message.contains(path))
                {
                    message += QStringLiteral(" — ") + path;
                }
                appendLog(QStringLiteral("[%1] %2").arg(QString::fromStdString(event.code), message));
            }
        }, background, std::move(record));
}

std::function<void(QDialog &, std::function<void(const DesktopCapabilities &)>)> MainWindow::deviceProbe()
{
    return [this](QDialog &dialog, auto done) { probeCapabilities(dialog, std::move(done)); };
}

void MainWindow::probeCapabilities(QDialog &dialog, std::function<void(const DesktopCapabilities &)> done)
{
    const QPointer<QDialog> guard(&dialog);
    const auto task = tasks.submit([](auto &, auto &runtime) -> DesktopTaskResult
    {
        auto devices = mosaicraft::compute::devices();
        runtime.checkCanceled();
        const bool build = mosaicraft::smartCropAvailable() && mosaicraft::smartCropModelsInstalled();
        const auto vulkan = build ? mosaicraft::smartCropVulkanCapabilities() : mosaicraft::SmartCropVulkanCapabilities{};
        return DesktopCapabilities{std::move(devices), build, build && mosaicraft::smartCropCudaAvailable(),
                                   vulkan.vulkan, vulkan.cudaVulkan};
    }, [guard, done = std::move(done)](quint64, DesktopTaskResult result)
    {
        if (guard)
        {
            if (const auto *capabilities = std::get_if<DesktopCapabilities>(&result))
            {
                done(*capabilities);
            }
        }
    }, {}, {}, true);
    connect(&dialog, &QObject::destroyed, this, [this, task] { tasks.cancel(task); });
}

void MainWindow::setupTaskDialog()
{
    // A child overlay leaves the window frame and the Windows caption buttons interactive.
    taskDialog = new QWidget(this);
    taskDialog->setObjectName("taskDialog");
    taskDialog->setAttribute(Qt::WA_StyledBackground);
    taskDialog->setFocusPolicy(Qt::StrongFocus);
    taskDialog->setAccessibleName(tr("任务进度"));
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
    taskProgressPercent = new QLabel(panel);
    taskProgressPercent->setObjectName("taskProgressPercent");
    auto progressRow = new QHBoxLayout;
    progressRow->addWidget(taskProgress, 1);
    progressRow->addWidget(taskProgressPercent);
    taskCounts = new QLabel(panel);
    taskCounts->setTextFormat(Qt::PlainText);
    taskCounts->setWordWrap(true);
    taskCounts->hide();
    panelLayout->addWidget(taskMessage);
    panelLayout->addLayout(progressRow);
    panelLayout->addWidget(taskCounts);
    taskCancel = new QPushButton(tr("取消任务"), panel);
    taskCancel->setProperty("pill", true);
    taskCancel->hide();
    panelLayout->addWidget(taskCancel);
    connect(taskCancel, &QPushButton::clicked, this, &MainWindow::cancelLibraryTask);
    layout->addWidget(panel, 0, 0, Qt::AlignCenter);
    taskDialog->hide();
    ui->workspaceRoot->installEventFilter(this);
    libraryWindow->installEventFilter(this);
    connect(libraryWindow, &QDialog::finished, this, [this] {
        if (taskDialog->parentWidget() == libraryWindow && !taskDialog->isHidden())
        {
            showTaskDialog(this);
        }
    });

    backgroundProgressLabel = new QLabel(this);
    backgroundProgressLabel->setTextFormat(Qt::PlainText);
    backgroundProgressBar = new QProgressBar(this);
    backgroundProgressBar->setObjectName("backgroundProgress");
    backgroundProgressBar->setAccessibleName(tr("后台任务进度"));
    backgroundProgressBar->setTextVisible(false);
    backgroundProgressBar->setFixedWidth(120);
    backgroundProgressPercent = new QLabel(this);
    backgroundProgressPercent->setObjectName("backgroundProgressPercent");
    statusBar()->addWidget(backgroundProgressLabel, 1);
    statusBar()->addPermanentWidget(backgroundProgressBar);
    statusBar()->addPermanentWidget(backgroundProgressPercent);
    statusBar()->hide();


}

void MainWindow::setTaskMessage(const QString &message)
{
    refreshPreviewMemory();
    appendLog(message);
    taskMessage->setText(message);
    setProgressBar(taskProgress, taskProgressPercent, {});
    taskCounts->clear();
    taskCounts->hide();
    for (auto action : ui->menuBar->actions()) action->setEnabled(false);
    ui->actionLibrarySettings->setEnabled(false);
    ui->workspaceRoot->setEnabled(false);
    libraryUi->libraryContent->setEnabled(false);
    const bool showInLibrary = !closing && job.type == Job::Library &&
                               libraryWindow->isVisible() && !libraryWindow->isMinimized();
    showTaskDialog(showInLibrary ? static_cast<QWidget *>(libraryWindow) : this);
}

void MainWindow::showTaskDialog(QWidget *window)
{
    if (taskDialog->parentWidget() != window)
    {
        taskDialog->setParent(window);
    }
    taskDialog->setGeometry(window == this ? ui->workspaceRoot->geometry() : libraryUi->libraryContent->geometry());
    taskDialog->show();
    taskDialog->raise();
    taskDialog->setFocus();
}

void MainWindow::dismissTaskDialog()
{
    taskDialog->hide();
    ui->workspaceRoot->setEnabled(true);
    libraryUi->libraryContent->setEnabled(true);
    ui->actionLibrarySettings->setEnabled(true);
    taskCancel->hide();
    for (auto action : ui->menuBar->actions()) action->setEnabled(true);

}

void MainWindow::stopTasks()
{
    closing = true;
    startupLibraryChecks.clear();
    setTaskMessage(tr("正在结束任务…"));
    updateOutputControls();
    tasks.cancelAll();
    finishClosing();
}

void MainWindow::finishClosing()
{
    if (!closing || jobTask || editorTask || startupTask)
    {
        return;
    }
    job = {};
    editorOperation.clear();
    closePreviewSession();
    pendingExport.clear();
    pendingPreview.reset();
    dismissTaskDialog();
    closing = false;
    updateEditorControls();
    updateOutputControls();
    close();
}

bool MainWindow::busy() const
{
    return closing || job.type != Job::None || !editorOperation.isEmpty();
}

void MainWindow::runJob(Job type, const QString &destination)
{
    if (busy())
    {
        return;
    }
    const auto &document = documents[activeDocument];
    DesktopTasks::Work work;
    DesktopTaskRecord record;
    const auto zip = type == Job::Export ? htmlZipLevel() : std::nullopt;
    if (document.manifest.isEmpty())
    {
        auto request = buildMosaicRequest(document, destination);
        record = documentTaskRecord("mosaic-export", destination, mosaicraft::mosaicRequestToJson(request), request.resourceMonitor);
        work = [request = std::move(request), zip](auto &, auto &runtime)
        {
            const mosaicraft::DesktopOutputScope memory;
            runtime.requestOutputPreview();
            if (zip)
            {
                return runDesktopHtmlArchive(request.outputPath, request.overwrite, *zip,
                    {request.inputPath, QFileInfo(QString::fromStdString(request.dbPath)).absolutePath().toStdString()},
                    runtime, [&](const std::string &html)
                {
                    auto staged = request;
                    staged.outputPath = html;
                    staged.overwrite = false;
                    staged.deferUsageUntilPublication = true;
                    return mosaicraft::MosaicService().run(staged, runtime);
                });
            }
            return mosaicraft::MosaicService().run(request, runtime);
        };
    }
    else
    {
        auto request = buildProjectRequest(document, destination, type == Job::PortablePreview);
        record = documentTaskRecord(type == Job::Export ? "project-render" : "project-preview", destination,
                                    mosaicraft::projectRequestToJson(request), request.resourceMonitor);
        const auto viewport = ui->editorImageView->viewport();
        const auto viewportPixels = viewport->size() * viewport->devicePixelRatioF();
        const cv::Size pixels{viewportPixels.width(), viewportPixels.height()};
        const auto memoryPercent = programMemoryPercent(settings);
        work = [request = std::move(request), zip, type, memoryPercent, pixels](auto &, auto &runtime)
            -> DesktopTaskResult
        {
            const mosaicraft::DesktopOutputScope memory;
            if (type == Job::PortablePreview)
            {
                return mosaicraft::ProjectService().preview(request, runtime, memoryPercent, pixels);
            }
            runtime.requestOutputPreview();
            if (zip)
            {
                return runDesktopHtmlArchive(request.outputPath, request.overwrite, *zip,
                    {QFileInfo(QString::fromStdString(request.projectPath)).absolutePath().toStdString()},
                    runtime, [&](const std::string &html)
                {
                    auto staged = request;
                    staged.outputPath = html;
                    staged.overwrite = false;
                    return mosaicraft::ProjectService().render(staged, runtime);
                });
            }
            return mosaicraft::ProjectService().render(request, runtime);
        };
    }
    job = {type, activeDocument, destination};
    updateEditorControls();
    updateOutputControls();
    setTaskMessage(type == Job::Export ? tr("正在导出作品…") : tr("正在生成预览图…"));
    taskCancel->setEnabled(true);
    taskCancel->show();
    jobTask = submitTask(std::move(work), [this](quint64 id, DesktopTaskResult result)
    {
        finishJob(id, std::move(result));
    }, false, std::move(record));
}

void MainWindow::runToolTask(bool inLibrary, const QString &message, DesktopTasks::Work work,
                             std::function<void(const DesktopToolResult &)> done, std::optional<DesktopTaskRecord> record)
{
    if (busy())
    {
        return;
    }
    job.type = inLibrary ? Job::Library : Job::Tool;
    taskCancel->setEnabled(true);
    taskCancel->show();
    setTaskMessage(message);
    updateEditorControls();
    updateOutputControls();
    updateLibraryActions();
    jobTask = submitTask(std::move(work), [this, inLibrary, done = std::move(done)](quint64 id, DesktopTaskResult result)
    {
        if (id != jobTask)
        {
            return;
        }
        jobTask = 0;
        if (closing)
        {
            finishClosing();
            return;
        }
        const auto completed = std::exchange(job, JobState{});
        dismissTaskDialog();
        updateEditorControls();
        updateOutputControls();
        updateLibraryActions();
        const auto *tool = std::get_if<DesktopToolResult>(&result);
        const auto &status = tool ? tool->status : std::get<mosaicraft::ServiceResult>(result);
        QWidget *parent = inLibrary ? static_cast<QWidget *>(libraryWindow) : this;
        if (completed.cancelRequested && !status.ok)
        {
            appendLog(tr("任务已取消。"));
        }
        else if (!status.ok)
        {
            const auto error = libraryFailure(status, QString::fromStdString(status.message));
            appendLog(error);
            QMessageBox::warning(parent, windowTitle(), error);
        }
        else
        {
            done(*tool);
        }
    }, false, std::move(record));
}

void MainWindow::finishJob(quint64 id, DesktopTaskResult result)
{
    if (id != jobTask)
    {
        return;
    }
    jobTask = 0;
    if (closing)
    {
        finishClosing();
        return;
    }
    const auto completed = std::exchange(job, JobState{});
    dismissTaskDialog();
    const auto *library = std::get_if<mosaicraft::DesktopLibraryResult>(&result);
    auto *portablePreview = std::get_if<mosaicraft::EditorPreviewResult>(&result);
    const auto &body = library ? library->status : portablePreview ? portablePreview->status :
        std::get<mosaicraft::ServiceResult>(result);
    bool ok = body.ok;
    auto message = QString::fromStdString(body.message);
    const auto detail = QString::fromStdString(body.runtime.diagnostic.message);
    if (!ok && !detail.isEmpty() && detail != message)
    {
        if (!message.isEmpty())
        {
            message += '\n';
        }
        message += detail;
    }
    if (completed.type == Job::Library)
    {
        if (completed.libraryOperation == "library-summary")
        {
            statusBar()->hide();
        }
        if (completed.cancelRequested && !ok)
        {
            message = tr("任务已取消。");
        }
        finishLibraryTask(completed, library ? *library : mosaicraft::DesktopLibraryResult{body}, message);
        return;
    }
    if (completed.type == Job::PortablePreview)
    {
        ok = portablePreview && finishPortablePreview(completed, *portablePreview, message);
        if (!portablePreview)
        {
            pendingPreview.reset();
        }
        if (ok)
        {
            message.clear();
        }
    }
    if (completed.type == Job::Export)
    {
        finishExport(completed, ok, body);
    }
    if (ok)
    {
        appendLog(completed.type == Job::Export ? tr("导出完成") : tr("预览图已生成"));
        if (const auto &plan = body.runtime.avifPlan; plan && plan->grid)
        {
            const auto &metrics = body.runtime.metrics;
            const auto value = [&](const char *key)
            {
                const auto it = metrics.find(key);
                return it == metrics.end() ? 0ULL : qulonglong(it->second);
            };
            const auto policy = plan->materialAligned ? tr("素材 Grid") :
                QString::fromLatin1(plan->policyUsed) == "manual" ? tr("手动 Grid") : tr("普通大块 Grid");
            appendLog(tr("AVIF %1 · 编码 %L2 / %L3 块 · 素材复用 %L4 块 · 码流去重 %L5 块 · 节省 %L6 字节")
                .arg(policy).arg(value("avifActualEncodes")).arg(plan->count()).arg(value("avifMaterialReuseHits"))
                .arg(value("avifPayloadDedupHits")).arg(value("avifDedupSavedBytes")));
            if (plan->equivalentMaterials)
            {
                appendLog(tr("每块 %L1 × %L2 张素材 · 等效编码 %L3 张 · 分块优化 %4 ms")
                    .arg(plan->materialsPerBlockX).arg(plan->materialsPerBlockY)
                    .arg(qulonglong(plan->equivalentMaterials)).arg(plan->optimizationMs, 0, 'f', 2));
            }
        }
    }
    else if (body.runtime.diagnostic.code == "task_canceled")
    {
        appendLog(tr("任务已取消"));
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

void MainWindow::cancelLibraryTask()
{
    if (editorTask && !taskCancel->isHidden())
    {
        tasks.cancel(editorTask);
        taskCancel->setEnabled(false);
        return;
    }
    if (jobTask && !job.cancelRequested)
    {
        tasks.cancel(jobTask);
        job.cancelRequested = true;
        taskCancel->setEnabled(false);
        setTaskMessage(tr("正在取消任务…"));
    }
}
