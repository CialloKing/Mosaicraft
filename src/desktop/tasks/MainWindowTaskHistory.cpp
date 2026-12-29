#include "window/MainWindow.h"
#include "app/DesktopTheme.h"

#include "dialogs/Dialogs.h"
#include "libraries/LibraryLocation.h"
#include "pages/library/LibraryDialog.h"
#include "core/api/ApiJson.h"
#include "core/api/ApiRequestParser.h"
#include "ui_MainWindow.h"

#include <QDateTime>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QSettings>
#include <QTableWidget>
#include <QVBoxLayout>

namespace
{
QString peakText(const QJsonObject &runtime, const char *metric, bool bytes)
{
    const auto summary = runtime.value("resources").toObject().value("summary").toObject();
    const QJsonValue value = summary.value(metric).toObject().value("peak");
    if (!value.isDouble())
    {
        return QStringLiteral("—");
    }
    return bytes ? QLocale().formattedDataSize(qint64(value.toDouble()))
                 : QLocale().toString(value.toDouble(), 'f', 1) + '%';
}

class ResourceChart final : public QWidget
{
public:
    explicit ResourceChart(QWidget *parent)
        : QWidget(parent)
    {
        setMinimumHeight(160);
    }

    void setSeries(QJsonObject runtime, const QStringList &names, double elapsed)
    {
        names_ = names;
        const auto resources = runtime["resources"].toObject();
        samples = resources["samples"].toArray();
        span = qMax(1.0, elapsed * 1000.0);
        if (!samples.isEmpty())
        {
            span = qMax(span, samples.last().toObject()["elapsedMs"].toDouble());
        }
        setVisible(!samples.isEmpty());
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        using mosaicraft::resourceNames;
        static const std::array<QColor, resourceNames.size()> onDark =
        {
            0x55b5ff, 0x45d2a1, 0xf6a255, 0xc59af6, 0xfa7db7
        };
        static const std::array<QColor, resourceNames.size()> onLight =
        {
            0x064f91, 0x005b42, 0x853907, 0x5d2e93, 0x8e164b
        };
        const auto &colors = desktopTheme().scheme().light() ? onLight : onDark;
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const QRectF plot = rect().adjusted(12, 8, -12, -54);
        painter.setPen(palette().color(QPalette::Mid));
        painter.drawRect(plot);
        painter.drawLine(plot.left(), plot.center().y(), plot.right(), plot.center().y());
        painter.setPen(palette().color(QPalette::Text));
        painter.drawText(QRectF(plot.left(), plot.bottom() + 2, plot.width(), 17), Qt::AlignLeft, QStringLiteral("0 s"));
        painter.drawText(QRectF(plot.left(), plot.bottom() + 2, plot.width(), 17), Qt::AlignRight,
                         QLocale().toString(span / 1000.0, 'f', 2) + " s");
        QPointF legend(plot.left(), plot.bottom() + 34);
        for (size_t i = 0; i < resourceNames.size(); ++i)
        {
            double peak = -1;
            for (const auto &row : samples)
            {
                peak = qMax(peak, row.toObject()[resourceNames[i]].toDouble(-1));
            }
            if (peak < 0)
            {
                continue;
            }
            // Each series uses its own scale so bytes and utilization can share the same timeline.
            const auto scale = qMax(1.0, peak);
            painter.setPen(QPen(colors[i], 2));
            std::optional<QPointF> previous;
            for (const auto &row : samples)
            {
                const auto item = row.toObject();
                const auto value = item[resourceNames[i]].toDouble(-1);
                if (value < 0)
                {
                    previous.reset();
                    continue;
                }
                const QPointF point(plot.left() + item["elapsedMs"].toDouble() / span * plot.width(),
                                    plot.bottom() - value / scale * plot.height());
                if (previous)
                {
                    painter.drawLine(*previous, point);
                }
                painter.drawPoint(point);
                previous = point;
            }
            const auto label = names_.at(qsizetype(i));
            const auto width = painter.fontMetrics().horizontalAdvance(label) + 20;
            if (legend.x() + width > plot.right())
            {
                legend = {plot.left(), legend.y() + 16};
            }
            painter.drawText(legend, label);
            legend.rx() += width;
        }
    }

private:
    QJsonArray samples;
    QStringList names_;
    double span = 1;
};
}

