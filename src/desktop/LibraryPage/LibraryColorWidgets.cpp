#include "LibraryColorWidgets.h"
#include "core/ColorDistribution.h"

#include <QHelpEvent>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QToolTip>
#include <QtMath>

#include <algorithm>
#include <cmath>

namespace
{
// Convert CIELAB (L* in [0,100], a*, b* in [-128,127]) to sRGB if in gamut.
bool labToSrgb(double L, double a, double b, QRgb &out, double tolerance = 0.002)
{
    const double fy = (L + 16.0) / 116.0;
    const double fx = a / 500.0 + fy;
    const double fz = fy - b / 200.0;
    const auto invF = [](double t)
    {
        return t > 0.20689303442296383 ? t * t * t : (t - 16.0 / 116.0) / 7.787037037037037;
    };
    const double X = 0.95047 * invF(fx);
    const double Y = 1.00000 * invF(fy);
    const double Z = 1.08883 * invF(fz);
    const double rLin = 3.2406 * X - 1.5372 * Y - 0.4986 * Z;
    const double gLin = -0.9689 * X + 1.8758 * Y + 0.0415 * Z;
    const double bLin = 0.0557 * X - 0.2040 * Y + 1.0570 * Z;
    if (std::min({rLin, gLin, bLin}) < -tolerance || std::max({rLin, gLin, bLin}) > 1.0 + tolerance)
    {
        return false;
    }
    const auto toByte = [](double c)
    {
        const double clamped = std::clamp(c, 0.0, 1.0);
        const double s = clamped <= 0.0031308 ? 12.92 * clamped : 1.055 * std::pow(clamped, 1.0 / 2.4) - 0.055;
        return std::clamp(static_cast<int>(std::lround(s * 255.0)), 0, 255);
    };
    out = qRgb(toByte(rLin), toByte(gLin), toByte(bLin));
    return true;
}
} // namespace

QColor LibraryHueGroup::coverageColor(int band) const
{
    using mosaicraft::ColorDistribution;
    const double lightness = (band + 0.5) * 100.0 / ColorDistribution::lightnessBands;
    const double angle = qDegreesToRadians((first + bins * 0.5) * 360.0 / ColorDistribution::hueBands);
    const double a = std::cos(angle);
    const double b = std::sin(angle);

    // Start at the web report's C* and reduce only chroma to keep the cell's L* and hue in sRGB.
    for (int chroma = bins ? 36 : 0; chroma >= 0; --chroma)
    {
        QRgb rgb;
        // Even slight clipping near black would shift the darkest band's L*.
        if (labToSrgb(lightness, chroma * a, chroma * b, rgb, 0.0))
        {
            return QColor(rgb);
        }
    }
    return QColor();
}

HueRibbonWidget::HueRibbonWidget(QWidget *parent)
    : QWidget(parent)
{
    setFixedHeight(16);
    setCursor(Qt::PointingHandCursor);
    setToolTip(tr("查看色彩分析"));
}

void HueRibbonWidget::setCounts(const std::array<qint64, 13> &counts, const QStringList &names)
{
    m_counts = counts;
    m_names = names;
    m_total = 0;
    for (qint64 c : m_counts)
    {
        m_total += c;
    }
    update();
}

void HueRibbonWidget::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QRectF r = rect().adjusted(0.5, 0.5, -0.5, -0.5);
    QPainterPath clip;
    clip.addRoundedRect(r, 4, 4);
    p.save();
    p.setClipPath(clip);
    p.fillRect(r, QColor(QStringLiteral("#1e1e1e")));
    if (m_total > 0)
    {
        qreal x = r.left();
        for (size_t i = 0; i < m_counts.size(); ++i)
        {
            if (m_counts[i] <= 0)
            {
                continue;
            }
            const qreal w = r.width() * double(m_counts[i]) / m_total;
            p.fillRect(QRectF(x, r.top(), w + 0.5, r.height()), QColor(QLatin1String(kLibraryHueGroups[i].color)));
            x += w;
        }
    }
    p.restore();
    p.setPen(QColor(QStringLiteral("#383838")));
    p.drawRoundedRect(r, 4, 4);
}

