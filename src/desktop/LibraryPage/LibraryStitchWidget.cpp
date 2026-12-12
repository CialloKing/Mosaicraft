#include "LibraryStitchWidget.h"
#include "ExportPage/ImagePreviewView.h"
#include "LibraryIcons.h"
#include "core/UnicodeIO.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QGraphicsItem>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPainter>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollBar>
#include <QSpinBox>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <climits>
#include <cmath>

class StitchCanvasItem final : public QGraphicsItem
{
public:
    StitchCanvasItem(int width, int height) : m_bounds(0, 0, width, height) {}

    QRectF boundingRect() const override { return m_bounds; }

    void paint(QPainter *painter, const QStyleOptionGraphicsItem *, QWidget *) override
    {
        painter->setRenderHint(QPainter::SmoothPixmapTransform);
        painter->fillRect(m_bounds, QColor(mosaicraft::kLibraryStitchBackground,
                                           mosaicraft::kLibraryStitchBackground,
                                           mosaicraft::kLibraryStitchBackground));
        if (!overview.isNull())
        {
            painter->drawImage(m_bounds, overview);
        }
        if (!detail.isNull())
        {
            painter->drawImage(detailBounds, detail);
        }
    }

    QImage overview;
    QImage detail;
    QRectF detailBounds;

private:
    QRectF m_bounds;
};