DesktopTaskRecord MainWindow::documentTaskRecord(const QString &type, const QString &destination,
                                                nlohmann::json request, bool monitor) const
{
    const auto &document = documents[activeDocument];
    request["target"] = document.target.toStdString();
    request["libraryRoot"] = documentLibraryRoot(document).toStdString();
    request["libraryId"] = document.libraryId.toStdString();
    request["libraryManaged"] = document.libraryManaged;
    request["desktopOptions"] = nlohmann::json::parse(QJsonDocument(captureOptions()).toJson(QJsonDocument::Compact).constData());
    request["manualEdits"] = nlohmann::json::parse(QJsonDocument(document.edits).toJson(QJsonDocument::Compact).constData());
    request["layout"] = document.layout.toStdString();
    request["resourceMonitor"] = monitor;
    if (!destination.isEmpty() && type != "project-preview")
    {
        request["desktopOptions"]["outputPath"] = destination.toStdString();
    }
    DesktopTaskRecord record;
    record.job.type = type.toStdString();
    record.job.inputPath = document.manifest.isEmpty() ? document.target.toStdString() : document.manifest.toStdString();
    record.job.outputPath = type == "project-preview" ? std::string{} : destination.toStdString();
    record.job.requestJson = request.dump();
    record.monitor = monitor;
    return record;
}

DesktopTaskRecord MainWindow::buildTaskRecord(const QString &type, const mosaicraft::BuildRequest &request,
                                             const LibraryEntry &entry)
{
    auto json = mosaicraft::buildRequestToJson(request);
    DesktopTaskRecord record;
    record.job.type = type.toStdString();
    record.job.inputPath = request.inputDir;
    record.job.outputPath = request.outputDir;
    json["libraryId"] = entry.id.toStdString();
    json["libraryName"] = entry.name.toStdString();
    record.job.requestJson = json.dump();
    record.monitor = request.resourceMonitor;
    return record;
}

