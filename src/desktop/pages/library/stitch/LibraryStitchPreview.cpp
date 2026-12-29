#include "LibraryStitchWidget.h"
#include "StitchCanvasItem.h"
#include "canvas/ImagePreviewView.h"

#include <QCheckBox>
#include <QComboBox>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QRectF>
#include <QScrollBar>
#include <QSpinBox>
#include <QString>
#include <QStringLiteral>
#include <QToolButton>

#include <algorithm>
#include <cmath>
#include <utility>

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
