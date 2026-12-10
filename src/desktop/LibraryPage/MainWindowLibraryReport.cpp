#include "MainWindow.h"
#include "ui_LibraryWindow.h"

#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QJsonArray>
#include <QListView>
#include <QPainter>
#include <QProgressBar>
#include <QVBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QStackedWidget>
#include <QTableWidget>

#include <algorithm>
#include <array>

namespace
{
struct HueRow
{
    const char *name;
    const char *color;
    int first;
    int bins;
};

// Match the desktop and web reports to the same 24 LAB hue bins.
constexpr std::array hueRows{
    HueRow{QT_TRANSLATE_NOOP("MainWindow", "红色"), "#d96560", 1, 2},
    HueRow{QT_TRANSLATE_NOOP("MainWindow", "橙色"), "#d68b50", 3, 3},
    HueRow{QT_TRANSLATE_NOOP("MainWindow", "黄色"), "#c7ad57", 6, 1},
    HueRow{QT_TRANSLATE_NOOP("MainWindow", "黄绿色"), "#a8b858", 7, 2},
    HueRow{QT_TRANSLATE_NOOP("MainWindow", "绿色"), "#79ad62", 9, 2},
    HueRow{QT_TRANSLATE_NOOP("MainWindow", "青绿色"), "#57aa8e", 11, 2},
    HueRow{QT_TRANSLATE_NOOP("MainWindow", "青色"), "#54a5b4", 13, 3},
    HueRow{QT_TRANSLATE_NOOP("MainWindow", "蓝色"), "#6c9cdb", 16, 3},
    HueRow{QT_TRANSLATE_NOOP("MainWindow", "蓝紫色"), "#858cdb", 19, 1},
    HueRow{QT_TRANSLATE_NOOP("MainWindow", "紫色"), "#a184d2", 20, 1},
    HueRow{QT_TRANSLATE_NOOP("MainWindow", "品红色"), "#c279c2", 21, 2},
    HueRow{QT_TRANSLATE_NOOP("MainWindow", "玫红色"), "#d1729a", 23, 2},
    HueRow{QT_TRANSLATE_NOOP("MainWindow", "中性色"), "#a1a1a1", 0, 0}
};

QTableWidgetItem *valueCell(const QString &text)
{
    auto *item = new QTableWidgetItem(text);
    item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
    return item;
}
}

void MainWindow::renderLibraryReport(const LibraryEntry &entry, const QJsonObject &stats)
{
    auto *reportColors = libraryUi->reportColors;
    auto *reportCoverage = libraryUi->reportCoverage;
    const QLocale locale;
    const auto colors = stats["colors"].toObject();
    const auto hue = colors["hue"].toArray();
    const auto hueLightness = colors["hueLightness"].toArray();
    const auto grayLightness = colors["grayLightness"].toArray();
    const auto total = colors["total"].toInteger();
    const auto valid = hue.size() == 24 && hueLightness.size() == 24 * 8 && grayLightness.size() == 8;
    libraryUi->reportHeading->setText(tr("%1 · 图库报告 · %L2 张素材").arg(entry.name).arg(stats["total"].toInteger()));
    reportCoverage->setRowCount(0);
    reportColors->setRowCount(0);
    if (valid && total > 0)
    {
        const auto check = [](const QJsonArray &array, int index) { return array.at(index).toInteger(); };
        qint64 peak = 1;
        for (int row = 0; row < int(hueRows.size()); ++row)
        {
            const auto &group = hueRows[row];
            const auto name = tr(group.name);
            const auto color = QColor(QLatin1String(group.color));
            reportColors->insertRow(row);
            reportCoverage->insertRow(row);
            auto *swatch = new QTableWidgetItem(name);
            swatch->setForeground(color);
            reportColors->setItem(row, 0, swatch);
            reportCoverage->setVerticalHeaderItem(row, new QTableWidgetItem(name));
            qint64 population = group.bins ? 0 : colors["gray"].toInteger();
            for (int bin = 0; bin < group.bins; ++bin)
            {
                population += check(hue, (group.first + bin) % 24);
            }
            reportColors->setItem(row, 1, valueCell(locale.toString(population)));
            reportColors->setItem(row, 2, valueCell(tr("%1%").arg(locale.toString(100.0 * population / total, 'f', 2))));
            for (int band = 0; band < 8; ++band)
            {
                qint64 count = group.bins ? 0 : check(grayLightness, band);
                for (int bin = 0; bin < group.bins; ++bin)
                {
                    count += check(hueLightness, ((group.first + bin) % 24) * 8 + band);
                }
                peak = std::max(peak, count);
                auto *cell = valueCell(locale.toString(count));
                cell->setData(Qt::UserRole, count);
                reportCoverage->setItem(row, band, cell);
            }
        }
        for (int row = 0; row < reportCoverage->rowCount(); ++row)
        {
            const QColor color(QLatin1String(hueRows[row].color));
            for (int column = 0; column < 8; ++column)
            {
                auto *cell = reportCoverage->item(row, column);
                const auto count = cell->data(Qt::UserRole).toLongLong();
                if (count > 0)
                {
                    QColor fill = color;
                    fill.setAlphaF(0.18 + 0.57 * double(count) / peak);
                    cell->setBackground(fill);
                    if (1000.0 * count < total)
                    {
                        cell->setToolTip(tr("覆盖不足 0.1%"));
                    }
                }
            }
        }
    }

    const auto check = entry.check;
    const auto health = check["health"].toObject();
    if (health.isEmpty())
    {
        libraryUi->reportHealth->setText(total ? tr("运行完整性检查可查看文件和特征状态。") : tr("图库没有可统计的素材。"));
    }
    else
    {
        libraryUi->reportHealth->setText(tr("最近一次检查 · 缺失 %L1 · 不可读 %L2 · 无效特征 %L3 · 未使用 %L4")
            .arg(health["missingFiles"].toInteger()).arg(health["unreadableFiles"].toInteger())
            .arg(health["invalidFeatures"].toInteger()).arg(health["usage"].toObject()["unusedCount"].toInteger()));
    }
    libraryUi->libraryViews->setCurrentWidget(libraryUi->libraryReportPage);
}

