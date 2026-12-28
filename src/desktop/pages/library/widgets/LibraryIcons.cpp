#include "LibraryIcons.h"
#include "app/DesktopTheme.h"

#include <QPainter>
#include <QPainterPath>
#include <QPixmap>

#include <cmath>
#include <functional>

namespace library_icons
{
namespace
{
QIcon renderIcon(const std::function<void(QPainter &)> &draw)
{
    QIcon icon;
    for (const int logical : {16, 20})
    {
        for (const int scale : {1, 2})
        {
            QPixmap pixmap(logical * scale, logical * scale);
            pixmap.setDevicePixelRatio(scale);
            pixmap.fill(Qt::transparent);
            QPainter painter(&pixmap);
            painter.setRenderHint(QPainter::Antialiasing, true);
            painter.scale(logical / 24.0, logical / 24.0);
            draw(painter);
            painter.end();
            icon.addPixmap(pixmap);
        }
    }
    return icon;
}
} // namespace

QColor iconColor()
{
    return desktopTheme().scheme().text;
}

QIcon pin(bool active)
{
    const QColor color = active ? desktopTheme().outline() : desktopTheme().scheme().muted;
    return renderIcon([color, active](QPainter &p)
    {
        p.save();
        p.translate(12, 12);
        p.rotate(45);
        p.translate(-12, -12);
        QPen pen(color, 1.85, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(pen);
        p.setBrush(active ? color : Qt::NoBrush);
        QPainterPath head;
        head.moveTo(8.0, 4.0);
        head.lineTo(16.0, 4.0);
        head.lineTo(14.5, 10.5);
        head.lineTo(17.2, 13.8);
        head.lineTo(6.8, 13.8);
        head.lineTo(9.5, 10.5);
        head.closeSubpath();
        p.drawPath(head);
        p.drawLine(QPointF(12.0, 13.8), QPointF(12.0, 21.2));
        p.restore();
    });
}

QIcon pinBadge(const QColor &color)
{
    return renderIcon([color](QPainter &p)
    {
        p.save();
        p.translate(12, 12);
        p.rotate(45);
        p.translate(-12, -12);
        QPen pen(color, 1.9, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(pen);
        p.setBrush(color);
        QPainterPath head;
        head.moveTo(8.0, 4.0);
        head.lineTo(16.0, 4.0);
        head.lineTo(14.5, 10.5);
        head.lineTo(17.2, 13.8);
        head.lineTo(6.8, 13.8);
        head.lineTo(9.5, 10.5);
        head.closeSubpath();
        p.drawPath(head);
        p.drawLine(QPointF(12.0, 13.8), QPointF(12.0, 21.2));
        p.restore();
    });
}

QIcon sync(const QColor &color)
{
    return renderIcon([color](QPainter &p)
    {
        QPen pen(color, 1.9, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(pen);
        p.setBrush(Qt::NoBrush);
        const QRectF arcRect(4.2, 4.2, 15.6, 15.6);
        p.drawArc(arcRect, 30 * 16, 140 * 16);
        p.drawArc(arcRect, 210 * 16, 140 * 16);
        // Top-right arrowhead
        p.drawLine(QPointF(18.6, 5.2), QPointF(18.8, 9.2));
        p.drawLine(QPointF(14.8, 9.0), QPointF(18.8, 9.2));
        // Bottom-left arrowhead
        p.drawLine(QPointF(5.4, 18.8), QPointF(5.2, 14.8));
        p.drawLine(QPointF(9.2, 15.0), QPointF(5.2, 14.8));
    });
}

QIcon append(const QColor &color)
{
    return renderIcon([color](QPainter &p)
    {
        QPen pen(color, 2.2, Qt::SolidLine, Qt::RoundCap);
        p.setPen(pen);
        p.drawLine(QPointF(12.0, 4.5), QPointF(12.0, 19.5));
        p.drawLine(QPointF(4.5, 12.0), QPointF(19.5, 12.0));
    });
}

QIcon folder(const QColor &color)
{
    return renderIcon([color](QPainter &p)
    {
        QPen pen(color, 1.85, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(pen);
        p.setBrush(Qt::NoBrush);
        QPainterPath path;
        path.moveTo(3.5, 6.2);
        path.quadTo(3.5, 4.8, 4.9, 4.8);
        path.lineTo(9.4, 4.8);
        path.lineTo(11.4, 7.2);
        path.lineTo(19.1, 7.2);
        path.quadTo(20.5, 7.2, 20.5, 8.6);
        path.lineTo(20.5, 17.8);
        path.quadTo(20.5, 19.2, 19.1, 19.2);
        path.lineTo(4.9, 19.2);
        path.quadTo(3.5, 19.2, 3.5, 17.8);
        path.closeSubpath();
        p.drawPath(path);
    });
}

QIcon gear(const QColor &color)
{
    return renderIcon([color](QPainter &p)
    {
        p.setPen(Qt::NoPen);
        p.setBrush(color);
        QPainterPath path;
        constexpr int teeth = 8;
        constexpr double rOuter = 9.4;
        constexpr double rInner = 6.9;
        constexpr double pi = 3.14159265358979323846;
        for (int i = 0; i < teeth; ++i)
        {
            const double a0 = (i * 2.0 * pi) / teeth - 0.19;
            const double a1 = (i * 2.0 * pi) / teeth + 0.19;
            const double a2 = ((i + 0.5) * 2.0 * pi) / teeth - 0.17;
            const double a3 = ((i + 0.5) * 2.0 * pi) / teeth + 0.17;
            const QPointF p0(12 + rOuter * std::cos(a0), 12 + rOuter * std::sin(a0));
            const QPointF p1(12 + rOuter * std::cos(a1), 12 + rOuter * std::sin(a1));
            const QPointF p2(12 + rInner * std::cos(a2), 12 + rInner * std::sin(a2));
            const QPointF p3(12 + rInner * std::cos(a3), 12 + rInner * std::sin(a3));
            if (i == 0)
            {
                path.moveTo(p0);
            }
            else
            {
                path.lineTo(p0);
            }
            path.lineTo(p1);
            path.lineTo(p2);
            path.lineTo(p3);
        }
        path.closeSubpath();
        path.addEllipse(QPointF(12, 12), 3.3, 3.3);
        path.setFillRule(Qt::OddEvenFill);
        p.drawPath(path);
    });
}

QIcon collapseSidebar(const QColor &color)
{
    return renderIcon([color](QPainter &p)
    {
        QPen pen(color, 2.1, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(pen);
        p.setBrush(Qt::NoBrush);
        const QPointF first[] = {{11.4, 6.4}, {6.0, 12.0}, {11.4, 17.6}};
        const QPointF second[] = {{18.4, 6.4}, {13.0, 12.0}, {18.4, 17.6}};
        p.drawPolyline(first, 3);
        p.drawPolyline(second, 3);
    });
}

QIcon expandSidebar(const QColor &color)
{
    return renderIcon([color](QPainter &p)
    {
        QPen pen(color, 2.1, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(pen);
        p.setBrush(Qt::NoBrush);
        const QPointF first[] = {{5.6, 6.4}, {11.0, 12.0}, {5.6, 17.6}};
        const QPointF second[] = {{12.6, 6.4}, {18.0, 12.0}, {12.6, 17.6}};
        p.drawPolyline(first, 3);
        p.drawPolyline(second, 3);
    });
}

QIcon popout(const QColor &color)
{
    return renderIcon([color](QPainter &p)
    {
        QPen pen(color, 1.9, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(pen);
        p.drawLine(QPointF(14.0, 4.5), QPointF(19.5, 4.5));
        p.drawLine(QPointF(19.5, 4.5), QPointF(19.5, 10.0));
        p.drawLine(QPointF(13.0, 11.0), QPointF(19.5, 4.5));
        p.drawLine(QPointF(10.0, 19.5), QPointF(4.5, 19.5));
        p.drawLine(QPointF(4.5, 19.5), QPointF(4.5, 14.0));
        p.drawLine(QPointF(11.0, 13.0), QPointF(4.5, 19.5));
    });
}

QIcon searchSimilar(const QColor &color)
{
    return renderIcon([color](QPainter &p)
    {
        QPen pen(color, 2.1, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(pen);
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(QPointF(10.5, 10.5), 5.8, 5.8);
        p.drawLine(QPointF(14.8, 14.8), QPointF(19.8, 19.8));
    });
}
} // namespace library_icons
