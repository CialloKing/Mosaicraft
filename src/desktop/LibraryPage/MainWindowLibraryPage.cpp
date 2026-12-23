#include "MainWindow.h"
#include "DesktopTheme.h"
#include "LibraryCardWidget.h"
#include "LibraryColorWidgets.h"
#include "LibraryDialog.h"
#include "LibraryIcons.h"
#include "LibraryLocation.h"
#include "LibraryMaterialsWidget.h"
#include "LibrarySettingsWidget.h"
#include "LibraryStitchWidget.h"
#include "LibraryWindowDialog.h"
#include "compute/TemplateFeatureSizes.h"
#include "core/ApiJson.h"
#include "core/DatabaseService.h"
#include "core/LibraryStitch.h"
#include "core/ManagedLibrary.h"
#include "core/OutputPublication.h"
#include "ui_LibraryWindow.h"
#include "ui_MainWindow.h"

#include <QCheckBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSlider>
#include <QTabBar>
#include <QTableWidget>
#include <QTimer>
#include <QToolButton>
#include <QUrl>

#include <algorithm>
#include <numeric>

namespace
{
QJsonObject libraryStamp(const QString &database)
{
    const QFileInfo info(database), wal(database + "-wal");
    return {{"path", database}, {"size", info.size()}, {"mtime", info.lastModified().toMSecsSinceEpoch()},
            {"walSize", wal.size()}, {"walTime", wal.lastModified().toMSecsSinceEpoch()}};
}

QString displayPath(const QString &path)
{
    return QDir::toNativeSeparators(path);
}

QString withSourceWarnings(QString notice, const mosaicraft::RuntimeSnapshot &runtime)
{
    const auto &warnings = runtime.warnings;
    if (const auto skipped = warnings.find("source_skipped"); skipped != warnings.end())
    {
        notice += QCoreApplication::translate("MainWindow", "已跳过 %L1 张图片，详情见日志。").arg(skipped->second.count);
    }
    if (warnings.count("library_sync_incomplete"))
    {
        notice += QCoreApplication::translate("MainWindow", "来源有变动或未全部处理，请再次同步。");
    }
    else if (warnings.count("source_scan_skipped"))
    {
        notice += QCoreApplication::translate("MainWindow", "部分来源无法访问，详情见日志。");
    }
    return notice;
}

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

void MainWindow::setupLibraryWindow()
{
    libraryWindow = new LibraryWindowDialog(this);
    libraryUi = std::make_unique<Ui::LibraryWindow>();
    libraryUi->setupUi(libraryWindow);
    desktopTheme().bindStyle(libraryWindow, QStringLiteral(":/styles/LibraryWindow.qss"));

    // Custom dark Windows title bar: title only (no icon) + close button only.
    libraryUi->libraryTitleLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
    libraryUi->libraryCaptionClose->setText(QChar(0xe8bb));
    connect(libraryUi->libraryCaptionClose, &QToolButton::clicked, libraryWindow, &QWidget::close);
    libraryWindow->installTitleBar(libraryUi->libraryTitleBar, libraryUi->libraryCaptionClose);
    libraryWindow->setCloseGuard([this] { return confirmLibrarySettingsLeave(); });

    // Left sidebar collapse/expand controls (owned inside left sidebar area).
    libraryUi->collapseSidebarButton->setIcon(library_icons::collapseSidebar());
    libraryUi->collapseSidebarButton->setIconSize(QSize(16, 16));
    libraryUi->expandSidebarButton->setIcon(library_icons::expandSidebar());
    libraryUi->expandSidebarButton->setIconSize(QSize(16, 16));
    connect(libraryUi->collapseSidebarButton, &QToolButton::clicked, this, [this] { setLibrarySidebarCollapsed(true); });
    connect(libraryUi->expandSidebarButton, &QToolButton::clicked, this, [this] { setLibrarySidebarCollapsed(false); });
    libraryUi->libraryCardsLayout->addStretch(1);
    libraryUi->miniRailLayout->addStretch(1);

    // New / Import buttons
    connect(libraryUi->libraryNewButton, &QPushButton::clicked, this, &MainWindow::createLibrary);
    connect(libraryUi->libraryImportButton, &QPushButton::clicked, this, &MainWindow::importLibrary);
    connect(libraryUi->emptyNewButton, &QPushButton::clicked, this, &MainWindow::createLibrary);
    connect(libraryUi->emptyImportButton, &QPushButton::clicked, this, &MainWindow::importLibrary);

    // Contextual right header
    libraryUi->detailDefaultBadge->setAttribute(Qt::WA_TransparentForMouseEvents);
    libraryUi->detailDefaultBadge->setIcon(library_icons::pinBadge());
    libraryUi->detailDefaultBadge->setIconSize(QSize(12, 12));
    libraryUi->detailOpenDirButton->setIcon(library_icons::folder());
    libraryUi->detailOpenDirButton->setIconSize(QSize(16, 16));
    connect(libraryUi->detailOpenDirButton, &QToolButton::clicked, this, [this]
    {
        openLibraryDirectoryById(selectedLibraryId);
    });
    connect(libraryUi->detailPrimaryAction, &QPushButton::clicked, this, [this]
    {
        if (const auto *entry = libraries.find(selectedLibraryId))
        {
            if (entry->managed) syncLibrary();
            else appendLibrary();
        }
    });

    // 5 Workspace Tabs
    libraryUi->libraryTabBar->addTab(tr("概览"));
    libraryUi->libraryTabBar->addTab(tr("素材浏览"));
    libraryUi->libraryTabBar->addTab(tr("色彩分析"));
    libraryUi->libraryTabBar->addTab(tr("拼接预览"));
    libraryUi->libraryTabBar->addTab(tr("图库设置"));
    connect(libraryUi->libraryTabBar, &QTabBar::currentChanged, this, &MainWindow::setLibraryTab);

    // Tab 0: Overview visual widgets
    overviewStitchCanvas = new StitchThumbCanvas(libraryUi->overviewStitchHost);
    overviewStitchCanvas->setObjectName(QStringLiteral("overviewStitchCanvas"));
    overviewStitchCanvas->setMinimumHeight(196);
    overviewStitchCanvas->setInteractive(true);
    overviewStitchCanvas->setToolTip(tr("点击查看拼接预览"));
    libraryUi->overviewStitchHostLayout->addWidget(overviewStitchCanvas);
    connect(overviewStitchCanvas, &StitchThumbCanvas::clicked, this, &MainWindow::showLibraryStitch);

    overviewHueRibbon = new HueRibbonWidget(libraryUi->overviewHueRibbonHost);
    libraryUi->overviewHueRibbonLayout->addWidget(overviewHueRibbon);
    connect(overviewHueRibbon, &HueRibbonWidget::clicked, this, &MainWindow::showLibraryReport);
    connect(libraryUi->overviewGotoReportButton, &QPushButton::clicked, this, &MainWindow::showLibraryReport);

    overviewToneBar = new ToneBarWidget(libraryUi->overviewToneBarHost);
    libraryUi->overviewToneBarLayout->addWidget(overviewToneBar);
    libraryUi->healthWarningsLayout->setSizeConstraint(QLayout::SetMinimumSize);
    libraryUi->overviewHealthLayout->setSizeConstraint(QLayout::SetMinimumSize);

    auto *checkMenu = new QMenu(libraryUi->checkSplitFrame);
    auto *basicCheckAction = checkMenu->addAction(tr("普通检查"));
    auto *deepCheckAction = checkMenu->addAction(tr("深度检查（像素摘要）"));
    connect(libraryUi->checkSplitButton, &QPushButton::clicked, this, [this] { checkSelectedLibrary(false); });
    connect(libraryUi->checkDropButton, &QToolButton::clicked, this, [this, checkMenu]
    {
        const QPoint below = libraryUi->checkSplitFrame->mapToGlobal(QPoint(libraryUi->checkSplitFrame->width(),
                                                                            libraryUi->checkSplitFrame->height() + 2));
        const QSize hint = checkMenu->sizeHint();
        checkMenu->popup(QPoint(below.x() - hint.width(), below.y()));
    });
    connect(basicCheckAction, &QAction::triggered, this, [this] { checkSelectedLibrary(false); });
    connect(deepCheckAction, &QAction::triggered, this, [this] { checkSelectedLibrary(true); });
    connect(libraryUi->overviewPurgeButton, &QPushButton::clicked, this, &MainWindow::purgeLibraryRecords);

    // Tab 1: Materials browser
    libraryMaterialsWidget = new LibraryMaterialsWidget(tasks, libraryUi->tabMaterials);
    libraryUi->tabMaterialsLayout->addWidget(libraryMaterialsWidget);
    connect(libraryMaterialsWidget, &LibraryMaterialsWidget::exportUsageRequested, this, &MainWindow::exportLibraryUsage);
    connect(libraryMaterialsWidget, &LibraryMaterialsWidget::purgeRequested, this, &MainWindow::purgeLibraryRecords);
    connect(libraryMaterialsWidget, &LibraryMaterialsWidget::feedbackMessage, libraryUi->libraryFeedback, &QLabel::setText);

    // Tab 2: Color analysis charts
    reportHueBars = new HueBarListWidget(libraryUi->reportHueBarsHost);
    libraryUi->reportHueBarsLayout->addWidget(reportHueBars);
    reportLHist = new LightnessHistWidget(libraryUi->reportLHistHost);
    libraryUi->reportLHistLayout->addWidget(reportLHist);
    reportLabPlot = new LabGamutPlotWidget(libraryUi->reportLabPlotHost);
    libraryUi->reportLabPlotLayout->addWidget(reportLabPlot, 0, Qt::AlignHCenter);
    reportChromaBars = new ChromaBreakdownWidget(libraryUi->reportChromaBarsHost);
    libraryUi->reportChromaBarsLayout->addWidget(reportChromaBars);
    libraryUi->reportCoverage->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);