void MainWindow::showLibraryCharts()
{
    const auto selected = libraryUi->libraryList->currentIndex().data(Qt::UserRole).toString();
    const auto colors = libraryReports.value(selected)["stats"].toObject()["colors"].toObject();
    const auto bins = colors["ab"].toArray();
    constexpr int axis = mosaicraft::ColorDistribution::axes;
    if (bins.size() != axis * axis)
    {
        return;
    }
    QDialog dialog(libraryWindow);
    dialog.setWindowTitle(tr("LAB 色域与色度分布"));
    auto *layout = new QVBoxLayout(&dialog);
    QPixmap plot(420, 407);
    plot.fill(dialog.palette().color(QPalette::Base));
    QPainter painter(&plot);
    painter.setRenderHint(QPainter::Antialiasing);
    const QRectF area(41, 12, 352, 352);
    painter.setPen(dialog.palette().color(QPalette::Mid));
    painter.drawRect(area);
    painter.drawLine(area.left(), area.center().y(), area.right(), area.center().y());
    painter.drawLine(area.center().x(), area.top(), area.center().x(), area.bottom());
    qint64 peak = 1;
    for (const auto &bin : bins)
    {
        peak = std::max(peak, bin.toInteger());
    }
    painter.setPen(Qt::NoPen);
    for (int b = 0; b < axis; ++b)
    {
        for (int a = 0; a < axis; ++a)
        {
            const auto count = bins[b * axis + a].toInteger();
            if (count > 0)
            {
                const auto hue = (std::atan2(b + 0.5 - axis / 2, a + 0.5 - axis / 2) + 6.283185307) / 6.283185307;
                painter.setBrush(QColor::fromHsvF(std::fmod(hue, 1.0), 0.67, 0.85, 0.82));
                const QPointF center(area.left() + area.width() * (a + 0.5) / axis,
                    area.bottom() - area.height() * (b + 0.5) / axis);
                const double radius = 1 + 11 * std::sqrt(double(count) / peak);
                painter.drawEllipse(center, radius, radius);
            }
        }
    }
    painter.setPen(dialog.palette().color(QPalette::Text));
    painter.drawText(QRectF(0, 0, 37, area.height()), Qt::AlignVCenter | Qt::AlignRight, QStringLiteral("b*"));
    painter.drawText(QRectF(0, area.bottom() + 6, plot.width(), 30), Qt::AlignCenter, QStringLiteral("a*"));
    painter.end();
    auto *image = new QLabel(&dialog);
    image->setPixmap(plot);
    image->setAlignment(Qt::AlignCenter);
    image->setAccessibleName(tr("LAB a*/b* 分布，圆面积随素材数量增加"));
    layout->addWidget(image);
    layout->addWidget(new QLabel(tr("色度分布"), &dialog));
    std::array<qint64, 4> chroma{colors["gray"].toInteger(), 0, 0, 0};
    const auto hueChroma = colors["hueChroma"].toArray();
    for (qsizetype i = 0; i < hueChroma.size(); ++i)
    {
        chroma[1 + i % 3] += hueChroma[i].toInteger();
    }
    const QStringList labels{tr("中性色"), tr("低色度"), tr("中色度"), tr("高色度")};
    const auto total = colors["total"].toInteger();
    auto *form = new QFormLayout;
    for (int i = 0; i < int(chroma.size()); ++i)
    {
        auto *bar = new QProgressBar(&dialog);
        const auto share = total ? 100.0 * chroma[i] / total : 0.0;
        bar->setRange(0, 1000);
        bar->setValue(qRound(10 * share));
        bar->setFormat(tr("%L1 张 · %L2%").arg(chroma[i]).arg(share, 0, 'f', 1));
        form->addRow(labels[i], bar);
    }
    layout->addLayout(form);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog.exec();
}