void HueRibbonWidget::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && rect().contains(event->pos()))
    {
        Q_EMIT clicked();
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

bool HueRibbonWidget::event(QEvent *event)
{
    if (event->type() == QEvent::ToolTip && m_total > 0)
    {
        auto *help = static_cast<QHelpEvent *>(event);
        const qreal xPos = help->pos().x();
        qreal acc = 0.0;
        for (size_t i = 0; i < m_counts.size(); ++i)
        {
            const qreal w = width() * double(m_counts[i]) / m_total;
            if (xPos >= acc && xPos <= acc + w && m_counts[i] > 0)
            {
                const QString name = i < size_t(m_names.size()) ? m_names.at(qsizetype(i)) : QString{};
                const double pct = 100.0 * m_counts[i] / m_total;
                QToolTip::showText(help->globalPos(),
                    tr("%1：%L2 张（%3%）").arg(name).arg(m_counts[i]).arg(QLocale().toString(pct, 'f', 1)), this);
                return true;
            }
            acc += w;
        }
    }
    return QWidget::event(event);
}

ToneBarWidget::ToneBarWidget(QWidget *parent)
    : QWidget(parent)
{
    setFixedHeight(10);
}

void ToneBarWidget::setFractions(double darkPct, double midPct, double brightPct)
{
    m_dark = qMax(0.0, darkPct);
    m_mid = qMax(0.0, midPct);
    m_bright = qMax(0.0, brightPct);
    update();
}

void ToneBarWidget::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QRectF r = rect().adjusted(0.5, 0.5, -0.5, -0.5);
    QPainterPath clip;
    clip.addRoundedRect(r, 3, 3);
    p.save();
    p.setClipPath(clip);
    p.fillRect(r, QColor(QStringLiteral("#1e1e1e")));
    const double sum = m_dark + m_mid + m_bright;
    if (sum > 0.0)
    {
        const qreal wDark = r.width() * m_dark / sum;
        const qreal wMid = r.width() * m_mid / sum;
        const qreal wBright = r.width() - wDark - wMid;
        p.fillRect(QRectF(r.left(), r.top(), wDark, r.height()), QColor(QStringLiteral("#3a3f4b")));
        p.fillRect(QRectF(r.left() + wDark, r.top(), wMid, r.height()), QColor(QStringLiteral("#7c8596")));
        p.fillRect(QRectF(r.left() + wDark + wMid, r.top(), wBright, r.height()), QColor(QStringLiteral("#cfd6e2")));
    }
    p.restore();
    p.setPen(QColor(QStringLiteral("#383838")));
    p.drawRoundedRect(r, 3, 3);
}