    connect(libraryUi->reportBasicSubButton, &QToolButton::clicked, this, [this]
    {
        libraryUi->reportSubStack->setCurrentIndex(0);
    });
    connect(libraryUi->reportGamutSubButton, &QToolButton::clicked, this, [this]
    {
        libraryUi->reportSubStack->setCurrentIndex(1);
    });
    connect(libraryUi->reportLabLightnessSlider, &QSlider::valueChanged, this, [this](int value)
    {
        libraryUi->reportLabLightnessValue->setText(QString::number(value));
        reportLabPlot->setSliceLightness(value);
    });
    connect(libraryUi->reportFullCoordsCheck, &QCheckBox::toggled, reportLabPlot, &LabGamutPlotWidget::setFullCoords);

    reportChromaDelay = new QTimer(libraryWindow);
    reportChromaDelay->setSingleShot(true);
    reportChromaDelay->setInterval(180);
    connect(reportChromaDelay, &QTimer::timeout, this, [this] { requestLibraryReport(false); });
    connect(libraryUi->reportNeutralChromaSlider, &QSlider::valueChanged, this, [this](int value)
    {
        libraryUi->reportNeutralChromaValue->setText(QString::number(value));
        reportChromaDelay->start();
    });

    // Tab 3: Stitch preview
    libraryStitchWidget = new LibraryStitchWidget(tasks, libraryUi->tabStitch);
    libraryUi->tabStitchLayout->addWidget(libraryStitchWidget);

    // Tab 4: Inline Settings
    librarySettingsWidget = new LibrarySettingsWidget(libraryUi->tabSettings);
    libraryUi->tabSettingsLayout->addWidget(librarySettingsWidget);
    connect(librarySettingsWidget, &LibrarySettingsWidget::saveRequested, this, [this](const LibraryEntry &updated)
    {
        saveLibrarySettings(updated);
    });
    connect(librarySettingsWidget, &LibrarySettingsWidget::removeRequested, this, &MainWindow::removeLibraryById);
    connect(librarySettingsWidget, &LibrarySettingsWidget::openRootRequested, this, [this](const QString &)
    {
        openLibraryDirectoryById(selectedLibraryId);
    });

    // Unavailable state actions
    connect(libraryUi->unavailableSettingsButton, &QPushButton::clicked, this, &MainWindow::editLibrary);
    connect(libraryUi->unavailableRemoveButton, &QPushButton::clicked, this, [this]
    {
        removeLibraryById(selectedLibraryId);
    });

    libraryUi->libraryFeedback->setText(libraries.error());
    setLibrarySidebarCollapsed(false);
    refreshLibraryPage();
}

void MainWindow::showLibraryWindow()
{
    const bool opening = !libraryWindow->isVisible();
    if (opening)
    {
        if (!libraryCapabilitiesProbed)
        {
            libraryCapabilitiesProbed = true;
            probeCapabilities(*libraryWindow, [this](const DesktopCapabilities &capabilities)
            {
                if (librarySettingsWidget)
                {
                    librarySettingsWidget->applyCapabilities(capabilities);
                }
            });
        }
        refreshLibraryPage();
    }
    if (libraryWindow->isMinimized())
    {
        libraryWindow->setWindowState(libraryWindow->windowState() & ~Qt::WindowMinimized);
    }
    libraryWindow->show();
    libraryWindow->raise();
    libraryWindow->activateWindow();
    if (opening)
    {
        loadLibrarySummaries();
        loadLibraryThumbnails();
        requestLibraryReport(false);
    }
}

void MainWindow::setLibrarySidebarCollapsed(bool collapsed)
{
    librarySidebarCollapsed = collapsed;
    libraryUi->sidebarStack->setCurrentIndex(collapsed ? 1 : 0);
    const int width = collapsed ? 44 : 296;
    libraryUi->librarySidebar->setMinimumWidth(width);
    libraryUi->librarySidebar->setMaximumWidth(width);
}

