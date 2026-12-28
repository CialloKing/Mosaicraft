#include "LibraryCardWidget.h"
#include "app/DesktopTheme.h"
#include "LibraryIcons.h"

#include <QContextMenuEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QStyle>
#include <QVBoxLayout>

StitchThumbCanvas::StitchThumbCanvas(QWidget *parent)
    : QWidget(parent)
{
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

void StitchThumbCanvas::setPixmap(const QPixmap &pixmap)
{
    m_pixmap = pixmap;
    update();
}

void StitchThumbCanvas::setUnavailable(bool unavailable)
{
    m_unavailable = unavailable;
    update();
}

void StitchThumbCanvas::setInteractive(bool interactive)
{
    m_interactive = interactive;
    setCursor(interactive ? Qt::PointingHandCursor : Qt::ArrowCursor);
}

void StitchThumbCanvas::setTopCornerRadius(qreal radius)
{
    m_topRadius = radius;
    update();
}

void StitchThumbCanvas::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);
    const QRectF r = rect();
    if (m_topRadius > 0.0)
    {
        QPainterPath clip;
        const qreal rad = qMin(m_topRadius, qMin(r.width(), r.height()) * 0.5);
        clip.moveTo(r.left(), r.bottom());
        clip.lineTo(r.left(), r.top() + rad);
        clip.quadTo(r.left(), r.top(), r.left() + rad, r.top());
        clip.lineTo(r.right() - rad, r.top());
        clip.quadTo(r.right(), r.top(), r.right(), r.top() + rad);
        clip.lineTo(r.right(), r.bottom());
        clip.closeSubpath();
        p.setClipPath(clip);
    }
    const auto &scheme = desktopTheme().scheme();
    p.fillRect(r, scheme.well);
    if (!m_pixmap.isNull())
    {
        const QSizeF src = m_pixmap.deviceIndependentSize();
        if (src.width() > 0 && src.height() > 0)
        {
            const qreal scale = qMax(r.width() / src.width(), r.height() / src.height());
            const QSizeF drawSize = src * scale;
            const QRectF target(r.center().x() - drawSize.width() * 0.5,
                                r.center().y() - drawSize.height() * 0.5,
                                drawSize.width(), drawSize.height());
            p.drawPixmap(target, m_pixmap, QRectF(QPointF(0, 0), m_pixmap.size()));
        }
    }
    else if (m_unavailable)
    {
        QPen dashPen(scheme.border, 1.0, Qt::DashLine);
        dashPen.setDashPattern({4.0, 3.0});
        p.setPen(dashPen);
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(r.adjusted(5.5, 5.5, -5.5, -5.5), 4, 4);
        if (r.width() >= 60.0)
        {
            p.setPen(scheme.muted);
            QFont f = font();
            f.setPixelSize(12);
            p.setFont(f);
            p.drawText(r, Qt::AlignCenter, tr("不可用"));
        }
    }
    else
    {
        // Subtle neutral mosaic placeholder grid while async thumbnail renders.
        constexpr int cols = 12, rows = 6;
        const qreal cw = r.width() / cols;
        const qreal ch = r.height() / rows;
        for (int row = 0; row < rows; ++row)
        {
            for (int col = 0; col < cols; ++col)
            {
                const int v = scheme.well.lightness() + ((row * 7 + col * 11) % 16);
                p.fillRect(QRectF(col * cw, row * ch, cw - 0.5, ch - 0.5), QColor(v, v, v));
            }
        }
    }
    if (m_interactive && m_hovered && !m_unavailable)
    {
        p.fillRect(r, QColor(255, 255, 255, 18));
    }
}