HueBarListWidget::HueBarListWidget(QWidget *parent)
    : QWidget(parent)
{
    setMinimumHeight(260);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

void HueBarListWidget::setData(const std::array<qint64, 13> &counts, qint64 total, const QStringList &names)
{
    m_counts = counts;
    m_total = total;
    m_names = names;
    update();
}

void HueBarListWidget::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QLocale locale;
    qint64 peak = 1;
    for (qint64 c : m_counts)
    {
        peak = std::max(peak, c);
    }
    const qreal rowH = qreal(height()) / 13.0;
    constexpr qreal nameW = 58.0;
    constexpr qreal countW = 48.0;
    constexpr qreal pctW = 44.0;
    const qreal barX = nameW + 6.0;
    const qreal barW = qMax(24.0, width() - nameW - countW - pctW - 16.0);
    QFont f = font();
    f.setPointSizeF(qMax(8.5, f.pointSizeF() - 0.5));
    p.setFont(f);

    for (int i = 0; i < 13; ++i)
    {
        const qreal y = i * rowH;
        const QColor color(QLatin1String(kLibraryHueGroups[i].color));
        // Swatch dot + label
        p.setPen(Qt::NoPen);
        p.setBrush(color);
        p.drawRoundedRect(QRectF(0, y + (rowH - 9) * 0.5, 9, 9), 2, 2);
        p.setPen(QColor(QStringLiteral("#e2e2e2")));
        const QString name = i < m_names.size() ? m_names.at(i) : QString{};
        p.drawText(QRectF(14, y, nameW - 14, rowH), Qt::AlignVCenter | Qt::AlignLeft, name);

        // Background track + filled bar
        const QRectF track(barX, y + (rowH - 8) * 0.5, barW, 8);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(QStringLiteral("#1e1e1e")));
        p.drawRoundedRect(track, 3, 3);
        if (m_counts[i] > 0)
        {
            const qreal fillW = qMax(3.0, barW * double(m_counts[i]) / peak);
            p.setBrush(color);
            p.drawRoundedRect(QRectF(track.left(), track.top(), fillW, track.height()), 3, 3);
        }

        // Separate count & pct columns matching HTML grid
        const double pct = m_total > 0 ? 100.0 * m_counts[i] / m_total : 0.0;
        p.setPen(QColor(QStringLiteral("#e2e2e2")));
        p.drawText(QRectF(barX + barW + 6, y, countW, rowH), Qt::AlignVCenter | Qt::AlignRight,
                   locale.toString(m_counts[i]));
        p.setPen(QColor(QStringLiteral("#9a9a9a")));
        p.drawText(QRectF(barX + barW + 6 + countW + 4, y, pctW, rowH), Qt::AlignVCenter | Qt::AlignRight,
                   QStringLiteral("%1%").arg(locale.toString(pct, 'f', 1)));
    }
}

LightnessHistWidget::LightnessHistWidget(QWidget *parent)
    : QWidget(parent)
{
    setMinimumHeight(210);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
}

void LightnessHistWidget::setCounts(const std::array<qint64, 8> &counts)
{
    m_counts = counts;
    update();
}

void LightnessHistWidget::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    static const char *labels[8] = {"0", "12.5", "25", "37.5", "50", "62.5", "75", "87.5"};
    qint64 peak = 1;
    for (qint64 c : m_counts)
    {
        peak = std::max(peak, c);
    }
    const qreal topPad = 20.0;
    const qreal botPad = 22.0;
    const qreal chartH = qMax(24.0, height() - topPad - botPad);
    const qreal slotW = qreal(width()) / 8.0;
    QFont f = font();
    f.setPointSizeF(qMax(8.0, f.pointSizeF() - 1.0));
    p.setFont(f);
    const QLocale locale;

    for (int i = 0; i < 8; ++i)
    {
        const qreal x = i * slotW + 4.0;
        const qreal bw = qMax(8.0, slotW - 8.0);
        const qreal h = m_counts[i] > 0 ? qMax(4.0, chartH * double(m_counts[i]) / peak) : 3.0;
        const qreal y = topPad + chartH - h;
        const int tone = 36 + i * 26;
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(tone, tone, tone));
        p.drawRoundedRect(QRectF(x, y, bw, h), 3, 3);

        p.setPen(QColor(QStringLiteral("#9a9a9a")));
        p.drawText(QRectF(i * slotW, y - 16, slotW, 14), Qt::AlignCenter, locale.toString(m_counts[i]));
        p.drawText(QRectF(i * slotW, topPad + chartH + 4, slotW, 16), Qt::AlignCenter, QLatin1String(labels[i]));
    }
}

LabGamutPlotWidget::LabGamutPlotWidget(QWidget *parent)
    : QWidget(parent)
{
    setFixedSize(368, 368);
}

void LabGamutPlotWidget::setBins(const QVector<qint64> &abBins)
{
    m_bins = abBins;
    m_bgDirty = true;
    update();
}

void LabGamutPlotWidget::setSliceLightness(int lightness)
{
    const int clamped = std::clamp(lightness, 5, 95);
    if (m_lightness != clamped)
    {
        m_lightness = clamped;
        m_bgDirty = true;
        update();
    }
}

