#include "LibraryStitchWidget.h"
#include "StitchCanvasItem.h"
#include "canvas/ImagePreviewView.h"

#include <QCoreApplication>
#include <QDialog>
#include <QFrame>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QRectF>
#include <QScrollBar>
#include <QString>
#include <QStringLiteral>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <utility>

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

        auto *root = new QVBoxLayout(this);
        root->setContentsMargins(0, 0, 0, 0);
        root->setSpacing(0);

        auto *bar = new QFrame(this);
        bar->setObjectName("stitchTopBar");
        auto *barLayout = new QHBoxLayout(bar);
        barLayout->setContentsMargins(12, 6, 12, 6);
        barLayout->setSpacing(8);

        auto *meta = new QLabel(tr("%L1 张 · %L2 × %L3 · %L4 × %L5 px")
            .arg(m_layout->ordered.size()).arg(m_layout->columns).arg(m_layout->rows)
            .arg(m_layout->width()).arg(m_layout->height()), bar);
        meta->setProperty("muted", true);
        m_zoom = new QLabel(QStringLiteral("—"), bar);
        m_zoom->setObjectName("stitchZoom");
        auto *fit = new QPushButton(tr("适合"), bar);
        auto *actual = new QPushButton(QStringLiteral("1:1"), bar);
        barLayout->addWidget(meta, 1);
        barLayout->addWidget(m_zoom);
        barLayout->addWidget(fit);
        barLayout->addWidget(actual);
        root->addWidget(bar);

        m_view = new ImagePreviewView(this);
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

void LibraryStitchWidget::openPopoutWindow()
{
    if (!m_layout)
    {
        return;
    }
    const QImage initial = m_canvas ? m_canvas->overview : QImage{};
    (new StitchPopoutDialog(window(), m_tasks, m_libraryName, m_layout, initial))->show();
}