void StitchThumbCanvas::mouseReleaseEvent(QMouseEvent *event)
{
    if (m_interactive && event->button() == Qt::LeftButton && rect().contains(event->pos()))
    {
        Q_EMIT clicked();
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

void StitchThumbCanvas::enterEvent(QEnterEvent *event)
{
    m_hovered = true;
    if (m_interactive)
    {
        update();
    }
    QWidget::enterEvent(event);
}

void StitchThumbCanvas::leaveEvent(QEvent *event)
{
    m_hovered = false;
    if (m_interactive)
    {
        update();
    }
    QWidget::leaveEvent(event);
}

LibraryCardWidget::LibraryCardWidget(QWidget *parent)
    : QFrame(parent)
{
    setObjectName(QStringLiteral("libraryCard"));
    setFrameShape(QFrame::NoFrame);
    setCursor(Qt::PointingHandCursor);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(1, 1, 1, 1);
    root->setSpacing(0);

    m_thumb = new StitchThumbCanvas(this);
    m_thumb->setFixedHeight(144);
    root->addWidget(m_thumb);

    auto *thumbDivider = new QFrame(this);
    thumbDivider->setObjectName(QStringLiteral("cardDivider"));
    thumbDivider->setFixedHeight(1);
    root->addWidget(thumbDivider);

    auto *body = new QWidget(this);
    auto *bodyLayout = new QVBoxLayout(body);
    bodyLayout->setContentsMargins(10, 8, 10, 6);
    bodyLayout->setSpacing(4);

    // Row 1: Name + Type Badge
    auto *row1 = new QHBoxLayout;
    row1->setContentsMargins(0, 0, 0, 0);
    row1->setSpacing(6);
    m_name = new QLabel(body);
    m_name->setObjectName(QStringLiteral("cardName"));
    m_name->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_typeBadge = new QLabel(body);
    m_typeBadge->setObjectName(QStringLiteral("cardTypeBadge"));
    m_typeBadge->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    row1->addWidget(m_name, 1);
    row1->addWidget(m_typeBadge);
    bodyLayout->addLayout(row1);

    // Row 2: Full-width specs (Dimension, Count, Size - completely untruncated!)
    m_meta = new QLabel(body);
    m_meta->setObjectName(QStringLiteral("cardMeta"));
    m_meta->setWordWrap(false);
    bodyLayout->addWidget(m_meta);

    auto *footerDivider = new QFrame(body);
    footerDivider->setObjectName(QStringLiteral("cardSubDivider"));
    footerDivider->setFixedHeight(1);
    bodyLayout->addWidget(footerDivider);

    // Row 3: Status (left) + 4 Per-Card Icon Actions (right)
    auto *row3 = new QHBoxLayout;
    row3->setContentsMargins(0, 2, 0, 0);
    row3->setSpacing(4);
    m_statusDot = new QLabel(body);
    m_statusDot->setObjectName(QStringLiteral("cardStatusDot"));
    m_statusText = new QLabel(body);
    m_statusText->setObjectName(QStringLiteral("cardStatusText"));
    row3->addWidget(m_statusDot);
    row3->addWidget(m_statusText);
    row3->addStretch(1);

    const auto makeActionBtn = [&](const QString &name)
    {
        auto *btn = new QToolButton(body);
        btn->setObjectName(name);
        btn->setProperty("cardAction", true);
        btn->setAutoRaise(true);
        btn->setFocusPolicy(Qt::NoFocus);
        btn->setIconSize(QSize(15, 15));
        btn->setFixedSize(24, 24);
        btn->setCursor(Qt::PointingHandCursor);
        row3->addWidget(btn);
        return btn;
    };
    m_pinButton = makeActionBtn(QStringLiteral("cardPinButton"));
    m_primaryButton = makeActionBtn(QStringLiteral("cardPrimaryButton"));
    m_folderButton = makeActionBtn(QStringLiteral("cardFolderButton"));
    m_settingsButton = makeActionBtn(QStringLiteral("cardSettingsButton"));

    connect(&desktopTheme(), &DesktopTheme::changed, this, &LibraryCardWidget::updateIcons);
    m_folderButton->setToolTip(tr("打开目录"));
    m_settingsButton->setToolTip(tr("图库设置"));

    bodyLayout->addLayout(row3);
    root->addWidget(body);

    connect(m_pinButton, &QToolButton::clicked, this, [this] { Q_EMIT setDefaultRequested(m_id); });
    connect(m_primaryButton, &QToolButton::clicked, this, [this] { Q_EMIT primaryActionRequested(m_id); });
    connect(m_folderButton, &QToolButton::clicked, this, [this] { Q_EMIT openDirRequested(m_id); });
    connect(m_settingsButton, &QToolButton::clicked, this, [this] { Q_EMIT settingsRequested(m_id); });
}

void LibraryCardWidget::updateIcons()
{
    m_folderButton->setIcon(library_icons::folder());
    m_settingsButton->setIcon(library_icons::gear());
    m_pinButton->setIcon(library_icons::pin(m_default));
    m_primaryButton->setIcon(m_managed ? library_icons::sync() : library_icons::append());
}

void LibraryCardWidget::setData(const LibraryCardData &data)
{
    m_id = data.id;
    setProperty("selected", data.selected);
    style()->unpolish(this);
    style()->polish(this);

    m_thumb->setUnavailable(!data.available);
    m_thumb->setPixmap(data.thumbnail);

    m_name->setText(data.name);
    m_name->setToolTip(data.toolTip);
    m_typeBadge->setText(data.managed ? tr("托管") : tr("独立"));
    m_meta->setText(data.metaText);
    m_meta->setToolTip(data.metaText);

    m_statusDot->setText(data.statusTone == 2 ? QStringLiteral("▲") : QStringLiteral("●"));
    DesktopTheme::setTone(m_statusDot, data.statusTone == 1 ? "success" :
                          data.statusTone == 2 ? "warning" : data.statusTone == 3 ? "danger" : "muted");
    m_statusText->setText(data.statusText);

    if (m_pinButton->icon().isNull() || m_default != data.isDefault || m_managed != data.managed)
    {
        m_default = data.isDefault;
        m_managed = data.managed;
        updateIcons();
    }
    m_pinButton->setToolTip(data.isDefault ? tr("默认图库") : tr("设为默认"));
    m_pinButton->setEnabled(!data.busy && (data.isDefault || data.canSetDefault));

    m_primaryButton->setToolTip(data.managed ? tr("同步来源") : tr("追加素材…"));
    m_primaryButton->setEnabled(!data.busy && data.canPrimaryOp);

    m_folderButton->setEnabled(!data.busy && data.canOpenDir);
    m_settingsButton->setEnabled(!data.busy);

    setToolTip(data.toolTip);
}

void LibraryCardWidget::setThumbnail(const QPixmap &pixmap)
{
    m_thumb->setPixmap(pixmap);
}

void LibraryCardWidget::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton)
    {
        Q_EMIT selected(m_id);
        event->accept();
        return;
    }
    QFrame::mousePressEvent(event);
}