void LabGamutPlotWidget::setFullCoords(bool full)
{
    if (m_fullCoords != full)
    {
        m_fullCoords = full;
        m_bgDirty = true;
        update();
    }
}

void LabGamutPlotWidget::computeRange(double &aMin, double &aMax, double &bMin, double &bMax) const
{
    if (m_fullCoords || m_bins.size() != mosaicraft::ColorDistribution::axes * mosaicraft::ColorDistribution::axes)
    {
        aMin = -128.0;
        aMax = 128.0;
        bMin = -128.0;
        bMax = 128.0;
        return;
    }
    constexpr int axis = mosaicraft::ColorDistribution::axes;
    double loA = 128.0, hiA = -128.0, loB = 128.0, hiB = -128.0;
    bool any = false;
    for (int bi = 0; bi < axis; ++bi)
    {
        for (int ai = 0; ai < axis; ++ai)
        {
            if (m_bins[bi * axis + ai] > 0)
            {
                const double a = (ai + 0.5) * 8.0 - 128.0;
                const double b = (bi + 0.5) * 8.0 - 128.0;
                loA = std::min(loA, a);
                hiA = std::max(hiA, a);
                loB = std::min(loB, b);
                hiB = std::max(hiB, b);
                any = true;
            }
        }
    }
    if (!any)
    {
        aMin = -96.0;
        aMax = 96.0;
        bMin = -96.0;
        bMax = 96.0;
        return;
    }
    const double span = std::clamp(std::max({std::abs(loA), std::abs(hiA), std::abs(loB), std::abs(hiB)}) + 20.0, 48.0, 128.0);
    aMin = -span;
    aMax = span;
    bMin = -span;
    bMax = span;
}

void LabGamutPlotWidget::rebuildGamutCache()
{
    constexpr int plotSize = 316;
    m_gamutBg = QImage(plotSize, plotSize, QImage::Format_RGB32);
    m_gamutBg.fill(QColor(QStringLiteral("#1c1c1c")));
    double aMin, aMax, bMin, bMax;
    computeRange(aMin, aMax, bMin, bMax);
    for (int py = 0; py < plotSize; ++py)
    {
        const double b = bMax - (py + 0.5) / plotSize * (bMax - bMin);
        auto *line = reinterpret_cast<QRgb *>(m_gamutBg.scanLine(py));
        for (int px = 0; px < plotSize; ++px)
        {
            const double a = aMin + (px + 0.5) / plotSize * (aMax - aMin);
            QRgb rgb;
            if (labToSrgb(m_lightness, a, b, rgb))
            {
                // Slightly dim the sRGB slice so data bubbles read cleanly on top.
                const int r = (qRed(rgb) * 7 + 28 * 3) / 10;
                const int g = (qGreen(rgb) * 7 + 28 * 3) / 10;
                const int bl = (qBlue(rgb) * 7 + 28 * 3) / 10;
                line[px] = qRgb(r, g, bl);
            }
        }
    }
    m_bgDirty = false;
}

