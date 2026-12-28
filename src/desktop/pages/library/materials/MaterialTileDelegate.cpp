#include "MaterialModels.h"
#include "LibraryMaterialsWidget.h"
#include "app/DesktopTheme.h"
#include "pages/library/widgets/LibraryIcons.h"
#include "window/MainWindow.h"

#include <QColor>
#include <QFileInfo>
#include <QFont>
#include <QModelIndex>
#include <QObject>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPixmap>
#include <QPointF>
#include <QRect>
#include <QRectF>
#include <QSize>
#include <QSizeF>
#include <QString>
#include <QStringLiteral>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QStyledItemDelegate>

#include <algorithm>

MaterialTileDelegate::MaterialTileDelegate(QObject *parent)
    : QStyledItemDelegate(parent), m_cache(320), m_searchIcon(library_icons::searchSimilar())
{
}

void MaterialTileDelegate::clearCache()
{ m_cache.clear(); }

QRect MaterialTileDelegate::searchButtonRect(const QRect &itemRect)
{
    return QRect(itemRect.right() - 28, itemRect.top() + 6, 22, 22);
}

QSize MaterialTileDelegate::sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const
{
    return {132, 146};
}

void MaterialTileDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);
    painter->setRenderHint(QPainter::SmoothPixmapTransform, true);

    const QRect r = option.rect.adjusted(2, 2, -2, -2);
    const bool hovered = option.state.testFlag(QStyle::State_MouseOver);
    const bool selected = option.state.testFlag(QStyle::State_Selected);
    const bool anchor = index.data(RoleIsAnchor).toBool();

    const auto &scheme = desktopTheme().scheme();
    QPainterPath cardPath;
    cardPath.addRoundedRect(QRectF(r), 7, 7);
    painter->fillPath(cardPath, scheme.window);

    const QRect thumbRect(r.left() + 1, r.top() + 1, r.width() - 2, r.height() - 29);
    painter->save();
    QPainterPath thumbClip;
    const qreal rad = 6.0;
    thumbClip.moveTo(thumbRect.left(), thumbRect.bottom() + 1);
    thumbClip.lineTo(thumbRect.left(), thumbRect.top() + rad);
    thumbClip.quadTo(thumbRect.left(), thumbRect.top(), thumbRect.left() + rad, thumbRect.top());
    thumbClip.lineTo(thumbRect.right() + 1 - rad, thumbRect.top());
    thumbClip.quadTo(thumbRect.right() + 1, thumbRect.top(), thumbRect.right() + 1, thumbRect.top() + rad);
    thumbClip.lineTo(thumbRect.right() + 1, thumbRect.bottom() + 1);
    thumbClip.closeSubpath();
    painter->setClipPath(thumbClip);
    painter->fillRect(thumbRect, scheme.well);

    const int id = index.data(RoleId).toInt();
    const QString path = index.data(RolePath).toString();
    const bool exists = !path.isEmpty() && QFileInfo::exists(path);
    auto *cached = exists ? m_cache.object(id) : nullptr;
    if (!cached && exists)
    {
        const QPixmap px = loadPreviewImage(path, QSize(160, 160));
        if (!px.isNull())
        {
            m_cache.insert(id, new QPixmap(px));
            cached = m_cache.object(id);
        }
    }
    if (cached && !cached->isNull())
    {
        const QSizeF src = cached->size();
        const qreal scale = qMax(thumbRect.width() / src.width(), thumbRect.height() / src.height());
        const QSizeF drawSize = src * scale;
        const QRectF target(thumbRect.center().x() - drawSize.width() * 0.5,
                            thumbRect.center().y() - drawSize.height() * 0.5,
                            drawSize.width(), drawSize.height());
        painter->drawPixmap(target, *cached, QRectF(QPointF(0, 0), src));
    }
    else if (!exists)
    {
        const QString badge = LibraryMaterialsWidget::tr("缺失");
        QFont bf = option.font;
        bf.setPixelSize(11);
        painter->setFont(bf);
        const QRect fmRect = painter->fontMetrics().boundingRect(badge);
        const QRectF pill(thumbRect.center().x() - fmRect.width() * 0.5 - 7,
                          thumbRect.center().y() - fmRect.height() * 0.5 - 3,
                          fmRect.width() + 14, fmRect.height() + 6);
        painter->setPen(Qt::NoPen);
        painter->setBrush(QColor(0, 0, 0, 165));
        painter->drawRoundedRect(pill, 4, 4);
        painter->setPen(QColor(QStringLiteral("#f0f0f0")));
        painter->drawText(pill, Qt::AlignCenter, badge);
    }
    painter->restore();

    // Footer caption: #ID on left, usage or similarity distance on right
    const QRect footerRect(r.left() + 8, thumbRect.bottom() + 2, r.width() - 16, 25);
    QFont monoFont(QStringLiteral("Consolas"));
    monoFont.setPixelSize(12);
    painter->setFont(monoFont);
    painter->setPen(scheme.text);
    painter->drawText(footerRect, Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("#%1").arg(id));

    QFont f = option.font;
    f.setPixelSize(11);
    painter->setFont(f);

    QString rightText;
    QColor rightColor = scheme.muted;
    if (index.data(RoleHasDistance).toBool())
    {
        const double dist = index.data(RoleDistance).toDouble();
        rightText = anchor ? LibraryMaterialsWidget::tr("参考") : QStringLiteral("%1").arg(dist, 0, 'f', 3);
        if (anchor)
        {
            rightColor = desktopTheme().outline();
        }
    }
    else if (!exists)
    {
        rightText = LibraryMaterialsWidget::tr("缺失");
        rightColor = scheme.danger();
    }
    else
    {
        const int tiles = index.data(RoleTiles).toInt();
        rightText = LibraryMaterialsWidget::tr("%L1 格").arg(tiles);
    }
    if (!rightText.isEmpty())
    {
        painter->setPen(rightColor);
        painter->drawText(footerRect, Qt::AlignRight | Qt::AlignVCenter, rightText);
    }

    // Hover top-right similarity search button
    if (hovered)
    {
        const QRect btn = searchButtonRect(option.rect);
        painter->setPen(Qt::NoPen);
        painter->setBrush(QColor(0, 0, 0, 175));
        painter->drawRoundedRect(QRectF(btn), 4, 4);
        m_searchIcon.paint(painter, btn.adjusted(3, 3, -3, -3));
    }

    const QColor border = anchor ? desktopTheme().outline()
        : selected ? desktopTheme().accent().fill
        : hovered ? scheme.muted
        : scheme.border;
    painter->setPen(QPen(border, anchor ? 2.0 : 1.0));
    painter->setBrush(Qt::NoBrush);
    painter->drawRoundedRect(QRectF(r), 7, 7);
    painter->restore();
}