void MainWindow::showTaskHistory()
{
    nlohmann::json stored;
    if (!tasks.history(stored))
    {
        QMessageBox::warning(this, windowTitle(), tr("无法读取桌面任务历史。"));
        return;
    }
    const auto records = QJsonDocument::fromJson(QByteArray::fromStdString(stored.dump())).array();
    QDialog dialog(this);
    dialog.setObjectName("taskHistoryDialog");
    dialog.setWindowTitle(tr("任务详情与历史"));
    dialog.resize(940, 720);
    auto *layout = new QVBoxLayout(&dialog);
    auto *table = new QTableWidget(int(records.size()), 8, &dialog);
    table->setObjectName("taskHistoryTable");
    table->setHorizontalHeaderLabels({tr("时间"), tr("任务"), tr("状态"), tr("耗时"),
        tr("特征 / 匹配后端"), tr("内存峰值"), tr("CPU 峰值"), tr("GPU 峰值")});
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::ExtendedSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table->verticalHeader()->hide();
    layout->addWidget(table, 2);
    auto *details = new QPlainTextEdit(&dialog);
    details->setAccessibleName(tr("任务详情"));
    details->setReadOnly(true);
    layout->addWidget(details, 3);
    auto *chart = new ResourceChart(&dialog);
    chart->setAccessibleName(tr("资源占用趋势（各曲线按各自峰值缩放）"));
    layout->addWidget(chart);
    auto *hint = new QLabel(tr("按住 Ctrl 或 Shift 选择多项，对比任务和阶段耗时。"), &dialog);
    layout->addWidget(hint);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    auto *restore = buttons->addButton(tr("恢复参数…"), QDialogButtonBox::ActionRole);
    auto *exportJson = buttons->addButton(tr("导出诊断 JSON…"), QDialogButtonBox::ActionRole);
    styleDialogButtons(buttons);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    const QStringList resourceLabels{tr("CPU 占用"), tr("进程内存"), tr("GPU 占用"), tr("设备显存"), tr("进程显存")};
    const QHash<QString, QString> names{{"mosaic-preview", tr("匹配预览")}, {"mosaic-export", tr("导出作品")},
        {"project-preview", tr("便携工程预览")}, {"project-render", tr("便携工程导出")},
        {"build-library", tr("新建图库")}, {"create-managed-library", tr("新建托管图库")},
        {"append-library", tr("追加素材")}, {"maintain-library", tr("同步图库")},
        {"normalize-library", tr("批量图片归一化")}};
    const QHash<QString, QString> states{{"succeeded", tr("已完成")}, {"failed", tr("失败")}, {"canceled", tr("已取消")}};
    const auto seconds = [this](double value)
    {
        return tr("%L1 秒").arg(value, 0, 'f', 3);
    };
    for (int row = 0; row < records.size(); ++row)
    {
        const auto record = records[row].toObject();
        const auto runtime = record["runtime"].toObject();
        QStringList backends;
        for (const auto *key : {"featureBackend", "scoreBackend"})
        {
            const auto value = runtime[key].toString();
            backends << (value.isEmpty() || value == "none" ? QStringLiteral("—") : value);
        }
        const QStringList columns{
            QLocale().toString(QDateTime::fromSecsSinceEpoch(record["finishedAt"].toInteger()).toLocalTime(), QLocale::ShortFormat),
            names.value(record["type"].toString()), states.value(record["state"].toString()),
            seconds(record["elapsedSeconds"].toDouble()), backends.join(" / "), peakText(runtime, "rssBytes", true),
            peakText(runtime, "cpuPct", false), peakText(runtime, "gpuPct", false)};
        for (int col = 0; col < columns.size(); ++col)
        {
            auto *item = new QTableWidgetItem(columns[col]);
            item->setToolTip(record["inputPath"].toString());
            table->setItem(row, col, item);
        }
    }
    const auto selected = [&]
    {
        QJsonArray result;
        for (const auto &index : table->selectionModel()->selectedRows())
        {
            result.append(records[index.row()]);
        }
        return result;
    };
    const auto refresh = [&]
    {
        const auto rows = selected();
        restore->setEnabled(rows.size() == 1);
        exportJson->setEnabled(!rows.isEmpty());
        QStringList lines;
        for (const auto &value : rows)
        {
            const auto record = value.toObject();
            const auto runtime = record["runtime"].toObject();
            lines << names.value(record["type"].toString()) + " · " + seconds(record["elapsedSeconds"].toDouble());
            for (const auto *key : {"inputPath", "outputPath", "message"})
            {
                const auto text = record[key].toString();
                if (!text.isEmpty())
                {
                    lines << text;
                }
            }
            for (const auto &stage : record["stages"].toArray())
            {
                const auto info = stage.toObject();
                lines << progressStageLabel(info["stage"].toString()) + "  " + seconds(info["seconds"].toDouble());
            }
            const auto quality = runtime["quality"].toObject();
            if (!quality.isEmpty())
            {
                lines << tr("匹配误差 · 平均 %L1 · 中位数 %L2 · P90 %L3 · P99 %L4")
                    .arg(quality["mean"].toDouble(), 0, 'f', 5).arg(quality["median"].toDouble(), 0, 'f', 5)
                    .arg(quality["p90"].toDouble(), 0, 'f', 5).arg(quality["p99"].toDouble(), 0, 'f', 5);
            }
            for (const auto *key : {"device", "fallbackReason"})
            {
                const auto text = runtime[key].toString();
                if (!text.isEmpty())
                {
                    lines << text;
                }
            }
            if (rows.size() == 1)
            {
                for (size_t i = 0; i < mosaicraft::resourceNames.size(); ++i)
                {
                    lines << tr("%1峰值 %2").arg(resourceLabels.at(qsizetype(i)),
                        peakText(runtime, mosaicraft::resourceNames[i], i != 0 && i != 2));
                }
                const auto metrics = runtime["metrics"].toObject();
                for (auto it = metrics.begin(); it != metrics.end(); ++it)
                {
                    lines << it.key() + "  " + QLocale().toString(it.value().toDouble(), 'g', 6);
                }
            }
            lines << QString{};
        }
        const auto record = rows.size() == 1 ? rows[0].toObject() : QJsonObject{};
        chart->setSeries(record["runtime"].toObject(), resourceLabels, record["elapsedSeconds"].toDouble());
        details->setPlainText(lines.join('\n'));
    };
    connect(table, &QTableWidget::itemSelectionChanged, &dialog, refresh);
    connect(exportJson, &QPushButton::clicked, &dialog, [&]
    {
        const auto path = QFileDialog::getSaveFileName(&dialog, tr("导出诊断 JSON"), "mosaicraft-diagnostics.json",
                                                       tr("JSON 文件 (*.json)"));
        if (path.isEmpty())
        {
            return;
        }
        QSaveFile file(path);
        const auto data = QJsonDocument(QJsonObject{{"schemaVersion", 1}, {"tasks", selected()}}).toJson();
        if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit())
        {
            QMessageBox::warning(&dialog, dialog.windowTitle(), file.errorString());
        }
    });
    QJsonObject restoreRecord;
    connect(restore, &QPushButton::clicked, &dialog, [&]
    {
        restoreRecord = selected().at(0).toObject();
        dialog.accept();
    });
    if (!records.isEmpty())
    {
        table->selectRow(0);
    }
    refresh();
    if (dialog.exec() == QDialog::Accepted && !restoreRecord.isEmpty())
    {
        restoreTaskParameters(restoreRecord);
    }
}