void LibraryCardWidget::contextMenuEvent(QContextMenuEvent *event)
{
    Q_EMIT selected(m_id);
    Q_EMIT contextMenuRequested(m_id, event->globalPos());
    event->accept();
}

MiniLibraryButton::MiniLibraryButton(QWidget *parent)
    : QToolButton(parent)
{
    setFixedSize(28, 28);
    setCursor(Qt::PointingHandCursor);
    setFocusPolicy(Qt::NoFocus);
    connect(this, &QToolButton::clicked, this, [this] { Q_EMIT selected(m_id); });
}

void MiniLibraryButton::setData(const LibraryCardData &data)
{
    m_id = data.id;
    m_pixmap = data.thumbnail;
    m_selected = data.selected;
    m_unavailable = !data.available;
    m_statusTone = data.statusTone;
    setToolTip(QStringLiteral("%1\n%2").arg(data.name, data.metaText));
    update();
}

void MiniLibraryButton::setThumbnail(const QPixmap &pixmap)
{
    m_pixmap = pixmap;
    update();
}

void MiniLibraryButton::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);
    const QRectF r = rect().adjusted(1.5, 1.5, -1.5, -1.5);
    QPainterPath clip;
    clip.addRoundedRect(r, 5, 5);
    p.save();
    p.setClipPath(clip);
    const auto &scheme = desktopTheme().scheme();
    p.fillRect(r, scheme.well);
    if (!m_pixmap.isNull())
    {
        const QSizeF src = m_pixmap.deviceIndependentSize();
        const qreal scale = qMax(r.width() / src.width(), r.height() / src.height());
        const QSizeF drawSize = src * scale;
        const QRectF target(r.center().x() - drawSize.width() * 0.5,
                            r.center().y() - drawSize.height() * 0.5,
                            drawSize.width(), drawSize.height());
        p.drawPixmap(target, m_pixmap, QRectF(QPointF(0, 0), m_pixmap.size()));
    }
    else if (m_unavailable)
    {
        p.setPen(scheme.danger());
        p.drawLine(r.topLeft() + QPointF(7, 7), r.bottomRight() - QPointF(7, 7));
        p.drawLine(r.topRight() + QPointF(-7, 7), r.bottomLeft() + QPointF(7, -7));
    }
    else
    {
        constexpr int n = 4;
        const qreal cw = r.width() / n;
        const qreal ch = r.height() / n;
        for (int row = 0; row < n; ++row)
        {
            for (int col = 0; col < n; ++col)
            {
                const int v = scheme.well.lightness() + ((row * 9 + col * 13) % 24);
                p.fillRect(QRectF(r.left() + col * cw, r.top() + row * ch, cw, ch), QColor(v, v, v));
            }
        }
    }
    p.restore();

    const QColor border = m_selected ? desktopTheme().outline()
        : underMouse() ? scheme.muted
        : scheme.border;
    p.setPen(QPen(border, m_selected ? 2.0 : 1.0));
    p.setBrush(Qt::NoBrush);
    p.drawRoundedRect(r, 5, 5);

    if (m_statusTone == 2 || m_statusTone == 3)
    {
        p.setPen(QPen(scheme.well, 1.2));
        p.setBrush(m_statusTone == 3 ? scheme.danger() : scheme.warning());
        p.drawEllipse(QPointF(r.right() - 4, r.bottom() - 4), 3.5, 3.5);
    }
}

void MiniLibraryButton::contextMenuEvent(QContextMenuEvent *event)
{
    Q_EMIT selected(m_id);
    Q_EMIT contextMenuRequested(m_id, event->globalPos());
    event->accept();
}