void LabGamutPlotWidget::paintEvent(QPaintEvent *)
{
    if (m_bgDirty)
    {
        rebuildGamutCache();
    }
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QRectF area(36, 12, 316, 316);
    p.drawImage(area.topLeft(), m_gamutBg);

    double aMin, aMax, bMin, bMax;
    computeRange(aMin, aMax, bMin, bMax);
    const auto toX = [&](double a) { return area.left() + (a - aMin) / (aMax - aMin) * area.width(); };
    const auto toY = [&](double b) { return area.bottom() - (b - bMin) / (bMax - bMin) * area.height(); };

    // Crosshairs at a*=0, b*=0
    p.setPen(QPen(QColor(255, 255, 255, 70), 1, Qt::DashLine));
    p.drawLine(QPointF(area.left(), toY(0)), QPointF(area.right(), toY(0)));
    p.drawLine(QPointF(toX(0), area.top()), QPointF(toX(0), area.bottom()));

    constexpr int axis = mosaicraft::ColorDistribution::axes;
    if (m_bins.size() == axis * axis)
    {
        qint64 peak = 1;
        for (qint64 v : m_bins)
        {
            peak = std::max(peak, v);
        }
        for (int bi = 0; bi < axis; ++bi)
        {
            for (int ai = 0; ai < axis; ++ai)
            {
                const qint64 count = m_bins[bi * axis + ai];
                if (count <= 0)
                {
                    continue;
                }
                const double a = (ai + 0.5) * 8.0 - 128.0;
                const double b = (bi + 0.5) * 8.0 - 128.0;
                const QPointF pt(toX(a), toY(b));
                if (!area.contains(pt))
                {
                    continue;
                }
                const double radius = 2.0 + 10.5 * std::sqrt(double(count) / peak);
                QRgb rgb;
                QColor fill;
                if (labToSrgb(m_lightness, a, b, rgb))
                {
                    fill = QColor(rgb);
                }
                else
                {
                    const double hue = std::fmod((std::atan2(b, a) + 6.283185307) / 6.283185307, 1.0);
                    fill = QColor::fromHsvF(hue, 0.72, 0.90);
                }
                fill.setAlpha(220);
                p.setPen(QPen(QColor(24, 24, 24, 185), 1.1));
                p.setBrush(fill);
                p.drawEllipse(pt, radius, radius);
            }
        }
    }

    p.setPen(QColor(QStringLiteral("#464646")));
    p.setBrush(Qt::NoBrush);
    p.drawRect(area);

    QFont f = font();
    f.setPointSizeF(qMax(8.0, f.pointSizeF() - 1.0));
    p.setFont(f);
    p.setPen(QColor(QStringLiteral("#9c9c9c")));
    p.drawText(QRectF(0, area.top(), 32, 16), Qt::AlignRight | Qt::AlignVCenter, QString::number(int(bMax)));
    p.drawText(QRectF(0, area.center().y() - 8, 32, 16), Qt::AlignRight | Qt::AlignVCenter, QStringLiteral("b*"));
    p.drawText(QRectF(0, area.bottom() - 16, 32, 16), Qt::AlignRight | Qt::AlignVCenter, QString::number(int(bMin)));

    p.drawText(QRectF(area.left(), area.bottom() + 4, 40, 18), Qt::AlignLeft | Qt::AlignVCenter, QString::number(int(aMin)));
    p.drawText(QRectF(area.center().x() - 20, area.bottom() + 4, 40, 18), Qt::AlignCenter, QStringLiteral("a*"));
    p.drawText(QRectF(area.right() - 40, area.bottom() + 4, 40, 18), Qt::AlignRight | Qt::AlignVCenter, QString::number(int(aMax)));
}

bool LabGamutPlotWidget::event(QEvent *event)
{
    constexpr int axis = mosaicraft::ColorDistribution::axes;
    if (event->type() == QEvent::ToolTip && m_bins.size() == axis * axis)
    {
        auto *help = static_cast<QHelpEvent *>(event);
        const QRectF area(36, 12, 316, 316);
        if (area.contains(help->pos()))
        {
            double aMin, aMax, bMin, bMax;
            computeRange(aMin, aMax, bMin, bMax);
            const double a = aMin + (help->pos().x() - area.left()) / area.width() * (aMax - aMin);
            const double b = bMax - (help->pos().y() - area.top()) / area.height() * (bMax - bMin);
            const int ai = std::clamp(int((a + 128.0) / 8.0), 0, axis - 1);
            const int bi = std::clamp(int((b + 128.0) / 8.0), 0, axis - 1);
            const qint64 count = m_bins[bi * axis + ai];
            QToolTip::showText(help->globalPos(),
                tr("a* %1, b* %2 · %L3 张").arg(int(std::lround(a))).arg(int(std::lround(b))).arg(count), this);
            return true;
        }
    }
    return QWidget::event(event);
}