void MainWindow::restoreTaskParameters(const QJsonObject &record)
{
    const auto request = record["request"].toObject();
    const auto type = record["type"].toString();
    if (!request.contains("desktopOptions"))
    {
        restoreLibraryTask(type, request);
        return;
    }
    const auto target = request["target"].toString();
    const auto manifest = request["projectPath"].toString();
    const auto input = manifest.isEmpty() ? target : manifest;
    if (!QFileInfo(input).isFile())
    {
        QMessageBox::warning(this, windowTitle(), tr("任务输入文件已不可用。\n%1").arg(input));
        return;
    }
    if (request.contains("threads"))
    {
        settings.setValue("preferences/threads", qBound(0, request["threads"].toInt(), 256));
    }
    if (request.contains("backend"))
    {
        settings.setValue("preferences/backend", request["backend"].toString());
        settings.setValue("preferences/device", request["device"].toString("auto"));
    }
    if (!manifest.isEmpty())
    {
        // Open with the normal path checks, but leave rendering to the user.
        if (!openBoundPath(manifest, nullptr, false))
        {
            return;
        }
    }
    else
    {
        Document document;
        document.target = target;
        document.library = request["dbPath"].toString();
        document.libraryRoot = request["libraryRoot"].toString();
        document.libraryId = request["libraryId"].toString();
        document.libraryManaged = request["libraryManaged"].toBool();
        document.edits = request["manualEdits"].toArray();
        document.layout = request["layout"].toString();
        addDocument(std::move(document));
    }
    auto &document = documents[activeDocument];
    auto options = request["desktopOptions"].toObject();
    if (!manifest.isEmpty())
    {
        options["seedEdit"] = document.options.value("seedEdit");
    }
    document.options = options;
    // Older recordings kept AVIF fields only on the submitted request.
    if (!document.options.contains("avif") && request["format"] == "avif")
    {
        QJsonObject avif;
        for (auto it = request.begin(); it != request.end(); ++it)
        {
            if (it.key().startsWith("avif"))
            {
                avif.insert(it.key(), it.value());
            }
        }
        document.options.insert("avif", avif);
    }
    document.dirty = true;
    showDocument(activeDocument);
    if (type.endsWith("export") || type == "project-render")
    {
        switchWorkspace(Workspace::Export);
    }
}

void MainWindow::restoreLibraryTask(const QString &type, const QJsonObject &request)
{
    auto parameters = request;
    const auto id = parameters.take("libraryId").toString();
    const auto name = parameters.take("libraryName").toString();
    mosaicraft::BuildRequest build;
    std::string error;
    if (!mosaicraft::parseBuildRequestJson(QJsonDocument(parameters).toJson(QJsonDocument::Compact).toStdString(), build, error))
    {
        QMessageBox::warning(this, windowTitle(), QString::fromStdString(error));
        return;
    }
    if (type == "append-library" || type == "maintain-library")
    {
        const auto *entry = libraries.find(id);
        if (!entry || !sameLibraryPath(entry->root, QString::fromStdString(build.outputDir)))
        {
            QMessageBox::warning(this, windowTitle(), tr("历史任务的图库已不可用。"));
            return;
        }
        showLibraryWindow();
        refreshLibraryPage(id);
    }
    showLibraryWindow();
    restoreLibraryParameters(type, std::move(build), id, name);
}
