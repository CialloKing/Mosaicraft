#include "MainWindow.h"
#include "LibraryColorWidgets.h"
#include "core/ColorDistribution.h"
#include "ui_LibraryWindow.h"

#include <QAbstractButton>
#include <QCoreApplication>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QLocale>
#include <QPainter>
#include <QSlider>
#include <QStyledItemDelegate>
#include <QTableWidget>

#include <algorithm>
#include <array>

namespace
{
enum CoverageCellRoles
{
    RoleCount = Qt::UserRole,
    RoleFillColor = Qt::UserRole + 1,
    RoleSparseOrEmpty = Qt::UserRole + 2
};

class CoverageMatrixDelegate final : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);

        painter->setPen(QColor(QStringLiteral("#2e2e2e")));
        painter->drawLine(option.rect.bottomLeft(), option.rect.bottomRight());

        const QRectF pill = QRectF(option.rect).adjusted(2.0, 2.5, -2.0, -3.5);
        const QVariant fillVar = index.data(RoleFillColor);
        if (fillVar.isValid())
        {
            const QColor fill = fillVar.value<QColor>();
            if (fill.isValid() && fill.alpha() > 0)
            {
                painter->setPen(Qt::NoPen);
                painter->setBrush(fill);
                painter->drawRoundedRect(pill, 4.0, 4.0);
            }
        }

        const bool sparse = index.data(RoleSparseOrEmpty).toBool();
        if (sparse)
        {
            QPen dashPen(QColor(QStringLiteral("#464646")), 1.0, Qt::DashLine);
            dashPen.setDashPattern({3.0, 2.5});
            painter->setPen(dashPen);
            painter->setBrush(Qt::NoBrush);
            painter->drawRoundedRect(pill, 4.0, 4.0);
        }

        QFont f = option.font;
        f.setPointSizeF(qMax(8.5, f.pointSizeF() - 0.5));
        painter->setFont(f);
        painter->setPen(sparse ? QColor(QStringLiteral("#9a9a9a")) : QColor(QStringLiteral("#efefef")));
        painter->drawText(pill, Qt::AlignCenter, index.data(Qt::DisplayRole).toString());
        painter->restore();
    }
};

class MatrixCornerLabelFilter final : public QObject
{
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() == QEvent::Paint)
        {
            if (auto *btn = qobject_cast<QAbstractButton *>(watched))
            {
                QPainter p(btn);
                p.fillRect(btn->rect(), Qt::transparent);
                p.setPen(QColor(QStringLiteral("#383838")));
                p.drawLine(btn->rect().bottomLeft(), btn->rect().bottomRight());
                QFont f = btn->font();
                f.setPixelSize(11);
                p.setFont(f);
                p.setPen(QColor(QStringLiteral("#9a9a9a")));
                p.drawText(btn->rect().adjusted(2, 0, -4, -1), Qt::AlignLeft | Qt::AlignVCenter,
                           QCoreApplication::translate("MainWindow", "色系 \\ L*"));
                return true;
            }
        }
        return QObject::eventFilter(watched, event);
    }
};

void ensureCoverageMatrixStyled(QTableWidget *table)
{
    if (table->property("matrixStyled").toBool())
    {
        return;
    }
    table->setProperty("matrixStyled", true);
    table->setShowGrid(false);
    table->setFocusPolicy(Qt::NoFocus);
    table->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    table->verticalHeader()->setMinimumSectionSize(20);
    table->verticalHeader()->setDefaultSectionSize(24);
    table->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    table->verticalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    table->setItemDelegate(new CoverageMatrixDelegate(table));
    if (auto *corner = table->findChild<QAbstractButton *>())
    {
        corner->setEnabled(false);
        corner->installEventFilter(new MatrixCornerLabelFilter(corner));
    }
}

QTableWidgetItem *valueCell(const QString &text)
{
    auto *item = new QTableWidgetItem(text);
    item->setTextAlignment(Qt::AlignCenter);
    return item;
}

QString reportGapLabel(const QString &key)
{
    if (key == QStringLiteral("dark")) return QCoreApplication::translate("MainWindow", "缺暗部");
    if (key == QStringLiteral("mid")) return QCoreApplication::translate("MainWindow", "缺中间调");
    if (key == QStringLiteral("green-deficient")) return QCoreApplication::translate("MainWindow", "缺绿色");
    if (key == QStringLiteral("red-deficient")) return QCoreApplication::translate("MainWindow", "缺红色");
    if (key == QStringLiteral("blue-deficient")) return QCoreApplication::translate("MainWindow", "缺蓝色");
    if (key == QStringLiteral("yellow-deficient")) return QCoreApplication::translate("MainWindow", "缺黄色");
    return key;
}

void clearGaps(QLayout *layout)
{
    while (auto *item = layout->takeAt(0))
    {
        if (auto *widget = item->widget())
        {
            widget->hide();
            widget->deleteLater();
        }
        delete item;
    }
}
} // namespace