namespace
{
class StitchPopoutDialog final : public QDialog
{
    Q_DECLARE_TR_FUNCTIONS(StitchPopoutDialog)

public:
    StitchPopoutDialog(QWidget *parent, DesktopTasks &tasks, const QString &title,
                       std::shared_ptr<const mosaicraft::LibraryStitchLayout> layout, const QImage &initialOverview)
        : QDialog(parent, Qt::Window), m_tasks(tasks), m_layout(std::move(layout))
    {
        setAttribute(Qt::WA_DeleteOnClose);
        setObjectName(QStringLiteral("libraryStitchPopoutDialog"));
        setWindowTitle(tr("%1 · 拼接预览").arg(title));
        resize(1120, 740);
        setStyleSheet(QStringLiteral("QDialog { background: #1e1e1e; }"));

        auto *root = new QVBoxLayout(this);
        root->setContentsMargins(0, 0, 0, 0);
        root->setSpacing(0);

        auto *bar = new QFrame(this);
        bar->setStyleSheet(QStringLiteral("QFrame { background: #232323; border-bottom: 1px solid #383838; }"));
        auto *barLayout = new QHBoxLayout(bar);
        barLayout->setContentsMargins(12, 6, 12, 6);
        barLayout->setSpacing(8);

        auto *meta = new QLabel(tr("%L1 张 · %L2 × %L3 · %L4 × %L5 px")
            .arg(m_layout->ordered.size()).arg(m_layout->columns).arg(m_layout->rows)
            .arg(m_layout->width()).arg(m_layout->height()), bar);
        meta->setStyleSheet(QStringLiteral("color: #9a9a9a; border: 0;"));
        m_zoom = new QLabel(QStringLiteral("—"), bar);
        m_zoom->setStyleSheet(QStringLiteral("color: #9a9a9a; font-family: Consolas, \"Cascadia Mono\", monospace; padding: 3px 8px; background: #1e1e1e; border: 1px solid #383838; border-radius: 5px;"));
        auto *fit = new QPushButton(tr("适合"), bar);
        auto *actual = new QPushButton(QStringLiteral("1:1"), bar);
        barLayout->addWidget(meta, 1);
        barLayout->addWidget(m_zoom);
        barLayout->addWidget(fit);
        barLayout->addWidget(actual);
        root->addWidget(bar);

        m_view = new ImagePreviewView(this);
        m_view->setStyleSheet(QStringLiteral("QGraphicsView { background: #232323; border: 0; }"));
        root->addWidget(m_view, 1);

        m_canvas = new StitchCanvasItem(m_layout->width(), m_layout->height());
        m_canvas->overview = initialOverview;
        m_view->setCanvasItem(m_canvas);

        m_delay.setSingleShot(true);
        m_delay.setInterval(100);
        connect(&m_delay, &QTimer::timeout, this, &StitchPopoutDialog::loadPreview);
        connect(fit, &QPushButton::clicked, m_view, &ImagePreviewView::fitImage);
        connect(actual, &QPushButton::clicked, m_view, &ImagePreviewView::actualSize);
        connect(m_view, &ImagePreviewView::zoomChanged, this, [this](qreal scale)
        {
            m_zoom->setText(QStringLiteral("%1%").arg(qMax(1, qRound(scale * 100.0))));
            m_delay.start();
        });
        connect(m_view->horizontalScrollBar(), &QScrollBar::valueChanged, this, [this] { m_delay.start(); });
        connect(m_view->verticalScrollBar(), &QScrollBar::valueChanged, this, [this] { m_delay.start(); });
        connect(this, &QDialog::finished, this, [this] { m_tasks.cancel(m_previewTask); });
        m_delay.start();
    }

private:
    void loadPreview()
    {
        if (!m_canvas || !m_layout)
        {
            return;
        }
        const auto scale = m_view->transform().m11();
        const bool overview = scale * std::max(m_layout->width(), m_layout->height()) <= 1500;
        if (overview && !m_canvas->overview.isNull())
        {
            return;
        }
        cv::Rect region(0, 0, m_layout->columns, m_layout->rows);
        if (!overview)
        {
            const auto visible = m_view->mapToScene(m_view->viewport()->rect()).boundingRect().intersected(m_canvas->boundingRect());
            if (visible.isEmpty())
            {
                return;
            }
            const int left = static_cast<int>(visible.left() / m_layout->tileWidth);
            const int top = static_cast<int>(visible.top() / m_layout->tileHeight);
            const int right = static_cast<int>(std::ceil(visible.right() / m_layout->tileWidth));
            const int bottom = static_cast<int>(std::ceil(visible.bottom() / m_layout->tileHeight));
            region = cv::Rect(left, top, right - left, bottom - top);
        }
        if ((m_previewTask && region == m_lastCells) || (!overview && region == m_detailCells))
        {
            return;
        }
        m_tasks.cancel(m_previewTask);
        m_lastCells = region;
        const auto value = m_layout;
        const auto pixels = std::make_shared<cv::Mat>();
        const QPointer<StitchPopoutDialog> self(this);
        m_previewTask = m_tasks.submit([value, pixels, region, overview](auto &, auto &runtime)
        {
            *pixels = mosaicraft::renderLibraryStitchPreview(*value, region, overview ? 1600 : 2000, &runtime);
            return mosaicraft::ServiceResult::success();
        }, [self, region, overview, pixels](quint64 id, DesktopTaskResult result)
        {
            if (!self || self->m_previewTask != id)
            {
                return;
            }
            self->m_previewTask = 0;
            if (!std::get<mosaicraft::ServiceResult>(result).ok || pixels->empty())
            {
                return;
            }
            auto image = QImage(pixels->data, pixels->cols, pixels->rows, pixels->step, QImage::Format_BGR888).copy();
            if (overview)
            {
                self->m_canvas->overview = std::move(image);
            }
            else
            {
                self->m_detailCells = region;
                self->m_canvas->detail = std::move(image);
                self->m_canvas->detailBounds = QRectF(region.x * self->m_layout->tileWidth,
                                                      region.y * self->m_layout->tileHeight,
                                                      region.width * self->m_layout->tileWidth,
                                                      region.height * self->m_layout->tileHeight);
            }
            self->m_canvas->update();
        }, {}, {}, true);
    }

    DesktopTasks &m_tasks;
    std::shared_ptr<const mosaicraft::LibraryStitchLayout> m_layout;
    ImagePreviewView *m_view = nullptr;
    StitchCanvasItem *m_canvas = nullptr;
    QLabel *m_zoom = nullptr;
    QTimer m_delay;
    quint64 m_previewTask = 0;
    cv::Rect m_lastCells;
    cv::Rect m_detailCells;
};
} // namespace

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
    topBar->setStyleSheet(QStringLiteral("QFrame#stitchTopBar { background: #282828; border: 0; border-bottom: 1px solid #383838; }"));
    auto *topBarLayout = new QHBoxLayout(topBar);
    topBarLayout->setContentsMargins(12, 6, 12, 6);
    topBarLayout->setSpacing(6);

    m_info = new QLabel(topBar);
    m_info->setStyleSheet(QStringLiteral("color: #9a9a9a; font-size: 12px; border: 0;"));
    m_zoomLabel = new QLabel(QStringLiteral("—"), topBar);
    m_zoomLabel->setStyleSheet(QStringLiteral("color: #9a9a9a; font-family: Consolas, \"Cascadia Mono\", monospace; font-size: 12px; padding: 3px 8px; background: #1e1e1e; border: 1px solid #383838; border-radius: 5px;"));
    auto *fitBtn = new QPushButton(tr("适合"), topBar);
    fitBtn->setAutoDefault(false);
    auto *actualBtn = new QPushButton(QStringLiteral("1:1"), topBar);
    actualBtn->setAutoDefault(false);
    actualBtn->setToolTip(tr("按实际像素显示"));
    m_popoutButton = new QToolButton(topBar);
    m_popoutButton->setObjectName(QStringLiteral("libraryStitchPopout"));
    m_popoutButton->setIcon(library_icons::popout());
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
    m_view->setStyleSheet(QStringLiteral("QGraphicsView { background: #232323; border: 0; }"));
    canvasLayout->addWidget(m_view, 1);
    root->addWidget(canvasPane, 1);

    // Right: Compact 232px Inspector
    auto *inspector = new QFrame(this);
    inspector->setFixedWidth(232);
    inspector->setStyleSheet(QStringLiteral("QFrame#stitchInspector { background: #282828; border: 0; border-left: 1px solid #383838; }"));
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
    divider->setStyleSheet(QStringLiteral("background: #383838; border: 0;"));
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

