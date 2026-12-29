#include "window/MainWindow.h"

#include "dialogs/Dialogs.h"
#include "core/library/InspectService.h"
#include "core/library/LibraryVisuals.h"
#include "core/mosaic/MosaicPlanning.h"
#include "ui_MainWindow.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QLabel>
#include <QLocale>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QVBoxLayout>

namespace
{
using namespace mosaicraft;

QString sizeRange(const ByteRange &range)
{
    const QLocale locale;
    const auto low = locale.formattedDataSize(qint64(qMin(range.low, uint64_t(INT64_MAX))));
    const auto high = locale.formattedDataSize(qint64(qMin(range.high, uint64_t(INT64_MAX))));
    return low == high ? low : QStringLiteral("%1 – %2").arg(low, high);
}
}

void MainWindow::showToolReport(const QString &title, const QString &report)
{
    QDialog dialog(this);
    dialog.setWindowTitle(title);
    dialog.resize(680, 460);
    auto *layout = new QVBoxLayout(&dialog);
    auto *text = new QPlainTextEdit(report, &dialog);
    text->setAccessibleName(title);
    text->setReadOnly(true);
    layout->addWidget(text);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    styleDialogButtons(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog.exec();
}

void MainWindow::showOutputPlan()
{
    if (busy() || activeDocument < 0)
    {
        return;
    }
    auto &document = documents[activeDocument];
    if (!ensureDocumentLibrary(document))
    {
        return;
    }
    const auto request = buildMosaicRequest(document, outputDestination());
    const bool sample = previewCurrent() && request.config.outputMode != mosaicraft::OutputMode::Html;
    const bool zip = htmlZipLevel().has_value();
    runToolTask(false, tr("正在计算输出规划…"), [this, request, sample, zip](auto &session, auto &runtime)
    {
        MosaicPlan plan;
        auto status = planMosaic(request, plan, sample ? &session.selection() : nullptr, &runtime);
        if (!status.ok)
        {
            return DesktopToolResult{std::move(status), {}};
        }
        const auto &output = plan.output;
        QStringList lines{
            tr("原图 %L1 × %L2 px").arg(plan.sourceWidth).arg(plan.sourceHeight),
            tr("目标图 %L1 × %L2 px · 网格 %L3 × %L4").arg(plan.target.width).arg(plan.target.height)
                .arg(plan.target.columns).arg(plan.target.rows),
            tr("成品 %L1 × %L2 px · 子图 %L3 × %L4 px").arg(output.width).arg(output.height)
                .arg(output.tileWidth).arg(output.tileHeight),
            tr("实际输出 %1 · 写出模式 %2").arg(zip ? QStringLiteral("ZIP64") : QString::fromStdString(output.format),
                                                QString::fromStdString(plan.writeMode)),
            QDir::toNativeSeparators(QString::fromStdString(output.path)),
            tr("RGB 8 位未压缩像素 %1").arg(sizeRange({plan.rawBytes, plan.rawBytes})),
            tr("匹配内存估算 %1").arg(sizeRange(plan.matchingRam)),
            tr("写出内存估算 %1").arg(sizeRange(plan.writingRam)),
            zip ? tr("打包前 HTML 工程体积估算 %1").arg(sizeRange(plan.fileBytes))
                : tr("输出文件体积估算 %1 · 约 %L2 个文件")
                    .arg(plan.fileBytes.high ? sizeRange(plan.fileBytes) : tr("需抽样")).arg(plan.files)
        };
        if (plan.avif)
        {
            const auto &avif = *plan.avif;
            const QHash<QString, QString> policies{{"single", tr("单图")}, {"large", tr("普通大块 Grid")},
                {"manual", tr("手动 Grid")}, {"material", tr("素材 Grid")}};
            lines.append(tr("AVIF %1 · %L2 × %L3 块 · 每块 %L4 × %L5 px · YUV %6 · %L7 个编码工作线程组")
                .arg(policies.value(QString::fromLatin1(avif.policyUsed))).arg(avif.columns).arg(avif.rows)
                .arg(avif.tile.width).arg(avif.tile.height).arg(avif.chroma).arg(avif.workers));
            if (avif.materialAligned)
            {
                lines.append(tr("每块包含 %L1 × %L2 张素材").arg(avif.materialsPerBlockX).arg(avif.materialsPerBlockY));
            }
            const QHash<QString, QString> reasons{{"position_dependent_pixels", tr("启用了按位置处理的像素效果。")},
                {"material_grid_limits", tr("素材分块超出 AVIF Grid 几何、色度或内存限制。")}};
            if (const auto reason = reasons.value(QString::fromLatin1(avif.fallbackReason)); !reason.isEmpty())
            {
                lines.append(reason);
            }
            if (avif.grid)
            {
                lines.append(tr("素材编码复用 %1 · 码流去重 %2")
                    .arg(avif.materialReuseEnabled ? tr("开启") : tr("关闭"),
                         avif.payloadDedupEnabled ? tr("开启") : tr("关闭")));
                lines.append(tr("查看器可能限制 Grid 解码尺寸或总像素数。"));
            }
            if (!sample && request.config.avif.gridPolicy == mosaicraft::AvifGridPolicy::Auto)
            {
                lines.append(tr("自动策略将在导出时根据实际素材重复情况确定。"));
            }
        }
        if (plan.matchingVram)
        {
            lines.append(tr("匹配显存估算 %1").arg(sizeRange(*plan.matchingVram)));
        }
        if (output.formatChanged)
        {
            lines.append(tr("编码器已将 %1 改为 %2。").arg(QString::fromStdString(output.requestedFormat),
                                                          QString::fromStdString(output.format)));
        }
        if (output.scaled)
        {
            lines.append(tr("编码器限制调整了成品尺寸。"));
        }
        if (sample)
        {
            FileSizeSample measured;
            const auto measuredStatus = sampleMosaicSize(request, session.selection(), measured, &runtime);
            if (measuredStatus.ok)
            {
                lines.append(tr("当前预览采样估算 %1 · %L2 块区域 · %L3 像素")
                    .arg(sizeRange(measured.bytes)).arg(measured.regions).arg(measured.pixels));
            }
            else
            {
                runtime.checkCanceled();
                lines.append(tr("无法从当前预览采样。%1").arg(QString::fromStdString(measuredStatus.message)));
            }
        }
        return DesktopToolResult{std::move(status), {{"text", lines.join('\n')}}};
    }, [this](const DesktopToolResult &result)
    {
        showToolReport(tr("输出规划"), result.data["text"].toString());
    });
}

void MainWindow::inspectTarget()
{
    if (busy() || activeDocument < 0)
    {
        return;
    }
    auto &document = documents[activeDocument];
    if (!ensureDocumentLibrary(document))
    {
        return;
    }
    const auto request = buildMosaicRequest(document, outputDestination(), true);
    runToolTask(false, tr("正在分析目标及图库覆盖…"), [this, request](auto &, auto &runtime)
    {
        const auto inspected = InspectService().inspect({request.inputPath, request.dbPath});
        if (!inspected.status.ok)
        {
            return DesktopToolResult{inspected.status, {}};
        }
        MosaicCoverage coverage;
        const auto status = measureMosaicCoverage(request, coverage, &runtime);
        if (!status.ok)
        {
            return DesktopToolResult{status, {}};
        }
        const QLocale locale;
        const auto colors = [](const ColorDistribution &values)
        {
            return values.total ? 100.0 * values.gray / values.total : 0;
        };
        const QStringList lines{
            tr("目标图 %L1 × %L2 px").arg(inspected.width).arg(inspected.height),
            tr("平均 LAB %1 / %2 / %3").arg(locale.toString(inspected.avgL, 'f', 2),
                locale.toString(inspected.avgA, 'f', 2), locale.toString(inspected.avgB, 'f', 2)),
            tr("边缘密度 %1% · LBP 熵 %2").arg(locale.toString(100 * inspected.edgeDensity, 'f', 2),
                                                locale.toString(inspected.lbpEntropy, 'f', 3)),
            tr("图库共 %L1 张 · 暗部 %L2 · 中间调 %L3 · 亮部 %L4")
                .arg(inspected.databaseTotal).arg(inspected.libraryDark).arg(inspected.libraryMid).arg(inspected.libraryBright),
            tr("中性色占比 · 目标 %L1% · 图库 %L2%").arg(colors(coverage.target), 0, 'f', 1)
                .arg(colors(coverage.library), 0, 'f', 1),
            tr("网格 %L1 × %L2 · 无候选 %L3 格 · 候选偏少 %L4 格（阈值 %L5）").arg(coverage.columns)
                .arg(coverage.rows).arg(coverage.noCandidates).arg(coverage.fewCandidates).arg(coverage.threshold)
        };
        return DesktopToolResult{status, {{"text", lines.join('\n')}}};
    }, [this](const DesktopToolResult &result)
    {
        showToolReport(tr("目标及图库覆盖"), result.data["text"].toString());
    });
}

void MainWindow::managePortableProject()
{
    if (busy())
    {
        return;
    }
    auto path = activeDocument >= 0 ? documents[activeDocument].manifest : QString{};
    if (path.isEmpty())
    {
        path = QFileDialog::getOpenFileName(this, tr("选择便携工程"), {}, tr("便携工程 (index.html project.json)"));
    }
    if (path.isEmpty())
    {
        return;
    }

    QDialog dialog(this);
    dialog.setWindowTitle(tr("便携工程工具"));
    auto *layout = new QVBoxLayout(&dialog);
    auto *source = new QLabel(QDir::toNativeSeparators(path), &dialog);
    source->setTextFormat(Qt::PlainText);
    source->setWordWrap(true);
    layout->addWidget(source);
    auto *deep = new QCheckBox(tr("解码并检查资源像素"), &dialog);
    layout->addWidget(deep);
    auto *zipOptions = new QFormLayout;
    auto *compression = new QComboBox(&dialog);
    setupZipCompression(compression);
    zipOptions->addRow(tr("ZIP 压缩等级"), compression);
    layout->addLayout(zipOptions);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    auto *info = buttons->addButton(tr("工程信息"), QDialogButtonBox::ActionRole);
    auto *check = buttons->addButton(tr("完整性检查"), QDialogButtonBox::ActionRole);
    auto *pack = buttons->addButton(tr("打包 ZIP64…"), QDialogButtonBox::ActionRole);
    styleDialogButtons(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(info, &QPushButton::clicked, &dialog, [&]
    {
        dialog.accept();
        runToolTask(false, tr("正在读取工程信息…"), [path](auto &, auto &runtime)
        {
            runtime.stage("reading_project");
            const auto info = ProjectService().info(path.toStdString());
            return DesktopToolResult{ServiceResult::success(), {{"text", QString::fromStdString(info.dump(2))}}};
        }, [this](const DesktopToolResult &result)
        {
            showToolReport(tr("工程信息"), result.data["text"].toString());
        });
    });
    connect(check, &QPushButton::clicked, &dialog, [&]
    {
        ProjectRequest request;
        request.projectPath = path.toStdString();
        request.deep = deep->isChecked();
        dialog.accept();
        runToolTask(false, tr("正在校验工程资源…"), [request](auto &, auto &runtime)
        {
            return DesktopToolResult{ProjectService().check(request, runtime), {}};
        }, [this](const DesktopToolResult &)
        {
            showToolReport(tr("工程完整性检查"), tr("工程完整性检查通过。"));
        });
    });
    connect(pack, &QPushButton::clicked, &dialog, [&]
    {
        auto destination = QFileDialog::getSaveFileName(&dialog, tr("打包 ZIP64 工程"),
            QFileInfo(path).absolutePath() + ".zip", tr("ZIP 工程 (*.zip)"));
        if (destination.isEmpty())
        {
            return;
        }
        if (!destination.endsWith(".zip", Qt::CaseInsensitive))
        {
            destination += ".zip";
        }
        ProjectRequest request;
        request.projectPath = path.toStdString();
        request.outputPath = destination.toStdString();
        request.deep = deep->isChecked();
        request.zipCompressionLevel = compression->currentData().toInt();
        dialog.accept();
        runToolTask(false, tr("正在打包工程…"), [request](auto &, auto &runtime)
        {
            return DesktopToolResult{ProjectService().pack(request, runtime), {}};
        }, [this, destination](const DesktopToolResult &)
        {
            showToolReport(tr("工程已打包"), QDir::toNativeSeparators(destination));
        });
    });
    layout->addWidget(buttons);
    dialog.exec();
}