void MainWindow::renderLibraryReport(const LibraryEntry &, const QJsonObject &stats)
{
    auto *reportCoverage = libraryUi->reportCoverage;
    ensureCoverageMatrixStyled(reportCoverage);
    const QLocale locale;
    const auto colors = stats["colors"].toObject();
    const auto hue = colors["hue"].toArray();
    const auto hueLightness = colors["hueLightness"].toArray();
    const auto grayLightness = colors["grayLightness"].toArray();
    const auto hueChroma = colors["hueChroma"].toArray();
    const auto total = colors["total"].toInteger();
    const bool valid = hue.size() == 24 && hueLightness.size() == 24 * 8 && grayLightness.size() == 8;

    libraryUi->reportTotalLabel->setText(tr("%L1 张").arg(stats["total"].toInteger()));

    // Gap pills in report toolbar
    clearGaps(libraryUi->reportGapsLayout);
    for (const auto &v : stats["coverageGaps"].toArray())
    {
        const QString g = reportGapLabel(v.toString());
        if (!g.isEmpty())
        {
            auto *pill = new QLabel(g, libraryUi->reportGapsHost);
            pill->setProperty("gapPill", true);
            libraryUi->reportGapsLayout->addWidget(pill);
        }
    }

    QStringList groupNames;
    for (const auto &g : kLibraryHueGroups)
    {
        groupNames << tr(g.name);
    }
    std::array<qint64, 13> groupCounts{};
    std::array<std::array<qint64, 3>, 12> groupChroma{};

    reportCoverage->setRowCount(0);
    int coveredCells = 0;
    int emptyCells = 0;
    int rareCells = 0;
    if (valid && total > 0)
    {
        const auto at = [](const QJsonArray &array, int index) { return array.at(index).toInteger(); };
        qint64 peak = 1;
        for (int row = 0; row < int(kLibraryHueGroups.size()); ++row)
        {
            const auto &group = kLibraryHueGroups[row];
            const auto name = groupNames[row];
            reportCoverage->insertRow(row);
            auto *vh = new QTableWidgetItem(name);
            vh->setForeground(QColor(QStringLiteral("#d8d8d8")));
            reportCoverage->setVerticalHeaderItem(row, vh);

            qint64 population = group.bins ? 0 : colors["gray"].toInteger();
            for (int bin = 0; bin < group.bins; ++bin)
            {
                const int idx = (group.first + bin) % 24;
                population += at(hue, idx);
                if (row < 12 && hueChroma.size() == 24 * 3)
                {
                    groupChroma[row][0] += at(hueChroma, idx * 3 + 0);
                    groupChroma[row][1] += at(hueChroma, idx * 3 + 1);
                    groupChroma[row][2] += at(hueChroma, idx * 3 + 2);
                }
            }
            groupCounts[row] = population;

            for (int band = 0; band < 8; ++band)
            {
                qint64 count = group.bins ? 0 : at(grayLightness, band);
                for (int bin = 0; bin < group.bins; ++bin)
                {
                    count += at(hueLightness, ((group.first + bin) % 24) * 8 + band);
                }
                if (count > 0)
                {
                    ++coveredCells;
                    if (1000.0 * count < total)
                    {
                        ++rareCells;
                    }
                }
                else
                {
                    ++emptyCells;
                }
                peak = std::max(peak, count);
                auto *cell = valueCell(locale.toString(count));
                cell->setData(RoleCount, count);
                reportCoverage->setItem(row, band, cell);
            }
        }
        for (int row = 0; row < reportCoverage->rowCount(); ++row)
        {
            const QColor color(QLatin1String(kLibraryHueGroups[row].color));
            for (int column = 0; column < 8; ++column)
            {
                auto *cell = reportCoverage->item(row, column);
                const auto count = cell->data(RoleCount).toLongLong();
                const bool sparse = count == 0 || 1000.0 * count < total;
                cell->setData(RoleSparseOrEmpty, sparse);
                if (count > 0)
                {
                    QColor fill = color;
                    fill.setAlphaF(std::min(0.76, 0.18 + 0.58 * double(count) / peak));
                    cell->setData(RoleFillColor, fill);
                    if (1000.0 * count < total)
                    {
                        cell->setToolTip(tr("覆盖不足 0.1%"));
                    }
                }
                else
                {
                    cell->setToolTip(tr("无素材覆盖"));
                }
            }
        }
        const int hdrH = std::max(26, reportCoverage->horizontalHeader()->sizeHint().height());
        const int totalH = hdrH + reportCoverage->rowCount() * 24 + 4;
        reportCoverage->setMinimumHeight(totalH);
        reportCoverage->setMaximumHeight(totalH);
    }

    reportHueBars->setData(groupCounts, total, groupNames);

    // 8-band L* histogram
    std::array<qint64, 8> lCounts{};
    const auto lHist = stats["lHistogram"].toArray();
    if (lHist.size() == 8)
    {
        for (int i = 0; i < 8; ++i)
        {
            lCounts[i] = lHist.at(i).toObject()["count"].toInteger();
        }
    }
    else
    {
        const auto light = colors["lightness"].toArray();
        if (light.size() == 8)
        {
            for (int i = 0; i < 8; ++i)
            {
                lCounts[i] = light.at(i).toInteger();
            }
        }
    }
    reportLHist->setCounts(lCounts);

    if (stats.contains("lab"))
    {
        const auto lab = stats["lab"].toObject();
        const double minL = lab["minL"].toDouble() * 100.0 / 255.0;
        const double maxL = lab["maxL"].toDouble() * 100.0 / 255.0;
        const double avgL = lab["avgL"].toDouble() * 100.0 / 255.0;
        libraryUi->reportLRangeLabel->setText(tr("%1–%2 · 均值 %3")
            .arg(locale.toString(minL, 'f', 1), locale.toString(maxL, 'f', 1), locale.toString(avgL, 'f', 1)));
    }
    else
    {
        libraryUi->reportLRangeLabel->clear();
    }
    libraryUi->reportCoverageSummary->setText(tr("覆盖 %1 / 104 · 空白 %2 · 稀疏 %3")
        .arg(coveredCells).arg(emptyCells).arg(rareCells));

    // LAB a*/b* gamut bins + per-hue chroma breakdown
    const auto abArr = colors["ab"].toArray();
    QVector<qint64> abBins;
    abBins.reserve(abArr.size());
    for (const auto &v : abArr)
    {
        abBins.append(v.toInteger());
    }
    reportLabPlot->setBins(abBins);
    reportChromaBars->setData(groupChroma, colors["gray"].toInteger(), total, groupNames);
}