void LibraryStitchWidget::setLibrary(const QString &name, const QString &database, bool active)
{
    m_libraryName = name;
    m_active = active;
    if (m_database != database)
    {
        invalidate();
        m_database = database;
        m_needsLoad = !m_database.isEmpty();
    }
    if (m_active && m_needsLoad)
    {
        queueLayout();
    }
}

void LibraryStitchWidget::setActive(bool active)
{
    m_active = active;
    if (m_active && m_needsLoad && !m_database.isEmpty())
    {
        queueLayout();
    }
}

void LibraryStitchWidget::invalidate()
{
    m_layoutDelay.stop();
    m_previewDelay.stop();
    m_tasks.cancel(m_layoutTask);
    m_tasks.cancel(m_previewTask);
    m_layoutTask = m_previewTask = 0;
    m_layout.reset();
    m_lastCells = m_detailCells = {};
    m_canvas = nullptr;
    m_view->setCanvasItem(nullptr);
    m_info->clear();
    m_zoomLabel->setText(QStringLiteral("—"));
    m_message->clear();
    m_exportButton->setEnabled(false);
    m_popoutButton->setEnabled(false);
    m_needsLoad = !m_database.isEmpty();
}

void LibraryStitchWidget::cancelExport()
{
    if (m_exportTask)
    {
        m_tasks.cancel(m_exportTask);
        m_exportButton->setEnabled(false);
        m_message->setText(tr("正在取消导出…"));
    }
}

mosaicraft::LibraryStitchOptions LibraryStitchWidget::currentOptions() const
{
    const auto mode = m_aspect->currentData().toString();
    if (mode == QStringLiteral("columns"))
    {
        return {{}, m_columns->value()};
    }
    const auto value = mode == QStringLiteral("ratio") ? m_customAspect->text().trimmed() : mode;
    return {(value.isEmpty() ? QStringLiteral("invalid") : value).toStdString(), 0};
}

void LibraryStitchWidget::queueLayout()
{
    const auto mode = m_aspect->currentData().toString();
    m_columns->setVisible(mode == QStringLiteral("columns"));
    m_customAspect->setVisible(mode == QStringLiteral("ratio"));
    m_tasks.cancel(m_layoutTask);
    m_tasks.cancel(m_previewTask);
    m_layoutTask = m_previewTask = 0;
    m_layout.reset();
    m_lastCells = m_detailCells = {};
    m_canvas = nullptr;
    m_view->setCanvasItem(nullptr);
    m_exportButton->setEnabled(false);
    m_popoutButton->setEnabled(false);
    if (m_database.isEmpty())
    {
        m_info->clear();
        m_message->clear();
        m_needsLoad = false;
        return;
    }
    if (!m_active)
    {
        m_needsLoad = true;
        return;
    }
    m_needsLoad = false;
    m_info->setText(tr("正在规划拼接布局…"));
    m_message->clear();
    m_layoutDelay.start();
}