bool MainWindow::confirmLibrarySettingsLeave()
{
    if (!librarySettingsWidget || !librarySettingsWidget->isDirty())
    {
        return true;
    }
    const auto reply = QMessageBox::question(libraryWindow, tr("图库设置"),
        tr("当前图库设置尚未保存，要保存更改吗？"),
        QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
    if (reply == QMessageBox::Cancel)
    {
        return false;
    }
    if (reply == QMessageBox::Discard)
    {
        librarySettingsWidget->resetToLoaded();
        return true;
    }
    LibraryEntry next;
    QString error;
    if (!librarySettingsWidget->validateAndBuild(next, error))
    {
        libraryUi->libraryFeedback->setText(error);
        setLibraryTab(4);
        return false;
    }
    return saveLibrarySettings(next);
}

void MainWindow::selectLibrary(const QString &id, bool force)
{
    if (id == selectedLibraryId && !force)
    {
        return;
    }
    if (!force && !confirmLibrarySettingsLeave())
    {
        return;
    }
    selectedLibraryId = id;
    if (const auto *entry = libraries.find(selectedLibraryId))
    {
        const bool available = !libraryDatabaseAt(entry->root, entry->managed).isEmpty();
        if (!available && libraryTabIndex != 4)
        {
            const QSignalBlocker blocker(libraryUi->libraryTabBar);
            libraryTabIndex = 0;
            libraryUi->libraryTabBar->setCurrentIndex(0);
        }
    }
    refreshLibraryPage(selectedLibraryId);
}

void MainWindow::setLibraryTab(int index)
{
    if (index < 0 || index > 4)
    {
        return;
    }
    libraryTabIndex = index;
    if (libraryUi->libraryTabBar->currentIndex() != index)
    {
        const QSignalBlocker blocker(libraryUi->libraryTabBar);
        libraryUi->libraryTabBar->setCurrentIndex(index);
    }
    refreshLibraryDetail();
}

void MainWindow::refreshLibraryPage(const QString &select)
{
    if (!select.isEmpty())
    {
        selectedLibraryId = select;
    }
    const auto &entries = libraries.entries();
    if (!libraries.find(selectedLibraryId))
    {
        if (!libraries.defaultId().isEmpty() && libraries.find(libraries.defaultId()))
        {
            selectedLibraryId = libraries.defaultId();
        }
        else if (!entries.isEmpty())
        {
            selectedLibraryId = entries.first().id;
        }
        else
        {
            selectedLibraryId.clear();
        }
    }

    // Rebuild sidebar cards & collapsed mini rail
    libraryCards.clear();
    libraryMiniButtons.clear();
    while (libraryUi->libraryCardsLayout->count() > 1)
    {
        auto *item = libraryUi->libraryCardsLayout->takeAt(0);
        if (auto *w = item->widget())
        {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }
    while (libraryUi->miniRailLayout->count() > 1)
    {
        auto *item = libraryUi->miniRailLayout->takeAt(0);
        if (auto *w = item->widget())
        {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }

    const QLocale locale;
    for (const auto &entry : entries)
    {
        const auto db = libraryDatabaseAt(entry.root, entry.managed);
        const bool available = !db.isEmpty();
        const auto summary = librarySummaries.value(entry.id);
        const auto summaryError = summary["error"].toString();
        const auto check = entry.check;
        const bool hasValidCheck = available && check["database"].toString() == db;

        LibraryCardData data;
        data.id = entry.id;
        data.name = entry.name;
        data.managed = entry.managed;
        data.isDefault = entry.id == libraries.defaultId();
        data.available = available;
        data.selected = entry.id == selectedLibraryId;
        data.busy = busy();
        data.canOpenDir = QFileInfo(entry.root).isDir();
        data.canSetDefault = available && !data.isDefault && summaryError.isEmpty();
        data.canPrimaryOp = entry.managed ? !entry.source.isEmpty() : available;
        data.toolTip = !available ? libraryDatabaseUnavailable(entry)
            : summaryError.isEmpty() ? displayPath(db) : summaryError;

        if (!available)
        {
            data.metaText = entry.managed && !entry.source.isEmpty() && !isManagedLibraryRoot(entry.root)
                ? tr("待同步建库") : tr("目录不可用");
            data.statusText = tr("不可用");
            data.statusTone = 3;
        }
        else
        {
            QStringList parts;
            if (!summaryError.isEmpty())
            {
                parts << summaryError.section('\n', 0, 0);
            }
            else if (summary.contains("total"))
            {
                const int w = summary["width"].toInt();
                const int h = summary["height"].toInt();
                const int d = std::gcd(w, h);
                QString dim = QStringLiteral("%1 × %2").arg(w).arg(h);
                if (d > 0)
                {
                    dim += QStringLiteral(" (%1:%2)").arg(w / d).arg(h / d);
                }
                parts << dim << tr("%L1 张").arg(summary["total"].toInteger());
            }
            else
            {
                parts << tr("读取摘要中…");
            }
            if (hasValidCheck && check.contains("bytes"))
            {
                parts << locale.formattedDataSize(check["bytes"].toInteger());
            }
            data.metaText = parts.join(QStringLiteral(" · "));

            if (hasValidCheck)
            {
                if (check["ok"].toBool())
                {
                    data.statusText = tr("正常");
                    data.statusTone = 1;
                }
                else
                {
                    const auto health = check["health"].toObject();
                    const qint64 issues = health["missingFiles"].toInteger() + health["unreadableFiles"].toInteger() +
                                          health["corruptImages"].toInteger() + health["invalidFeatures"].toInteger();
                    data.statusText = issues > 0 ? tr("%L1 项异常").arg(issues) : tr("有异常");
                    data.statusTone = 2;
                }
            }
            else
            {
                data.statusText = tr("未检查");
                data.statusTone = 0;
            }
            if (const auto it = libraryThumbs.constFind(entry.id); it != libraryThumbs.cend() && it->stamp == libraryStamp(db))
            {
                data.thumbnail = it->pixmap;
            }
        }

        auto *card = new LibraryCardWidget(libraryUi->libraryCardsContainer);
        card->setData(data);
        connect(card, &LibraryCardWidget::selected, this, [this](const QString &id) { selectLibrary(id); });
        connect(card, &LibraryCardWidget::setDefaultRequested, this, &MainWindow::setDefaultLibraryById);
        connect(card, &LibraryCardWidget::primaryActionRequested, this, [this](const QString &id)
        {
            selectLibrary(id);
            if (const auto *e = libraries.find(id))
            {
                if (e->managed) syncLibrary();
                else appendLibrary();
            }
        });
        connect(card, &LibraryCardWidget::openDirRequested, this, &MainWindow::openLibraryDirectoryById);
        connect(card, &LibraryCardWidget::settingsRequested, this, [this](const QString &id)
        {
            selectLibrary(id);
            setLibraryTab(4);
        });
        connect(card, &LibraryCardWidget::contextMenuRequested, this, &MainWindow::showLibraryCardMenu);
        libraryUi->libraryCardsLayout->insertWidget(libraryUi->libraryCardsLayout->count() - 1, card);
        libraryCards.insert(entry.id, card);

        auto *mini = new MiniLibraryButton(libraryUi->miniRailContainer);
        mini->setData(data);
        connect(mini, &MiniLibraryButton::selected, this, [this](const QString &id) { selectLibrary(id); });
        connect(mini, &MiniLibraryButton::contextMenuRequested, this, &MainWindow::showLibraryCardMenu);
        libraryUi->miniRailLayout->insertWidget(libraryUi->miniRailLayout->count() - 1, mini, 0, Qt::AlignHCenter);
        libraryMiniButtons.insert(entry.id, mini);
    }

    libraryUi->libraryCountBadge->setText(QString::number(entries.size()));
    libraryUi->workspaceStateStack->setCurrentIndex(entries.isEmpty() ? 0 : 1);

    refreshLibraryDetail();
    updateLibraryActions();
    refreshDocumentLibrarySelector();
    if (libraryWindow->isVisible())
    {
        loadLibraryThumbnails();
    }
}

void MainWindow::refreshLibraryDetail()
{
    const auto *entry = libraries.find(selectedLibraryId);
    if (!entry)
    {
        libraryMaterialsWidget->setLibrary({}, false);
        libraryStitchWidget->setLibrary({}, {}, false);
        return;
    }

    const auto db = libraryDatabaseAt(entry->root, entry->managed);
    const bool available = !db.isEmpty();

    // Header
    libraryUi->detailName->setText(entry->name);
    libraryUi->detailTypeBadge->setText(entry->managed ? tr("托管") : tr("独立"));
    libraryUi->detailDefaultBadge->setVisible(entry->id == libraries.defaultId());
    libraryUi->detailPath->setText(displayPath(entry->root));
    libraryUi->detailPrimaryAction->setText(entry->managed ? tr("同步来源") : tr("追加素材…"));

    // Tab enabled states (Settings tab always enabled so broken paths can be inspected/removed)
    for (int i = 0; i < 4; ++i)
    {
        libraryUi->libraryTabBar->setTabEnabled(i, available);
    }
    libraryUi->libraryTabBar->setTabEnabled(4, true);

    const bool showUnavailable = !available && libraryTabIndex != 4;
    if (showUnavailable)
    {
        libraryUi->unavailableReason->setText(libraryDatabaseUnavailable(*entry));
        libraryUi->libraryTabStack->setCurrentIndex(5);
    }
    else
    {
        libraryUi->libraryTabStack->setCurrentIndex(libraryTabIndex);
    }

    // Settings tab data (preserve dirty user edits if same library)
    const auto summary = librarySummaries.value(entry->id);
    const QSize fallbackSize = summary.contains("width")
        ? QSize(summary["width"].toInt(), summary["height"].toInt()) : QSize{};
    if (!librarySettingsWidget->isDirty())
    {
        librarySettingsWidget->setEntry(*entry, fallbackSize);
    }

    // Materials & Stitch widgets
    libraryMaterialsWidget->setLibrary(db, available && !showUnavailable && libraryTabIndex == 1);
    libraryStitchWidget->setLibrary(entry->name, db, available && !showUnavailable && libraryTabIndex == 3);

    // Overview & Color Analysis stats
    if (available)
    {
        const auto cached = libraryReports.value(entry->id);
        const auto stamp = libraryStamp(db);
        const QJsonObject stats = cached["stamp"] == stamp ? cached["stats"].toObject() : QJsonObject{};
        renderLibraryOverview(*entry, stats);
        if (!stats.isEmpty())
        {
            renderLibraryReport(*entry, stats);
        }
        else if (libraryWindow->isVisible() && (libraryTabIndex == 0 || libraryTabIndex == 2))
        {
            requestLibraryReport(false);
        }
    }
}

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
        libraryUi->kpiCoverageSub->setStyleSheet(gapTexts.isEmpty()
            ? QStringLiteral("color: #129E68; font-size: 12px;")
            : QStringLiteral("color: #e3b341; font-size: 12px;"));
    }
    else
    {
        libraryUi->kpiCoverageValue->setText(QStringLiteral("—"));
        libraryUi->kpiCoverageSub->setText(QStringLiteral("—"));
        libraryUi->kpiCoverageSub->setStyleSheet(QString{});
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
        libraryUi->kpiHealthValue->setStyleSheet(ok
            ? QStringLiteral("color: #129E68; font-size: 18px; font-weight: 600;")
            : QStringLiteral("color: #e3b341; font-size: 18px; font-weight: 600;"));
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
            libraryUi->healthStatusStrip->setText(tr("<span style=\"color:#129E68;\">●</span> 0 缺失 · 0 不可读 · 0 损坏 · 0 无效特征"));
            libraryUi->healthStatusStrip->setTextFormat(Qt::RichText);
            libraryUi->healthStatusStrip->setStyleSheet(QStringLiteral("color: #9a9a9a; font-size: 12px;"));
        }
        else
        {
            const auto setMetric = [&](QLabel *lbl, qint64 val)
            {
                lbl->setText(locale.toString(val));
                lbl->setStyleSheet(val > 0
                    ? QStringLiteral("color: #f85149; font-size: 15px; font-weight: bold;")
                    : QStringLiteral("color: #e3e3e3; font-size: 15px; font-weight: bold;"));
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
            lbl->setStyleSheet(QStringLiteral("color: #e3b341; font-size: 12px;"));
            libraryUi->healthWarningsLayout->addWidget(lbl);
        }
        for (const auto &r : recs)
        {
            auto *lbl = new QLabel(QStringLiteral("• ") + localizeHealthMessage(r.toString()), libraryUi->healthWarningsContainer);
            lbl->setWordWrap(true);
            lbl->setMinimumHeight(minRowH);
            lbl->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
            lbl->setStyleSheet(QStringLiteral("color: #a4a4a4; font-size: 12px;"));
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
        libraryUi->kpiHealthValue->setStyleSheet(QStringLiteral("color: #a0a0a0; font-size: 18px; font-weight: bold;"));
        libraryUi->kpiCheckedAtSub->setText(QStringLiteral("—"));
        libraryUi->overviewPurgeButton->setVisible(false);
        libraryUi->healthIssueGrid->setVisible(false);
        libraryUi->healthWarningsContainer->setVisible(false);
        libraryUi->healthStatusStrip->setVisible(true);
        libraryUi->healthStatusStrip->setTextFormat(Qt::PlainText);
        libraryUi->healthStatusStrip->setText(tr("尚未执行完整性检查"));
        libraryUi->healthStatusStrip->setStyleSheet(QStringLiteral("color: #9a9a9a;"));
    }
}

void MainWindow::updateLibraryActions()
{
    const bool isBusy = busy();
    const auto *entry = libraries.find(selectedLibraryId);
    const bool hasEntry = entry != nullptr;
    const QString db = hasEntry ? libraryDatabaseAt(entry->root, entry->managed) : QString{};
    const bool available = hasEntry && !db.isEmpty();

    libraryUi->libraryNewButton->setEnabled(!isBusy);
    libraryUi->libraryImportButton->setEnabled(!isBusy);
    libraryUi->emptyNewButton->setEnabled(!isBusy);
    libraryUi->emptyImportButton->setEnabled(!isBusy);
    ui->normalizeImagesButton->setEnabled(!isBusy);

    if (hasEntry)
    {
        const bool canPrimary = entry->managed ? !entry->source.isEmpty() : available;
        libraryUi->detailPrimaryAction->setEnabled(!isBusy && canPrimary);
        libraryUi->detailOpenDirButton->setEnabled(!isBusy && QFileInfo(entry->root).isDir());
        libraryUi->checkSplitButton->setEnabled(!isBusy && available);
        libraryUi->checkDropButton->setEnabled(!isBusy && available);
        libraryUi->overviewPurgeButton->setEnabled(!isBusy && available);
        libraryUi->unavailableRemoveButton->setEnabled(!isBusy);
        libraryUi->unavailableSettingsButton->setEnabled(!isBusy);
    }
    if (libraryMaterialsWidget) libraryMaterialsWidget->setBusy(isBusy);
    if (librarySettingsWidget) librarySettingsWidget->setBusy(isBusy);
}

void MainWindow::setDefaultLibraryById(const QString &id)
{
    if (busy() || id == libraries.defaultId())
    {
        return;
    }
    if (const auto *entry = libraries.find(id))
    {
        const auto copy = *entry;
        libraryUi->libraryFeedback->setText(libraries.store(copy, true)
            ? tr("已将“%1”设为默认图库。").arg(copy.name)
            : tr("无法将“%1”设为默认图库。\n%2").arg(copy.name, libraries.error()));
        refreshLibraryPage(id);
    }
}

void MainWindow::openLibraryDirectoryById(const QString &id)
{
    if (const auto *entry = libraries.find(id))
    {
        const auto database = libraryDatabaseAt(entry->root, entry->managed);
        const auto directory = database.isEmpty() ? entry->root : QFileInfo(database).absolutePath();
        if (!QDesktopServices::openUrl(QUrl::fromLocalFile(directory)))
        {
            libraryUi->libraryFeedback->setText(
                tr("系统无法打开图库“%1”的目录“%2”。").arg(entry->name, displayPath(directory)));
        }
    }
}

void MainWindow::removeLibraryById(const QString &id)
{
    if (busy())
    {
        return;
    }
    const auto *entry = libraries.find(id);
    if (!entry)
    {
        return;
    }
    const auto name = entry->name;
    if (QMessageBox::question(libraryWindow, tr("移除图库"),
            tr("从列表移除“%1”？图库文件会保留。").arg(name),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
    {
        return;
    }
    if (libraries.remove(id))
    {
        cancelStartupLibraryCheck(id);
        if (const auto taskId = libraryThumbTasks.take(id))
        {
            tasks.cancel(taskId);
        }
        libraryThumbs.remove(id);
        librarySummaries.remove(id);
        libraryReports.remove(id);
        if (selectedLibraryId == id)
        {
            selectedLibraryId.clear();
            if (librarySettingsWidget)
            {
                librarySettingsWidget->resetToLoaded();
            }
        }
        libraryUi->libraryFeedback->setText(tr("已移除图库。"));
    }
    else
    {
        libraryUi->libraryFeedback->setText(tr("无法移除图库“%1”。\n%2").arg(name, libraries.error()));
    }
    refreshLibraryPage();
}

void MainWindow::showLibraryCardMenu(const QString &id, const QPoint &globalPos)
{
    const auto *entry = libraries.find(id);
    if (!entry)
    {
        return;
    }
    const auto db = libraryDatabaseAt(entry->root, entry->managed);
    const bool available = !db.isEmpty();
    const bool isBusy = busy();
    const bool isDefault = entry->id == libraries.defaultId();

    QMenu menu(libraryWindow);
    auto *primaryAct = menu.addAction(entry->managed ? library_icons::sync() : library_icons::append(),
                                      entry->managed ? tr("同步来源") : tr("追加素材…"));
    primaryAct->setEnabled(!isBusy && (entry->managed ? !entry->source.isEmpty() : available));
    auto *defaultAct = menu.addAction(library_icons::pin(isDefault), tr("设为默认"));
    defaultAct->setEnabled(!isBusy && available && !isDefault && !librarySummaries.value(id).contains("error"));
    auto *openAct = menu.addAction(library_icons::folder(), tr("打开目录"));
    openAct->setEnabled(!isBusy && QFileInfo(entry->root).isDir());
    menu.addSeparator();
    auto *checkBasicAct = menu.addAction(tr("普通完整性检查"));
    checkBasicAct->setEnabled(!isBusy && available);
    auto *checkDeepAct = menu.addAction(tr("深度完整性检查"));
    checkDeepAct->setEnabled(!isBusy && available);
    auto *purgeAct = menu.addAction(tr("清理缺失记录…"));
    purgeAct->setEnabled(!isBusy && available);
    auto *stitchAct = menu.addAction(tr("拼接预览与导出"));
    stitchAct->setEnabled(available);
    menu.addSeparator();
    auto *settingsAct = menu.addAction(library_icons::gear(), tr("图库设置"));
    settingsAct->setEnabled(!isBusy);
    auto *removeAct = menu.addAction(tr("从列表移除…"));
    removeAct->setEnabled(!isBusy);

    connect(primaryAct, &QAction::triggered, this, [this, id]
    {
        selectLibrary(id);
        if (const auto *e = libraries.find(id))
        {
            if (e->managed) syncLibrary();
            else appendLibrary();
        }
    });
    connect(defaultAct, &QAction::triggered, this, [this, id] { setDefaultLibraryById(id); });
    connect(openAct, &QAction::triggered, this, [this, id] { openLibraryDirectoryById(id); });
    connect(checkBasicAct, &QAction::triggered, this, [this, id] { selectLibrary(id); setLibraryTab(0); checkSelectedLibrary(false); });
    connect(checkDeepAct, &QAction::triggered, this, [this, id] { selectLibrary(id); setLibraryTab(0); checkSelectedLibrary(true); });
    connect(purgeAct, &QAction::triggered, this, [this, id] { selectLibrary(id); purgeLibraryRecords(); });
    connect(stitchAct, &QAction::triggered, this, [this, id] { selectLibrary(id); setLibraryTab(3); });
    connect(settingsAct, &QAction::triggered, this, [this, id] { selectLibrary(id); setLibraryTab(4); });
    connect(removeAct, &QAction::triggered, this, [this, id] { removeLibraryById(id); });
    menu.exec(globalPos);
}

void MainWindow::loadLibrarySummaries()
{
    for (const auto &entry : libraries.entries())
    {
        const auto database = libraryDatabaseAt(entry.root, entry.managed);
        if (!database.isEmpty() && librarySummaries.value(entry.id)["stamp"] != libraryStamp(database))
        {
            runLibraryTask("library-summary", libraryReadRequest(database), {}, entry);
            return;
        }
    }
}

void MainWindow::loadLibraryThumbnails()
{
    for (const auto &entry : libraries.entries())
    {
        const auto db = libraryDatabaseAt(entry.root, entry.managed);
        if (db.isEmpty() || libraryThumbTasks.contains(entry.id))
        {
            continue;
        }
        const auto stamp = libraryStamp(db);
        if (const auto it = libraryThumbs.constFind(entry.id); it != libraryThumbs.cend() && it->stamp == stamp)
        {
            continue;
        }
        const QString id = entry.id;
        const std::string dbStd = db.toStdString();
        auto pixels = std::make_shared<cv::Mat>();
        const QPointer<MainWindow> self(this);
        const quint64 taskId = tasks.submit([dbStd, pixels](auto &, auto &runtime)
        {
            mosaicraft::LibraryStitchLayout layout;
            const auto plan = mosaicraft::planLibraryStitch(dbStd, {"16:9", 0}, layout);
            if (!plan.ok || layout.columns <= 0 || layout.rows <= 0)
            {
                return plan;
            }
            *pixels = mosaicraft::renderLibraryStitchPreview(layout, cv::Rect(0, 0, layout.columns, layout.rows), 560, &runtime);
            return mosaicraft::ServiceResult::success();
        }, [self, id, stamp, pixels](quint64 finishedId, DesktopTaskResult result)
        {
            if (!self || self->libraryThumbTasks.value(id) != finishedId)
            {
                return;
            }
            self->libraryThumbTasks.remove(id);
            if (!std::get<mosaicraft::ServiceResult>(result).ok || pixels->empty())
            {
                return;
            }
            const QImage img = QImage(pixels->data, pixels->cols, pixels->rows, pixels->step, QImage::Format_BGR888).copy();
            const QPixmap px = QPixmap::fromImage(img);
            self->libraryThumbs.insert(id, {stamp, px});
            if (auto *card = self->libraryCards.value(id))
            {
                card->setThumbnail(px);
            }
            if (auto *mini = self->libraryMiniButtons.value(id))
            {
                mini->setThumbnail(px);
            }
            if (self->selectedLibraryId == id && self->overviewStitchCanvas)
            {
                self->overviewStitchCanvas->setPixmap(px);
            }
        }, {}, {}, true);
        libraryThumbTasks.insert(id, taskId);
    }
}

void MainWindow::requestLibraryReport(bool foreground)
{
    const auto *entry = libraries.find(selectedLibraryId);
    if (!entry)
    {
        return;
    }
    const auto database = libraryDatabaseAt(entry->root, entry->managed);
    if (database.isEmpty())
    {
        return;
    }
    const int neutralChroma = libraryUi->reportNeutralChromaSlider->value();
    const auto stamp = libraryStamp(database);
    const auto cached = libraryReports.value(entry->id);
    const int cachedChroma = cached["stats"].toObject()["colors"].toObject()["neutralChroma"].toInt(-1);
    if (cached["stamp"] == stamp && cachedChroma == neutralChroma)
    {
        renderLibraryOverview(*entry, cached["stats"].toObject());
        renderLibraryReport(*entry, cached["stats"].toObject());
        return;
    }
    if (foreground)
    {
        tasks.cancel(libraryReportTask);
        libraryReportTask = 0;
        mosaicraft::DatabaseRequest read;
        read.neutralChroma = neutralChroma;
        runLibraryTask("report-library", libraryReadRequest(database), tr("正在统计图库覆盖…"), *entry, false, read);
        return;
    }
    tasks.cancel(libraryReportTask);
    const QString id = entry->id;
    const std::string dbStd = database.toStdString();
    const QPointer<MainWindow> self(this);
    libraryReportTask = tasks.submit([dbStd, neutralChroma](auto &, auto &runtime)
    {
        mosaicraft::DatabaseRequest req;
        req.dbPath = dbStd;
        req.neutralChroma = neutralChroma;
        auto res = mosaicraft::DatabaseService().stats(req, &runtime);
        QJsonObject data;
        if (res.status.ok)
        {
            data = QJsonDocument::fromJson(QByteArray::fromStdString(
                mosaicraft::databaseStatsToJson(res.stats).dump())).object();
        }
        return DesktopToolResult{std::move(res.status), std::move(data)};
    }, [self, id, stamp](quint64 finishedId, DesktopTaskResult result)
    {
        if (!self || self->libraryReportTask != finishedId)
        {
            return;
        }
        self->libraryReportTask = 0;
        const auto &tool = std::get<DesktopToolResult>(result);
        if (!tool.status.ok || tool.data.isEmpty())
        {
            return;
        }
        self->libraryReports.insert(id, {{"stamp", stamp}, {"stats", tool.data}});
        if (self->selectedLibraryId == id)
        {
            if (const auto *current = self->libraries.find(id))
            {
                self->renderLibraryOverview(*current, tool.data);
                self->renderLibraryReport(*current, tool.data);
            }
        }
    }, {}, {}, true);
}

void MainWindow::importLibrary()
{
    const auto directory = QFileDialog::getExistingDirectory(libraryWindow, tr("选择要导入的图库目录"));
    if (directory.isEmpty())
    {
        return;
    }
    if (const auto *entry = libraries.findRoot(directory))
    {
        libraryUi->libraryFeedback->setText(tr("目录“%1”已登记为图库“%2”。").arg(displayPath(entry->root), entry->name));
        refreshLibraryPage(entry->id);
        return;
    }
    const auto entry = LibraryRegistry::draft(directory, isManagedLibraryRoot(directory));
    const auto database = libraryDatabaseAt(entry.root, entry.managed);
    if (database.isEmpty())
    {
        libraryUi->libraryFeedback->setText(libraryTaskFailure("library-import", entry, {}, libraryDatabaseUnavailable(entry)));
        return;
    }
    runLibraryTask("library-import", libraryReadRequest(database), tr("正在读取图库…"), entry);
}

void MainWindow::finishLibraryTask(const JobState &task, const mosaicraft::DesktopLibraryResult &result, const QString &message)
{
    const bool ok = result.status.ok;
    const auto &entry = task.libraryEntry;
    const auto operation = task.libraryOperation;
    const auto error = [&] {
        return task.cancelRequested ? message : libraryTaskFailure(operation, entry, task.destination,
                                                                   libraryFailure(result.status, message));
    };
    if (operation == "library-summary")
    {
        auto summary = ok ? QJsonObject{{"width", result.width}, {"height", result.height}, {"total", result.total}}
                          : QJsonObject{{"error", error()}};
        summary["stamp"] = libraryStamp(task.destination);
        librarySummaries.insert(entry.id, summary);
        refreshLibraryPage();
        loadLibrarySummaries();
    }
    else if (operation == "library-import" || operation == "build-library" || operation == "create-managed-library")
    {
        auto registered = entry;
        if (operation == "library-import")
        {
            registered.options.size = {result.width, result.height};
        }
        if (ok && libraries.store(registered, task.makeDefault))
        {
            if (operation == "library-import")
            {
                QJsonObject summary{{"width", result.width}, {"height", result.height}, {"total", result.total}};
                summary["stamp"] = libraryStamp(task.destination);
                librarySummaries.insert(entry.id, summary);
            }
            const auto notice = operation == "library-import" ? tr("已导入图库。") :
                withSourceWarnings(tr("图库已建成。"), result.status.runtime);
            libraryUi->libraryFeedback->setText(notice);
            appendLog(notice);
            refreshLibraryPage(entry.id);
            loadLibrarySummaries();
            loadLibraryThumbnails();
            requestLibraryReport(false);
        }
        else
        {
            const auto reason = operation == "library-import" ? libraries.error()
                : tr("图库文件已生成，可从该目录重新导入。\n%1").arg(libraries.error());
            libraryUi->libraryFeedback->setText(ok ? libraryTaskFailure(operation, entry, task.destination, reason) : error());
            refreshLibraryPage();
        }
    }
    else if (operation == "maintain-library" || operation == "append-library")
    {
        const bool appended = operation == "append-library";
        const bool changed = appended || result.rebuilt.value_or(false);
        if (changed)
        {
            invalidateLibraryPreviews(entry.root);
            librarySummaries.remove(entry.id);
            libraryReports.remove(entry.id);
            libraryThumbs.remove(entry.id);
            if (const auto thumbTask = libraryThumbTasks.take(entry.id))
            {
                tasks.cancel(thumbTask);
            }
            if (libraryMaterialsWidget) libraryMaterialsWidget->invalidate();
            if (libraryStitchWidget) libraryStitchWidget->invalidate();
            if (!entry.check.isEmpty())
            {
                auto updated = entry;
                updated.check = {};
                if (!libraries.store(updated))
                {
                    appendLog(tr("无法清除图库“%1”的旧检查记录。\n%2").arg(entry.name, libraries.error()));
                }
            }
        }
        if (ok)
        {
            const auto notice = withSourceWarnings(appended ? tr("素材已追加。") :
                (changed ? tr("图库已更新。") : tr("来源未变更。")), result.status.runtime);
            libraryUi->libraryFeedback->setText(notice);
            appendLog(notice);
        }
        else
        {
            libraryUi->libraryFeedback->setText(error());
        }
        refreshLibraryPage(entry.id);
        if (changed && !task.cancelRequested)
        {
            loadLibrarySummaries();
            loadLibraryThumbnails();
            requestLibraryReport(false);
        }
    }
    else if (operation == "report-library")
    {
        if (ok && result.stats)
        {
            const auto stats = QJsonDocument::fromJson(QByteArray::fromStdString(
                mosaicraft::databaseStatsToJson(*result.stats).dump())).object();
            libraryReports.insert(entry.id, {{"stamp", libraryStamp(task.destination)}, {"stats", stats}});
            renderLibraryOverview(entry, stats);
            renderLibraryReport(entry, stats);
            libraryUi->libraryFeedback->clear();
        }
        else
        {
            libraryUi->libraryFeedback->setText(error());
        }
    }
    else if (operation == "check-library")
    {
        libraryUi->libraryFeedback->setText(task.cancelRequested && !ok ? message
            : saveLibraryCheck(entry.id, task.destination, ok, result, message));
    }
    if (ok)
    {
        const auto &metrics = result.status.runtime.metrics;
        const auto count = [&](const char *key)
        {
            const auto found = metrics.find(key);
            return found == metrics.end() ? 0 : static_cast<qint64>(found->second);
        };
        const auto cpu = count("smartCropCpuImages");
        const auto cuda = count("smartCropCudaImages");
        const auto vulkan = count("smartCropVulkanImages");
        if (cpu || cuda || vulkan)
        {
            appendLog(tr("智能裁剪推理张数：CPU %1，CUDA %2，Vulkan %3。")
                      .arg(cpu).arg(cuda).arg(vulkan));
        }
    }
    updateEditorControls();
    updateOutputControls();
    updateLibraryActions();
}

QString MainWindow::saveLibraryCheck(const QString &id, const QString &database, bool ok,
                                     const mosaicraft::DesktopLibraryResult &result, const QString &message)
{
    const auto *entry = libraries.find(id);
    if (!entry)
    {
        return {};
    }
    const auto current = libraryDatabaseAt(entry->root, entry->managed);
    if (current != database)
    {
        const auto reason = current.isEmpty() ? libraryDatabaseUnavailable(*entry)
            : tr("检查期间图库数据库已更换为“%1”。请重新检查。").arg(displayPath(current));
        return libraryTaskFailure("check-library", *entry, database, reason);
    }
    if (!result.health || (!ok && result.status.runtime.diagnostic.code != "library_integrity_failed"))
    {
        return libraryTaskFailure("check-library", *entry, database, libraryFailure(result.status, message));
    }

    const auto health = QJsonDocument::fromJson(QByteArray::fromStdString(
        mosaicraft::databaseHealthToJson(*result.health).dump())).object();
    auto checked = *entry;
    checked.check = {{"ok", ok}, {"at", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
                     {"database", database}, {"health", health}};
    if (result.bytes)
    {
        checked.check.insert("bytes", qint64(*result.bytes));
    }
    const auto saved = libraries.store(checked);
    if (saved)
    {
        startupLibraryChecks.removeAll(id);
    }
    if (libraryWindow->isVisible())
    {
        refreshLibraryPage();
    }
    if (!saved)
    {
        return tr("已检查图库“%1”，但检查结果未保存。\n%2").arg(checked.name, libraries.error());
    }
    if (ok)
    {
        return tr("图库完整性检查通过。");
    }
    return tr("图库“%1”发现完整性异常。缺失文件 %L2 个，无法读取 %L3 个，损坏图像 %L4 张，无效特征 %L5 条。")
        .arg(checked.name).arg(health["missingFiles"].toInteger()).arg(health["unreadableFiles"].toInteger())
        .arg(health["corruptImages"].toInteger()).arg(health["invalidFeatures"].toInteger());
}

void MainWindow::createLibrary()
{
    LibraryEntry entry;
    bool makeDefault = false;
    if (!editLibraryEntry(libraryWindow, entry, true, makeDefault, deviceProbe()))
    {
        return;
    }
    if (const auto *existing = libraries.findRoot(entry.root))
    {
        libraryUi->libraryFeedback->setText(tr("目录“%1”已登记为图库“%2”。").arg(displayPath(existing->root), existing->name));
        return;
    }
    runLibraryTask(entry.managed ? "create-managed-library" : "build-library", libraryBuildRequest(entry),
                   tr("正在建库…"), entry, makeDefault);
}

void MainWindow::normalizeLibraryImages()
{
    if (busy())
    {
        return;
    }
    LibraryEntry entry;
    bool makeDefault = false;
    if (!editLibraryEntry(this, entry, true, makeDefault, deviceProbe(), true))
    {
        return;
    }
    auto request = libraryBuildRequest(entry);
    request.normalizeOnly = true;
    runNormalization(std::move(request), entry);
}

void MainWindow::runNormalization(mosaicraft::BuildRequest request, const LibraryEntry &entry)
{
    auto record = buildTaskRecord("normalize-library", request, entry);
    runToolTask(false, tr("正在归一化图片…"), [request = std::move(request)](auto &, auto &runtime) mutable
    {
        mosaicraft::OutputPublication output(request.outputDir, true, false, {request.inputDir});
        request.outputDir = output.workPath();
        request.stagedNormalization = true;
        auto status = mosaicraft::BuildService().run(request, runtime);
        if (status.ok)
        {
            output.commit(runtime);
            status.runtime = runtime.snapshot();
        }
        return DesktopToolResult{std::move(status), {}};
    }, [this, directory = entry.root](const DesktopToolResult &result)
    {
        const auto notice = withSourceWarnings(tr("图片归一化完成。输出目录为“%1”。").arg(displayPath(directory)),
                                               result.status.runtime);
        appendLog(notice);
        if (libraryWindow->isVisible())
        {
            libraryUi->libraryFeedback->setText(notice);
        }
        else
        {
            QMessageBox::information(this, tr("批量图片归一化"), notice);
        }
    }, std::move(record));
}

void MainWindow::restoreLibraryParameters(const QString &type, mosaicraft::BuildRequest request,
                                          const QString &id, const QString &name)
{
    using namespace mosaicraft;
    const auto source = QString::fromStdString(request.inputDir);
    if (type == "append-library" || type == "maintain-library")
    {
        const auto *entry = libraries.find(id);
        if (!entry)
        {
            return;
        }
        auto restored = *entry;
        const bool append = type == "append-library";
        const auto operation = append ? tr("追加素材") : tr("同步图库");
        const auto folder = QFileDialog::getExistingDirectory(libraryWindow, operation, source);
        if (folder.isEmpty() || QMessageBox::question(libraryWindow, operation,
            tr("使用历史参数处理图库“%1”？\n素材目录 %2").arg(restored.name, displayPath(folder)),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        {
            return;
        }
        restored.source = folder;
        request.inputDir = folder.toStdString();
        if (append)
        {
            request.dbPath = libraryDatabaseAt(restored.root, false).toStdString();
            if (request.dbPath.empty())
            {
                QMessageBox::warning(libraryWindow, operation, libraryDatabaseUnavailable(restored));
                return;
            }
        }
        runLibraryTask(type, std::move(request), operation, restored);
        return;
    }

    auto entry = LibraryRegistry::draft(QString::fromStdString(request.outputDir), type == "create-managed-library");
    entry.name = name;
    entry.source = source;
    entry.options = {{request.normalizeWidth, request.normalizeHeight}, request.recursive,
                     request.encoding.jpgQuality, request.encoding.pngLevel, request.encoding.webpQuality.value_or(0),
                     QString::fromStdString(cropModeName(request.cropMode)),
                     QString::fromStdString(cropDeviceName(request.cropDevice.value_or(CropDevice::Auto)))};
    bool makeDefault = false;
    QWidget *parent = request.normalizeOnly ? static_cast<QWidget *>(this) : static_cast<QWidget *>(libraryWindow);
    if (!editLibraryEntry(parent, entry, true, makeDefault, deviceProbe(), request.normalizeOnly))
    {
        return;
    }
    auto edited = libraryBuildRequest(entry);
    edited.threads = request.threads;
    edited.backend = request.backend;
    edited.device = request.device;
    edited.resourceMonitor = request.resourceMonitor;
    edited.benchmark = request.benchmark;
    edited.normalizeOnly = request.normalizeOnly;
    if (edited.cropMode == request.cropMode && edited.cropDevice == request.cropDevice)
    {
        edited.cudaSessions = request.cudaSessions;
        edited.cudaRetune = request.cudaRetune;
    }
    if (edited.normalizeOnly)
    {
        runNormalization(std::move(edited), entry);
    }
    else
    {
        runLibraryTask(entry.managed ? "create-managed-library" : "build-library", std::move(edited),
                       tr("正在建库…"), entry, makeDefault);
    }
}

void MainWindow::editLibrary()
{
    if (!libraries.find(selectedLibraryId))
    {
        return;
    }
    setLibraryTab(4);
}

bool MainWindow::saveLibrarySettings(const LibraryEntry &edited)
{
    const auto *current = libraries.find(edited.id);
    if (!current)
    {
        refreshLibraryPage();
        return false;
    }
    auto updated = edited;
    // Keep a check that completed while editing settings.
    updated.check = current->check;
    const bool saved = libraries.store(updated);
    if (saved && !updated.checkOnStartup)
    {
        cancelStartupLibraryCheck(updated.id);
    }
    libraryUi->libraryFeedback->setText(saved ? tr("图库设置已保存。")
        : tr("无法保存图库“%1”的设置。\n%2").arg(updated.name, libraries.error()));
    if (saved && librarySettingsWidget)
    {
        const auto summary = librarySummaries.value(updated.id);
        const QSize fallbackSize = summary.contains("width")
            ? QSize(summary["width"].toInt(), summary["height"].toInt()) : QSize{};
        librarySettingsWidget->setEntry(updated, fallbackSize);
    }
    refreshLibraryPage(updated.id);
    return saved;
}

void MainWindow::appendLibrary()
{
    const auto *entry = libraries.find(selectedLibraryId);
    if (!entry || entry->managed)
    {
        return;
    }
    auto append = *entry;
    const auto source = QFileDialog::getExistingDirectory(libraryWindow, tr("选择要追加的素材目录"), append.source);
    if (source.isEmpty() ||
        QMessageBox::question(libraryWindow, tr("追加素材"),
            tr("将素材追加到“%1”？已有编号文件名可能重排，素材 ID 和使用统计会保留。").arg(append.name),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
    {
        return;
    }
    append.source = normalizedLibraryPath(source);
    runLibraryTask("append-library", libraryBuildRequest(append, true), tr("正在追加素材…"), append);
}

void MainWindow::syncLibrary()
{
    const auto *entry = libraries.find(selectedLibraryId);
    if (!entry || !entry->managed)
    {
        return;
    }
    if (!QFileInfo(entry->source).isDir())
    {
        const auto reason = entry->source.isEmpty() ? tr("尚未设置原始素材目录。请在图库设置中选择来源。")
            : tr("原始素材目录“%1”不存在或无法访问。请在图库设置中重新选择来源。").arg(displayPath(entry->source));
        libraryUi->libraryFeedback->setText(libraryTaskFailure("maintain-library", *entry, {}, reason));
        return;
    }
    runLibraryTask("maintain-library", libraryBuildRequest(*entry), tr("正在同步来源…"), *entry);
}

QString MainWindow::libraryFailure(const mosaicraft::ServiceResult &result, const QString &message) const
{
    const auto &diagnostic = result.runtime.diagnostic;
    const auto code = QString::fromStdString(diagnostic.code);
    QStringList details;
    if (code == "library_incompatible")
    {
        details.append(tr("图库数据库结构或特征与当前版本不兼容。若来自旧版，请在新目录重建图库。"));
    }
    else if (code == "input_unreadable" && diagnostic.field == "inputDir")
    {
        details.append(tr("未找到可用的图片。请检查素材目录和读取权限。如果图片在子目录中，请开启「递归扫描子目录」。"));
    }
    else if (code == "library_lock_access_denied")
    {
        details.append(tr("系统拒绝访问图库操作锁。请检查程序是否有权限在图库目录创建文件及读写锁文件。"));
    }
    else if (code == "library_lock_busy")
    {
        details.append(tr("图库操作锁被其他任务占用。请等待检查、建库或同步等操作结束后重试。"));
    }
    else if (code == "library_lock_sharing_violation")
    {
        details.append(tr("其他程序打开了图库锁文件，并限制共享访问。请关闭占用该文件的程序后重试。"));
    }
    else if (code == "library_lock_read_only")
    {
        details.append(tr("图库所在的存储位置为只读。请将图库移到可写位置后重试。"));
    }
    else if (code == "library_lock_disk_full")
    {
        details.append(tr("图库所在位置的可用空间不足。请释放空间或检查磁盘配额后重试。"));
    }
    else if (code == "library_lock_path_invalid")
    {
        details.append(tr("无法定位图库操作锁。请检查目录路径、盘符或网络共享是否仍然可用。"));
    }
    else if (code == "library_lock_path_conflict")
    {
        details.append(tr("图库锁文件的位置存在同名目录。请检查下方路径并处理命名冲突。"));
    }
    else if (code == "library_lock_open_failed")
    {
        details.append(tr("无法创建或打开图库锁文件。请查看下方的系统错误和文件路径。"));
    }
    else if (code == "library_lock_failed")
    {
        details.append(tr("图库锁文件已打开，但系统无法加锁。请查看下方的系统错误。"));
    }
    const auto detail = QString::fromStdString(diagnostic.message);
    if (!message.isEmpty())
    {
        details.append(message);
    }
    if (!detail.isEmpty() && !message.contains(detail))
    {
        details.append(detail);
    }
    QStringList identifiers;
    if (!code.isEmpty())
    {
        identifiers.append(tr("错误代码 %1").arg(code));
    }
    const auto stage = QString::fromStdString(diagnostic.stage);
    if (!stage.isEmpty())
    {
        identifiers.append(tr("阶段 %1").arg(stage));
    }
    const auto field = QString::fromStdString(diagnostic.field);
    if (!field.isEmpty())
    {
        identifiers.append(tr("字段 %1").arg(field));
    }
    if (!identifiers.isEmpty())
    {
        details.append(identifiers.join(QStringLiteral(" · ")));
    }
    const auto path = QString::fromStdString(diagnostic.path);
    if (!path.isEmpty())
    {
        details.append(tr("错误涉及的路径“%1”。").arg(displayPath(path)));
    }
    return details.join('\n');
}

QString MainWindow::libraryTaskFailure(const QString &operation, const LibraryEntry &entry, const QString &database,
                                       const QString &reason) const
{
    const QPair<QString, QString> actions[] =
    {
        {"library-summary", tr("读取摘要")},
        {"library-import", tr("导入")},
        {"build-library", tr("新建")},
        {"create-managed-library", tr("新建")},
        {"append-library", tr("追加素材")},
        {"maintain-library", tr("同步来源")},
        {"report-library", tr("生成报告")},
        {"check-library", tr("完整性检查")}
    };
    auto action = operation;
    for (const auto &[key, label] : actions)
    {
        if (key == operation)
        {
            action = label;
            break;
        }
    }

    QStringList details{tr("图库“%1”的%2操作失败。").arg(entry.name, action)};
    if (!entry.root.isEmpty())
    {
        details.append(tr("图库目录“%1”。").arg(displayPath(entry.root)));
    }
    if (!database.isEmpty())
    {
        details.append(tr("数据库“%1”。").arg(displayPath(database)));
    }
    if (!entry.source.isEmpty() && (operation == "build-library" || operation == "create-managed-library" ||
                                    operation == "maintain-library" || operation == "append-library"))
    {
        details.append(tr("素材目录“%1”。").arg(displayPath(entry.source)));
    }
    details.append(reason);
    return details.join('\n');
}

QString MainWindow::libraryDatabaseUnavailable(const LibraryEntry &entry) const
{
    using namespace mosaicraft::managed_library;
    if (!QFileInfo(entry.root).isDir())
    {
        return tr("图库目录“%1”不存在或无法访问。").arg(displayPath(entry.root));
    }
    if (entry.managed)
    {
        const auto pointer = QDir(entry.root).filePath(QString(managedDirectory) + '/' + activeLibraryFile);
        return tr("无法通过“%1”定位有效的托管图库数据库。请检查活动版本文件及其指向的数据库。")
            .arg(displayPath(pointer));
    }
    return tr("图库目录中找不到可用的数据库“%1”。").arg(displayPath(QDir(entry.root).filePath(databaseFile)));
}

void MainWindow::checkSelectedLibrary(bool deep)
{
    if (const auto *entry = libraries.find(selectedLibraryId))
    {
        const auto database = libraryDatabaseAt(entry->root, entry->managed);
        if (!database.isEmpty())
        {
            mosaicraft::DatabaseRequest read;
            read.deep = deep;
            runLibraryTask("check-library", libraryReadRequest(database, entry->root),
                           tr("正在检查图库文件和特征…"), *entry, false, read);
        }
    }
}

void MainWindow::showLibraryReport()
{
    if (!libraries.find(selectedLibraryId))
    {
        return;
    }
    setLibraryTab(2);
    requestLibraryReport(true);
}
