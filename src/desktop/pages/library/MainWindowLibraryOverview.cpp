#include "window/MainWindow.h"
#include "app/DesktopTheme.h"
#include "compute/cuda/TemplateFeatureSizes.h"
#include "pages/library/widgets/LibraryColorWidgets.h"
#include "libraries/LibraryLocation.h"
#include "pages/library/stitch/LibraryStitchWidget.h"
#include "LibraryPageData.h"
#include "pages/library/widgets/LibraryCardWidget.h"
#include "ui_LibraryWindow.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonObject>
#include <QLabel>
#include <QLayout>
#include <QLocale>
#include <QSizePolicy>
#include <QString>
#include <QStringList>
#include <QStringLiteral>

#include <algorithm>
#include <numeric>

using library_page::libraryStamp;

namespace
{
bool isCudaTemplateSize(int w, int h)
{
    for (const auto &size : mosaicraft::cuda::templateFeatureSizes)
    {
        if (size.width == w && size.height == h)
        {
            return true;
        }
    }
    return false;
}

QString cropModeDisplay(const QString &mode)
{
    if (mode == QStringLiteral("smart-anime")) return QCoreApplication::translate("MainWindow", "智能裁剪 · 动漫");
    if (mode == QStringLiteral("smart-real")) return QCoreApplication::translate("MainWindow", "智能裁剪 · 真人");
    return QCoreApplication::translate("MainWindow", "中心裁剪");
}

QString cropDeviceDisplay(const QString &device)
{
    if (device == QStringLiteral("cuda")) return QStringLiteral("CUDA");
    if (device == QStringLiteral("vulkan")) return QStringLiteral("Vulkan");
    if (device == QStringLiteral("cuda+vulkan")) return QStringLiteral("CUDA + Vulkan");
    if (device == QStringLiteral("cpu")) return QStringLiteral("CPU");
    return QCoreApplication::translate("MainWindow", "自动");
}

QString gapLabel(const QString &key)
{
    if (key == QStringLiteral("dark")) return QCoreApplication::translate("MainWindow", "缺暗部");
    if (key == QStringLiteral("mid")) return QCoreApplication::translate("MainWindow", "缺中间调");
    if (key == QStringLiteral("green-deficient")) return QCoreApplication::translate("MainWindow", "缺绿色");
    if (key == QStringLiteral("red-deficient")) return QCoreApplication::translate("MainWindow", "缺红色");
    if (key == QStringLiteral("blue-deficient")) return QCoreApplication::translate("MainWindow", "缺蓝色");
    if (key == QStringLiteral("yellow-deficient")) return QCoreApplication::translate("MainWindow", "缺黄色");
    return key;
}

QString localizeHealthMessage(const QString &text)
{
    if (text.startsWith(QStringLiteral("Missing image files: ")))
    {
        return QCoreApplication::translate("MainWindow", "缺失素材文件：%1 个").arg(text.mid(21));
    }
    if (text.startsWith(QStringLiteral("Invalid features for image ")))
    {
        return QCoreApplication::translate("MainWindow", "素材 #%1 的特征无效").arg(text.mid(27));
    }
    if (text == QStringLiteral("Dark images severely underrepresented"))
        return QCoreApplication::translate("MainWindow", "暗部素材明显偏少");
    if (text == QStringLiteral("Mid-tone images underrepresented"))
        return QCoreApplication::translate("MainWindow", "中间调素材偏少");
    if (text == QStringLiteral("Lacking green-toned images"))
        return QCoreApplication::translate("MainWindow", "缺少绿色系素材");
    if (text == QStringLiteral("Lacking red/warm-toned images"))
        return QCoreApplication::translate("MainWindow", "缺少红色/暖色系素材");
    if (text == QStringLiteral("Lacking blue/cool-toned images"))
        return QCoreApplication::translate("MainWindow", "缺少蓝色/冷色系素材");
    if (text == QStringLiteral("Lacking yellow-toned images"))
        return QCoreApplication::translate("MainWindow", "缺少黄色系素材");
    if (text == QStringLiteral(">50% images absent from recorded usage (historical usage may be incomplete)"))
        return QCoreApplication::translate("MainWindow", "超过 50% 素材尚无使用记录");
    if (text == QStringLiteral("Small subset dominates matching"))
        return QCoreApplication::translate("MainWindow", "少量热点素材占据过高匹配比例");
    if (text == QStringLiteral("Restore missing image files or run library purge"))
        return QCoreApplication::translate("MainWindow", "恢复缺失文件或执行「清理缺失记录」");
    if (text == QStringLiteral("Add night / indoor / low-light photos"))
        return QCoreApplication::translate("MainWindow", "补充夜景 / 室内 / 低照度素材");
    if (text == QStringLiteral("Add overcast / shadow / twilight scenes"))
        return QCoreApplication::translate("MainWindow", "补充阴天 / 阴影 / 黄昏等中间调素材");
    if (text == QStringLiteral("Diversify green-red color range"))
        return QCoreApplication::translate("MainWindow", "丰富绿—红轴向的色彩分布");
    if (text == QStringLiteral("Diversify blue-yellow color range"))
        return QCoreApplication::translate("MainWindow", "丰富蓝—黄轴向的色彩分布");
    if (text == QStringLiteral("Use library usage to inspect recorded targets and tile counts"))
        return QCoreApplication::translate("MainWindow", "可在「素材浏览」中查看素材使用次数与分布");
    return text;
}

void clearLayout(QLayout *layout)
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

void MainWindow::renderLibraryOverview(const LibraryEntry &entry, const QJsonObject &stats)
{
    const auto db = libraryDatabaseAt(entry.root, entry.managed);
    const auto summary = librarySummaries.value(entry.id);
    const auto check = entry.check;
    const bool hasCheck = !db.isEmpty() && check["database"].toString() == db;
    const auto health = hasCheck ? check["health"].toObject() : QJsonObject{};
    const QLocale locale;

    // 16:9 Stitch hero canvas
    overviewStitchCanvas->setUnavailable(db.isEmpty());
    if (const auto it = libraryThumbs.constFind(entry.id); it != libraryThumbs.cend() && !db.isEmpty() && it->stamp == libraryStamp(db))
    {
        overviewStitchCanvas->setPixmap(it->pixmap);
    }
    else
    {
        overviewStitchCanvas->setPixmap({});
    }

    // Hero bottom spec bar
    const int w = summary.contains("width") ? summary["width"].toInt() : entry.options.size.width();
    const int h = summary.contains("height") ? summary["height"].toInt() : entry.options.size.height();
    const int d = std::gcd(w, h);
    QString spec = (w > 0 && h > 0) ? QStringLiteral("%1 × %2").arg(w).arg(h) : QStringLiteral("—");
    if (d > 0)
    {
        spec += QStringLiteral(" · %1:%2").arg(w / d).arg(h / d);
    }
    libraryUi->overviewHeroSpec->setText(spec);
    libraryUi->overviewCudaTag->setVisible(isCudaTemplateSize(w, h));
    QString cropDesc = cropModeDisplay(entry.options.cropMode);
    if (entry.options.cropMode != QStringLiteral("center"))
    {
        cropDesc += QStringLiteral(" (%1)").arg(cropDeviceDisplay(entry.options.cropDevice));
    }
    libraryUi->overviewCropTag->setText(cropDesc);
    libraryUi->overviewStartupTag->setText(entry.checkOnStartup ? tr("启动检查") : QString{});

    // KPI 1: 素材规模
    const qint64 total = summary.contains("total") ? summary["total"].toInteger() : stats["total"].toInteger(-1);
    libraryUi->kpiTotalValue->setText(total >= 0 ? tr("%L1 张").arg(total) : QStringLiteral("—"));
    libraryUi->kpiBytesSub->setText(hasCheck && check.contains("bytes")
        ? locale.formattedDataSize(check["bytes"].toInteger()) : QStringLiteral("—"));

    // KPI 2: 色彩覆盖 & Color Glance
    const auto colors = stats["colors"].toObject();
    const auto hue = colors["hue"].toArray();
    const auto hueLightness = colors["hueLightness"].toArray();
    const auto grayLightness = colors["grayLightness"].toArray();
    const bool validColors = hue.size() == 24 && hueLightness.size() == 24 * 8 && grayLightness.size() == 8;

    std::array<qint64, 13> groupCounts{};
    QStringList groupNames;
    for (const auto &g : kLibraryHueGroups)
    {
        groupNames << tr(g.name);
    }
    int coveredCells = 0;
    if (validColors)
    {
        for (int row = 0; row < 13; ++row)
        {
            const auto &group = kLibraryHueGroups[row];
            qint64 pop = group.bins ? 0 : colors["gray"].toInteger();
            for (int b = 0; b < group.bins; ++b)
            {
                pop += hue.at((group.first + b) % 24).toInteger();
            }
            groupCounts[row] = pop;
            for (int band = 0; band < 8; ++band)
            {
                qint64 cell = group.bins ? 0 : grayLightness.at(band).toInteger();
                for (int b = 0; b < group.bins; ++b)
                {
                    cell += hueLightness.at(((group.first + b) % 24) * 8 + band).toInteger();
                }
                if (cell > 0)
                {
                    ++coveredCells;
                }
            }
        }
    }
    overviewHueRibbon->setCounts(groupCounts, groupNames);

    clearLayout(libraryUi->overviewGapBadgesLayout);
    QStringList gapTexts;
    for (const auto &v : stats["coverageGaps"].toArray())
    {
        const QString g = gapLabel(v.toString());
        if (!g.isEmpty())
        {
            gapTexts << g;
            auto *pill = new QLabel(g, libraryUi->overviewGapBadgesHost);
            pill->setProperty("gapPill", true);
            libraryUi->overviewGapBadgesLayout->addWidget(pill);
        }
    }
    if (validColors)
    {
        libraryUi->kpiCoverageValue->setText(QStringLiteral("%1 / 104").arg(coveredCells));
        libraryUi->kpiCoverageSub->setText(gapTexts.isEmpty() ? tr("均衡") : gapTexts.join(QStringLiteral(" · ")));
        DesktopTheme::setTone(libraryUi->kpiCoverageSub, gapTexts.isEmpty() ? "success" : "warning");
    }
    else
    {
        libraryUi->kpiCoverageValue->setText(QStringLiteral("—"));
        libraryUi->kpiCoverageSub->setText(QStringLiteral("—"));
        DesktopTheme::setTone(libraryUi->kpiCoverageSub, QString());
    }

    // Lightness bar (from health if present, else from stats brightness)
    double darkPct = 0, midPct = 0, brightPct = 0;
    bool hasTone = false;
    if (!health.isEmpty() && health.contains("brightness"))
    {
        const auto br = health["brightness"].toObject();
        darkPct = br["darkPct"].toDouble();
        midPct = br["midPct"].toDouble();
        brightPct = br["brightPct"].toDouble();
        hasTone = true;
    }
    else if (!stats.isEmpty() && stats["total"].toInteger() > 0)
    {
        const auto br = stats["brightness"].toObject();
        const double denom = double(stats["total"].toInteger());
        darkPct = 100.0 * br["dark"].toInteger() / denom;
        midPct = 100.0 * br["mid"].toInteger() / denom;
        brightPct = 100.0 * br["bright"].toInteger() / denom;
        hasTone = true;
    }
    overviewToneBar->setFractions(darkPct, midPct, brightPct);
    libraryUi->overviewToneSummary->setText(hasTone
        ? tr("暗 %1% · 中 %2% · 亮 %3%")
            .arg(locale.toString(darkPct, 'f', 1), locale.toString(midPct, 'f', 1), locale.toString(brightPct, 'f', 1))
        : QStringLiteral("—"));
    if (!stats.isEmpty() && stats.contains("lab"))
    {
        const auto lab = stats["lab"].toObject();
        libraryUi->overviewLRangeLabel->setText(QStringLiteral("L* %1–%2")
            .arg(locale.toString(lab["minL"].toDouble() * 100.0 / 255.0, 'f', 1),
                 locale.toString(lab["maxL"].toDouble() * 100.0 / 255.0, 'f', 1)));
    }
    else
    {
        libraryUi->overviewLRangeLabel->clear();
    }

    // KPI 3: 使用率
    if (!health.isEmpty() && health.contains("usage"))
    {
        const auto usage = health["usage"].toObject();
        const auto hotspot = health["hotspot"].toObject();
        libraryUi->kpiUsageValue->setText(QStringLiteral("%1%").arg(locale.toString(usage["usedPct"].toDouble(), 'f', 1)));
        libraryUi->kpiHotspotSub->setText(tr("Top 1% 占 %1%").arg(locale.toString(hotspot["topHotspotTilePct"].toDouble(), 'f', 1)));
    }
    else
    {
        libraryUi->kpiUsageValue->setText(QStringLiteral("—"));
        libraryUi->kpiHotspotSub->setText(tr("未检查"));
    }

    // KPI 4: 完整性 & Health Section
    if (hasCheck)
    {
        const bool ok = check["ok"].toBool();
        const auto time = QDateTime::fromString(check["at"].toString(), Qt::ISODate).toLocalTime();
        libraryUi->kpiHealthValue->setText(ok ? tr("正常") : tr("有异常"));
        DesktopTheme::setTone(libraryUi->kpiHealthValue, ok ? "success" : "warning");
        libraryUi->kpiCheckedAtSub->setText(locale.toString(time, QLocale::ShortFormat));

        const qint64 missing = health["missingFiles"].toInteger();
        const qint64 unreadable = health["unreadableFiles"].toInteger();
        const qint64 corrupt = health["corruptImages"].toInteger();
        const qint64 invalid = health["invalidFeatures"].toInteger();
        const bool hasIssues = (missing + unreadable + corrupt + invalid) > 0;

        libraryUi->overviewPurgeButton->setVisible(missing > 0);
        libraryUi->healthStatusStrip->setVisible(!hasIssues);
        libraryUi->healthIssueGrid->setVisible(hasIssues);
        if (!hasIssues)
        {
            libraryUi->healthStatusStrip->setText(tr("● 0 缺失 · 0 不可读 · 0 损坏 · 0 无效特征"));
            DesktopTheme::setTone(libraryUi->healthStatusStrip, "success");
        }
        else
        {
            const auto setMetric = [&](QLabel *lbl, qint64 val)
            {
                lbl->setText(locale.toString(val));
                DesktopTheme::setTone(lbl, val > 0 ? "danger" : "normal");
            };
            setMetric(libraryUi->healthMissingCount, missing);
            setMetric(libraryUi->healthUnreadableCount, unreadable);
            setMetric(libraryUi->healthCorruptCount, corrupt);
            setMetric(libraryUi->healthInvalidCount, invalid);
        }

        clearLayout(libraryUi->healthWarningsLayout);
        const auto warnings = health["warnings"].toArray();
        const auto recs = health["recommendations"].toArray();
        const int minRowH = qMax(18, libraryUi->healthWarningsContainer->fontMetrics().lineSpacing() + 2);
        for (const auto &w : warnings)
        {
            auto *lbl = new QLabel(QStringLiteral("▲ ") + localizeHealthMessage(w.toString()), libraryUi->healthWarningsContainer);
            lbl->setWordWrap(true);
            lbl->setMinimumHeight(minRowH);
            lbl->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
            lbl->setProperty("tone", "warning");
            libraryUi->healthWarningsLayout->addWidget(lbl);
        }
        for (const auto &r : recs)
        {
            auto *lbl = new QLabel(QStringLiteral("• ") + localizeHealthMessage(r.toString()), libraryUi->healthWarningsContainer);
            lbl->setWordWrap(true);
            lbl->setMinimumHeight(minRowH);
            lbl->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
            lbl->setProperty("tone", "muted");
            libraryUi->healthWarningsLayout->addWidget(lbl);
        }
        libraryUi->healthWarningsContainer->setVisible(!warnings.isEmpty() || !recs.isEmpty());
        libraryUi->healthWarningsContainer->updateGeometry();
        libraryUi->overviewHealthCard->updateGeometry();
        libraryUi->overviewScrollContent->adjustSize();
    }
    else
    {
        libraryUi->kpiHealthValue->setText(tr("未检查"));
        DesktopTheme::setTone(libraryUi->kpiHealthValue, "muted");
        libraryUi->kpiCheckedAtSub->setText(QStringLiteral("—"));
        libraryUi->overviewPurgeButton->setVisible(false);
        libraryUi->healthIssueGrid->setVisible(false);
        libraryUi->healthWarningsContainer->setVisible(false);
        libraryUi->healthStatusStrip->setVisible(true);
        DesktopTheme::setTone(libraryUi->healthStatusStrip, "muted");
        libraryUi->healthStatusStrip->setText(tr("尚未执行完整性检查"));
    }
}
