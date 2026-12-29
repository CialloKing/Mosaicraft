#include "window/MainWindow.h"
#include "app/DesktopTheme.h"
#include "LibraryWindowDialog.h"
#include "libraries/LibraryLocation.h"
#include "pages/library/materials/LibraryMaterialsWidget.h"
#include "pages/library/settings/LibrarySettingsWidget.h"
#include "pages/library/stitch/LibraryStitchWidget.h"
#include "pages/library/widgets/LibraryIcons.h"
#include "pages/library/widgets/LibraryColorWidgets.h"
#include "pages/library/widgets/LibraryCardWidget.h"
#include "ui_LibraryWindow.h"

#include <QAction>
#include <QChar>
#include <QCheckBox>
#include <QHeaderView>
#include <QLabel>
#include <QLayout>
#include <QMenu>
#include <QMessageBox>
#include <QPoint>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSize>
#include <QSlider>
#include <QString>
#include <QStringLiteral>
#include <QTabBar>
#include <QTimer>
#include <QToolButton>
#include <QWidget>

#include <algorithm>

void MainWindow::setupLibraryWindow()
{
    libraryWindow = new LibraryWindowDialog(this);
    libraryUi = std::make_unique<Ui::LibraryWindow>();
    libraryUi->setupUi(libraryWindow);
    desktopTheme().bindStyle(libraryWindow, QStringLiteral(":/styles/LibraryWindow.qss"));

    // Custom Windows title bar: title only (no icon) + close button only.
    libraryUi->libraryTitleLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
    libraryUi->libraryCaptionClose->setText(QChar(0xe8bb));
    connect(libraryUi->libraryCaptionClose, &QToolButton::clicked, libraryWindow, &QWidget::close);
    libraryWindow->installTitleBar(libraryUi->libraryTitleBar, libraryUi->libraryCaptionClose);
    libraryWindow->setCloseGuard([this] { return confirmLibrarySettingsLeave(); });

    // Left sidebar collapse/expand controls (owned inside left sidebar area).
    desktopTheme().bind(libraryWindow, [this]
    {
        libraryUi->collapseSidebarButton->setIcon(library_icons::collapseSidebar());
        libraryUi->expandSidebarButton->setIcon(library_icons::expandSidebar());
        libraryUi->detailOpenDirButton->setIcon(library_icons::folder());
    });
    libraryUi->collapseSidebarButton->setIconSize(QSize(16, 16));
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
