#include "LibraryStitchWidget.h"
#include "app/DesktopTheme.h"
#include "canvas/ImagePreviewView.h"
#include "pages/library/widgets/LibraryIcons.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollBar>
#include <QSize>
#include <QSpinBox>
#include <QStringLiteral>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <climits>

LibraryStitchWidget::LibraryStitchWidget(DesktopTasks &tasks, QWidget *parent)
    : QWidget(parent), m_tasks(tasks)
{
    auto *root = new QHBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    // Left: Full-height canvas column
    auto *canvasPane = new QWidget(this);
    auto *canvasLayout = new QVBoxLayout(canvasPane);
    canvasLayout->setContentsMargins(0, 0, 0, 0);
    canvasLayout->setSpacing(0);

    auto *topBar = new QFrame(canvasPane);
    topBar->setObjectName(QStringLiteral("stitchTopBar"));
    auto *topBarLayout = new QHBoxLayout(topBar);
    topBarLayout->setContentsMargins(12, 6, 12, 6);
    topBarLayout->setSpacing(6);

    m_info = new QLabel(topBar);
    m_info->setProperty("muted", true);
    m_zoomLabel = new QLabel(QStringLiteral("—"), topBar);
    m_zoomLabel->setObjectName("stitchZoom");
    auto *fitBtn = new QPushButton(tr("适合"), topBar);
    fitBtn->setAutoDefault(false);
    auto *actualBtn = new QPushButton(QStringLiteral("1:1"), topBar);
    actualBtn->setAutoDefault(false);
    actualBtn->setToolTip(tr("按实际像素显示"));
    m_popoutButton = new QToolButton(topBar);
    m_popoutButton->setObjectName(QStringLiteral("libraryStitchPopout"));
    desktopTheme().bind(this, [this]
    {
        m_popoutButton->setIcon(library_icons::popout());
    });
    m_popoutButton->setIconSize(QSize(15, 15));
    m_popoutButton->setToolTip(tr("独立窗口查看"));
    m_popoutButton->setAccessibleName(tr("独立窗口查看"));
    m_popoutButton->setFixedSize(30, 27);

    topBarLayout->addWidget(m_info, 1);
    topBarLayout->addWidget(m_zoomLabel);
    topBarLayout->addWidget(fitBtn);
    topBarLayout->addWidget(actualBtn);
    topBarLayout->addWidget(m_popoutButton);
    canvasLayout->addWidget(topBar);

    m_view = new ImagePreviewView(canvasPane);
    m_view->setObjectName(QStringLiteral("libraryStitchPreview"));
    canvasLayout->addWidget(m_view, 1);
    root->addWidget(canvasPane, 1);

    // Right: Compact 232px Inspector
    auto *inspector = new QFrame(this);
    inspector->setFixedWidth(232);
    inspector->setObjectName(QStringLiteral("stitchInspector"));
    auto *inspLayout = new QVBoxLayout(inspector);
    inspLayout->setContentsMargins(14, 14, 14, 14);
    inspLayout->setSpacing(14);

    // Layout section
    m_layoutControls = new QWidget(inspector);
    auto *laySec = new QVBoxLayout(m_layoutControls);
    laySec->setContentsMargins(0, 0, 0, 0);
    laySec->setSpacing(8);
    auto *layTitle = new QLabel(tr("布局"), m_layoutControls);
    layTitle->setProperty("cardHeading", true);
    m_aspect = new QComboBox(m_layoutControls);
    m_aspect->setObjectName(QStringLiteral("libraryStitchAspect"));
    m_aspect->addItem(QStringLiteral("1:1"), QStringLiteral("1:1"));
    m_aspect->addItem(QStringLiteral("16:9"), QStringLiteral("16:9"));
    m_aspect->addItem(QStringLiteral("9:16"), QStringLiteral("9:16"));
    m_aspect->addItem(tr("自定义比例"), QStringLiteral("ratio"));
    m_aspect->addItem(tr("自定义列数"), QStringLiteral("columns"));
    m_aspect->setCurrentIndex(1); // 16:9 default
    m_customAspect = new QLineEdit(QStringLiteral("4:3"), m_layoutControls);
    m_customAspect->setAccessibleName(tr("自定义比例"));
    m_customAspect->setPlaceholderText(QStringLiteral("W:H"));
    m_customAspect->hide();
    m_columns = new QSpinBox(m_layoutControls);
    m_columns->setObjectName(QStringLiteral("libraryStitchColumns"));
    m_columns->setAccessibleName(tr("自定义列数"));
    m_columns->setRange(1, INT_MAX);
    m_columns->setValue(3);
    m_columns->hide();
    laySec->addWidget(layTitle);
    laySec->addWidget(m_aspect);
    laySec->addWidget(m_customAspect);
    laySec->addWidget(m_columns);
    inspLayout->addWidget(m_layoutControls);

    auto *divider = new QFrame(inspector);
    divider->setFixedHeight(1);
    divider->setObjectName("stitchDivider");
    inspLayout->addWidget(divider);

    // Output section
    m_outputControls = new QWidget(inspector);
    auto *outSec = new QVBoxLayout(m_outputControls);
    outSec->setContentsMargins(0, 0, 0, 0);
    outSec->setSpacing(8);
    auto *outTitle = new QLabel(tr("导出"), m_outputControls);
    outTitle->setProperty("cardHeading", true);
    m_format = new QComboBox(m_outputControls);
    m_format->addItem(QStringLiteral("PNG"), QStringLiteral("png"));
    m_format->addItem(QStringLiteral("JPEG"), QStringLiteral("jpg"));
    m_format->addItem(QStringLiteral("WebP"), QStringLiteral("webp"));
    m_format->addItem(QStringLiteral("TIFF"), QStringLiteral("tiff"));

    auto *pngRow = new QHBoxLayout;
    m_pngLabel = new QLabel(tr("压缩级别"), m_outputControls);
    m_pngLabel->setProperty("muted", true);
    m_pngLevel = new QSpinBox(m_outputControls);
    m_pngLevel->setAccessibleName(tr("压缩级别"));
    m_pngLevel->setRange(1, 9);
    m_pngLevel->setValue(6);
    pngRow->addWidget(m_pngLabel, 1);
    pngRow->addWidget(m_pngLevel);

    auto *qRow = new QHBoxLayout;
    m_qualityLabel = new QLabel(tr("质量"), m_outputControls);
    m_qualityLabel->setProperty("muted", true);
    m_quality = new QSpinBox(m_outputControls);
    m_quality->setAccessibleName(tr("质量"));
    m_quality->setRange(1, 100);
    m_quality->setValue(100);
    qRow->addWidget(m_qualityLabel, 1);
    qRow->addWidget(m_quality);

    auto *threadRow = new QHBoxLayout;
    auto *threadLabel = new QLabel(tr("线程上限"), m_outputControls);
    threadLabel->setProperty("muted", true);
    m_threads = new QSpinBox(m_outputControls);
    m_threads->setObjectName(QStringLiteral("libraryStitchThreads"));
    m_threads->setAccessibleName(threadLabel->text());
    m_threads->setRange(0, 256);
    m_threads->setSpecialValueText(tr("自动"));
    threadRow->addWidget(threadLabel, 1);
    threadRow->addWidget(m_threads);

    m_thumbnail = new QCheckBox(tr("保存结果预览图"), m_outputControls);
    m_thumbnail->setObjectName(QStringLiteral("libraryStitchThumbnail"));

    outSec->addWidget(outTitle);
    outSec->addWidget(m_format);
    outSec->addLayout(pngRow);
    outSec->addLayout(qRow);
    outSec->addLayout(threadRow);
    outSec->addWidget(m_thumbnail);
    inspLayout->addWidget(m_outputControls);

    inspLayout->addStretch(1);

    m_message = new QLabel(inspector);
    m_message->setTextFormat(Qt::PlainText);
    m_message->setWordWrap(true);
    m_message->setProperty("muted", true);
    inspLayout->addWidget(m_message);

    m_progress = new QProgressBar(inspector);
    m_progress->hide();
    inspLayout->addWidget(m_progress);

    m_exportButton = new QPushButton(tr("导出拼接图…"), inspector);
    m_exportButton->setObjectName(QStringLiteral("libraryStitchExport"));
    m_exportButton->setProperty("primary", true);
    m_exportButton->setMinimumHeight(32);
    m_exportButton->setAutoDefault(false);
    m_exportButton->setEnabled(false);
    inspLayout->addWidget(m_exportButton);

    root->addWidget(inspector);

    // Timers & Connections
    m_layoutDelay.setSingleShot(true);
    m_layoutDelay.setInterval(120);
    m_previewDelay.setSingleShot(true);
    m_previewDelay.setInterval(90);

    connect(&m_layoutDelay, &QTimer::timeout, this, &LibraryStitchWidget::loadLayout);
    connect(&m_previewDelay, &QTimer::timeout, this, &LibraryStitchWidget::loadPreview);
    connect(m_aspect, &QComboBox::currentIndexChanged, this, &LibraryStitchWidget::queueLayout);
    connect(m_customAspect, &QLineEdit::textChanged, this, &LibraryStitchWidget::queueLayout);
    connect(m_columns, &QSpinBox::valueChanged, this, &LibraryStitchWidget::queueLayout);
    connect(m_format, &QComboBox::currentIndexChanged, this, &LibraryStitchWidget::updateFormat);

    connect(fitBtn, &QPushButton::clicked, m_view, &ImagePreviewView::fitImage);
    connect(actualBtn, &QPushButton::clicked, m_view, &ImagePreviewView::actualSize);
    connect(m_popoutButton, &QToolButton::clicked, this, &LibraryStitchWidget::openPopoutWindow);
    connect(m_view, &ImagePreviewView::zoomChanged, this, [this](qreal scale)
    {
        updateZoomLabel(scale);
        m_previewDelay.start();
    });
    connect(m_view->horizontalScrollBar(), &QScrollBar::valueChanged, this, [this] { m_previewDelay.start(); });
    connect(m_view->verticalScrollBar(), &QScrollBar::valueChanged, this, [this] { m_previewDelay.start(); });
    connect(m_exportButton, &QPushButton::clicked, this, [this]
    {
        if (m_exportTask)
        {
            cancelExport();
        }
        else
        {
            exportImage();
        }
    });
    updateFormat();
}

LibraryStitchWidget::~LibraryStitchWidget()
{
    m_tasks.cancel(m_layoutTask);
    m_tasks.cancel(m_previewTask);
    m_tasks.cancel(m_exportTask);
}