void LibraryStitchWidget::loadLayout()
{
    if (m_database.isEmpty())
    {
        return;
    }
    const auto path = m_database.toStdString();
    const auto chosen = currentOptions();
    const auto value = std::make_shared<mosaicraft::LibraryStitchLayout>();
    const QPointer<LibraryStitchWidget> self(this);
    m_layoutTask = m_tasks.submit([path, chosen, value](auto &, auto &)
    {
        return mosaicraft::planLibraryStitch(path, chosen, *value);
    }, [self, value](quint64 id, DesktopTaskResult result)
    {
        if (!self || self->m_layoutTask != id)
        {
            return;
        }
        self->m_layoutTask = 0;
        self->layoutUpdated(value, std::get<mosaicraft::ServiceResult>(result));
    }, {}, {}, true);
}

void LibraryStitchWidget::layoutUpdated(const std::shared_ptr<mosaicraft::LibraryStitchLayout> &value,
                                        const mosaicraft::ServiceResult &result)
{
    if (!result.ok)
    {
        m_info->clear();
        m_message->setText(QString::fromStdString(result.message));
        return;
    }
    m_layout = value;
    m_info->setText(tr("%L1 张 · %L2 × %L3 · %L4 × %L5 像素")
        .arg(m_layout->ordered.size()).arg(m_layout->columns).arg(m_layout->rows)
        .arg(m_layout->width()).arg(m_layout->height()));
    m_canvas = new StitchCanvasItem(m_layout->width(), m_layout->height());
    m_view->setCanvasItem(m_canvas);
    updateZoomLabel(m_view->transform().m11());
    m_popoutButton->setEnabled(true);
    updateFormat();
    m_previewDelay.start();
}

void LibraryStitchWidget::loadPreview()
{
    if (!m_canvas || !m_layout || m_exportTask)
    {
        return;
    }
    const auto scale = m_view->transform().m11();
    const bool overview = scale * std::max(m_layout->width(), m_layout->height()) <= 1350;
    if (overview && !m_canvas->overview.isNull())
    {
        return;
    }
    cv::Rect region(0, 0, m_layout->columns, m_layout->rows);
    if (!overview)
    {
        const auto visible = m_view->mapToScene(m_view->viewport()->rect()).boundingRect().intersected(m_canvas->boundingRect());
        if (visible.isEmpty())
        {
            return;
        }
        const int left = static_cast<int>(visible.left() / m_layout->tileWidth);
        const int top = static_cast<int>(visible.top() / m_layout->tileHeight);
        const int right = static_cast<int>(std::ceil(visible.right() / m_layout->tileWidth));
        const int bottom = static_cast<int>(std::ceil(visible.bottom() / m_layout->tileHeight));
        region = cv::Rect(left, top, right - left, bottom - top);
    }
    if ((m_previewTask && region == m_lastCells) || (!overview && region == m_detailCells))
    {
        return;
    }
    m_tasks.cancel(m_previewTask);
    m_lastCells = region;
    const auto value = m_layout;
    const auto pixels = std::make_shared<cv::Mat>();
    const QPointer<LibraryStitchWidget> self(this);
    m_previewTask = m_tasks.submit([value, pixels, region, overview](auto &, auto &runtime)
    {
        *pixels = mosaicraft::renderLibraryStitchPreview(*value, region, overview ? 1200 : 1600, &runtime);
        return mosaicraft::ServiceResult::success();
    }, [self, region, overview, pixels](quint64 id, DesktopTaskResult result)
    {
        if (!self || self->m_previewTask != id)
        {
            return;
        }
        self->m_previewTask = 0;
        if (!std::get<mosaicraft::ServiceResult>(result).ok || pixels->empty())
        {
            return;
        }
        self->showRegion(*pixels, region, overview);
    }, {}, {}, true);
}

void LibraryStitchWidget::showRegion(const cv::Mat &pixels, const cv::Rect &cells, bool overview)
{
    if (!m_canvas || !m_layout)
    {
        return;
    }
    auto image = QImage(pixels.data, pixels.cols, pixels.rows, pixels.step, QImage::Format_BGR888).copy();
    if (overview)
    {
        m_canvas->overview = std::move(image);
    }
    else
    {
        m_detailCells = cells;
        m_canvas->detail = std::move(image);
        m_canvas->detailBounds = QRectF(cells.x * m_layout->tileWidth, cells.y * m_layout->tileHeight,
            cells.width * m_layout->tileWidth, cells.height * m_layout->tileHeight);
    }
    m_canvas->update();
}