ChromaBreakdownWidget::ChromaBreakdownWidget(QWidget *parent)
    : QWidget(parent)
{
    setMinimumHeight(340);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

void ChromaBreakdownWidget::setData(const std::array<std::array<qint64, 3>, 12> &hueChroma,
                                    qint64 grayCount, qint64 total, const QStringList &names)
{
    m_hueChroma = hueChroma;
    m_gray = grayCount;
    m_total = total;
    m_names = names;
    update();
}

void ChromaBreakdownWidget::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QLocale locale;
    qint64 peak = std::max<qint64>(1, m_gray);
    for (int i = 0; i < 12; ++i)
    {
        peak = std::max(peak, m_hueChroma[i][0] + m_hueChroma[i][1] + m_hueChroma[i][2]);
    }
    const qreal rowH = qreal(height()) / 13.0;
    constexpr qreal nameW = 58.0;
    constexpr qreal valW = 104.0;
    const qreal barX = nameW + 6.0;
    const qreal barW = qMax(30.0, width() - nameW - valW - 12.0);
    QFont f = font();
    f.setPointSizeF(qMax(8.5, f.pointSizeF() - 0.5));
    p.setFont(f);

    for (int i = 0; i < 13; ++i)
    {
        const qreal y = i * rowH;
        const QColor base(QLatin1String(kLibraryHueGroups[i].color));
        p.setPen(Qt::NoPen);
        p.setBrush(base);
        p.drawRoundedRect(QRectF(0, y + (rowH - 8) * 0.5, 8, 8), 2, 2);
        p.setPen(QColor(QStringLiteral("#c8c8c8")));
        const QString name = i < m_names.size() ? m_names.at(i) : QString{};
        p.drawText(QRectF(12, y, nameW - 12, rowH), Qt::AlignVCenter | Qt::AlignLeft, name);

        const QRectF track(barX, y + (rowH - 10) * 0.5, barW, 10);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(QStringLiteral("#1e1e1e")));
        p.drawRoundedRect(track, 3, 3);

        if (i < 12)
        {
            const qint64 c0 = m_hueChroma[i][0], c1 = m_hueChroma[i][1], c2 = m_hueChroma[i][2];
            const qint64 sum = c0 + c1 + c2;
            if (sum > 0)
            {
                const qreal totalW = qMax(3.0, barW * double(sum) / peak);
                const qreal w0 = totalW * double(c0) / sum;
                const qreal w1 = totalW * double(c1) / sum;
                const qreal w2 = totalW - w0 - w1;
                QColor low = base; low.setAlpha(95);
                QColor mid = base; mid.setAlpha(175);
                QColor high = base; high.setAlpha(255);
                QPainterPath clip;
                clip.addRoundedRect(QRectF(track.left(), track.top(), totalW, track.height()), 3, 3);
                p.save();
                p.setClipPath(clip);
                p.fillRect(QRectF(track.left(), track.top(), w0, track.height()), low);
                p.fillRect(QRectF(track.left() + w0, track.top(), w1, track.height()), mid);
                p.fillRect(QRectF(track.left() + w0 + w1, track.top(), w2, track.height()), high);
                p.restore();
            }
            p.setPen(QColor(QStringLiteral("#9c9c9c")));
            p.drawText(QRectF(barX + barW + 6, y, valW, rowH), Qt::AlignVCenter | Qt::AlignRight,
                       QStringLiteral("%1 / %2 / %3").arg(locale.toString(c0), locale.toString(c1), locale.toString(c2)));
        }
        else
        {
            if (m_gray > 0)
            {
                const qreal w = qMax(3.0, barW * double(m_gray) / peak);
                p.setBrush(base);
                p.drawRoundedRect(QRectF(track.left(), track.top(), w, track.height()), 3, 3);
            }
            const double pct = m_total > 0 ? 100.0 * m_gray / m_total : 0.0;
            p.setPen(QColor(QStringLiteral("#9c9c9c")));
            p.drawText(QRectF(barX + barW + 6, y, valW, rowH), Qt::AlignVCenter | Qt::AlignRight,
                       QStringLiteral("%1 · %2%").arg(locale.toString(m_gray), locale.toString(pct, 'f', 1)));
        }
    }
}