void LibraryStitchWidget::updateFormat()
{
    const auto codec = m_format->currentData().toString();
    const bool lossy = codec == QStringLiteral("jpg") || codec == QStringLiteral("webp");
    m_quality->setVisible(lossy);
    m_qualityLabel->setVisible(lossy);
    const bool png = codec == QStringLiteral("png");
    m_pngLevel->setVisible(png);
    m_pngLabel->setVisible(png);
    if (m_layout)
    {
        mosaicraft::detail::OutputPlan plan;
        std::string error;
        m_exportButton->setEnabled(!m_exportTask &&
            mosaicraft::planLibraryStitchOutput(*m_layout, "gallery", codec.toStdString(), plan, error));
        m_message->setText(QString::fromStdString(error));
    }
}

void LibraryStitchWidget::updateZoomLabel(qreal scale)
{
    if (scale > 0.0)
    {
        m_zoomLabel->setText(QStringLiteral("%1%").arg(qMax(1, qRound(scale * 100.0))));
    }
}

void LibraryStitchWidget::exportImage()
{
    if (!m_layout)
    {
        return;
    }
    mosaicraft::LibraryStitchRequest request;
    request.dbPath = m_database.toStdString();
    request.version = m_layout->version;
    request.layout = currentOptions();
    request.format = m_format->currentData().toString().toStdString();
    request.quality = m_quality->value();
    request.pngLevel = m_pngLevel->value();
    request.threads = m_threads->value();
    request.thumbnail = m_thumbnail->isChecked();
    const auto extension = QString::fromStdString(request.format);
    const auto selected = QFileDialog::getSaveFileName(window(), tr("保存图库拼接图"),
        QDir::home().filePath(QStringLiteral("gallery.") + extension),
        QStringLiteral("%1 (*.%2)").arg(m_format->currentText(), extension), nullptr, QFileDialog::DontConfirmOverwrite);
    if (selected.isEmpty())
    {
        return;
    }
    request.outputPath = mosaicraft::detail::outputPathForFormat(selected.toStdString(), request.format);
    const auto target = mosaicraft::u8path(request.outputPath);
    auto preview = target;
    preview.replace_extension();
    preview += "_preview.jpg";
    if (QFileInfo::exists(QString::fromStdString(request.outputPath)) ||
        (request.thumbnail && QFileInfo::exists(QString::fromStdString(mosaicraft::pathToUtf8(preview)))))
    {
        if (QMessageBox::question(window(), tr("导出拼接图"), tr("输出文件已存在。替换现有文件？")) != QMessageBox::Yes)
        {
            return;
        }
        request.overwrite = true;
    }
    m_tasks.cancel(m_previewTask);
    m_previewTask = 0;
    setExporting(true);
    const QPointer<LibraryStitchWidget> self(this);
    m_exportTask = m_tasks.submit([request](auto &, auto &runtime)
    {
        return mosaicraft::exportLibraryStitch(request, runtime);
    }, [self](quint64 id, DesktopTaskResult result)
    {
        if (!self || self->m_exportTask != id)
        {
            return;
        }
        self->m_exportTask = 0;
        self->setExporting(false);
        const auto &status = std::get<mosaicraft::ServiceResult>(result);
        const auto &diagnostic = status.runtime.diagnostic.message;
        self->m_message->setText(status.ok ? tr("已保存拼接图。") :
            QString::fromStdString(diagnostic.empty() ? status.message : diagnostic));
        if (status.runtime.diagnostic.code == "preview_conflict")
        {
            self->queueLayout();
        }
        self->m_previewDelay.start();
    }, [self](quint64 id, const mosaicraft::ProgressSnapshot &update)
    {
        if (self && self->m_exportTask == id)
        {
            const auto percent = update.stagePercent();
            self->m_progress->setRange(0, percent ? 100 : 0);
            self->m_progress->setValue(percent ? qRound(*percent) : 0);
        }
    });
}

void LibraryStitchWidget::setExporting(bool active)
{
    m_layoutControls->setEnabled(!active);
    m_outputControls->setEnabled(!active);
    m_exportButton->setEnabled(true);
    m_exportButton->setText(active ? tr("取消导出") : tr("导出拼接图…"));
    m_progress->setVisible(active);
    m_progress->setRange(0, 0);
    if (active)
    {
        m_message->setText(tr("正在导出图库拼接图…"));
    }
    else
    {
        updateFormat();
    }
}

void LibraryStitchWidget::openPopoutWindow()
{
    if (!m_layout)
    {
        return;
    }
    const QImage initial = m_canvas ? m_canvas->overview : QImage{};
    (new StitchPopoutDialog(window(), m_tasks, m_libraryName, m_layout, initial))->show();
}
