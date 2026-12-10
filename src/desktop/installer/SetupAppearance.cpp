#include "SetupAppearance.h"
#include <QFrame>
#include <QFontMetricsF>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QRegularExpression>
#include <QStyleOptionButton>
#include <QSvgRenderer>
#include <QTextEdit>
#include <QTextLayout>
#include <QVBoxLayout>
#include <QtMath>
#include <cmath>

namespace {
// The Illustrator artboard is 640 x 480, including a 24-unit sample title bar.
constexpr int clientHeight = 456;
const QColor ink("#307d83");
const QColor accent("#00a99d");

QFont artworkFont(qreal pixels, const QPaintDevice *device, bool bold = false)
{
    QFont font("Microsoft YaHei");
    font.setPointSizeF(pixels * 72 / device->logicalDpiY());
    font.setBold(bold);
    return font;
}

// Keep the lettering's advance from the artwork even when Windows supplies different font metrics.
void drawWordmark(QPainter &p, const QString &text, QPointF baseline, qreal advance)
{
    p.save();
    p.translate(baseline);
    p.scale(advance / QFontMetricsF(p.font(), p.device()).horizontalAdvance(text), 1);
    p.drawText(QPointF(), text);
    p.restore();
}

class BrandPanel final : public QWidget {
public:
    BrandPanel() {
        setObjectName("brandPanel");
        setAccessibleName("Mosaicraft");
        setFixedWidth(278);
        // The PDF's axial shading interpolates RGB with a type-2 exponential function.
        const QColor dark("#183a3d");
        for (int i = 0; i <= 64; ++i) {
            const qreal t = i / 64.0, light = std::pow(t, 4.97729);
            auto channel = [light](int value) { return qRound(value + (255 - value) * light); };
            gradient.setColorAt(t, QColor(channel(dark.red()), channel(dark.green()), channel(dark.blue())));
        }
    }
private:
    QLinearGradient gradient{104.344, 0, 277.834, 0};
    QSvgRenderer logo{QStringLiteral(":/setup/mosaicraft-icon.svg")};
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), gradient);
        p.translate(0, (height() - clientHeight) / 2.0);
        // The existing icon has 50 units of padding on its 512-unit viewBox.
        logo.render(&p, QRectF(81.30, 135.14, 115.12, 115.12));
        p.setFont(artworkFont(27.674, this, true));
        p.setPen(accent);
        drawWordmark(p, QStringLiteral("Mosaicraft"), {66.98, 284.864}, 149.82);
    }
};

class WelcomeText final : public QWidget {
public:
    WelcomeText(const QString &product, const QString &version, const QString &heading, const QStringList &lines)
        : product(product), version(version), heading(heading), lines(lines) {
        setAccessibleName(product + " " + version + " " + heading);
        setAccessibleDescription(lines.join('\n'));
    }
    QSize sizeHint() const override {
        const QFontMetricsF number(artworkFont(17.902, this), this);
        return {qCeil(284.8 + number.horizontalAdvance(version)) + 2, 350};
    }
    QSize minimumSizeHint() const override { return sizeHint(); }
private:
    QString product, version, heading;
    QStringList lines;
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.translate(0, (window()->height() - clientHeight) / 2.0);
        p.setPen(ink);
        p.setFont(artworkFont(27.956, this, true));
        drawWordmark(p, product, {0.47, 139.489}, 276.84);
        p.setFont(artworkFont(17.902, this));
        p.drawText(QPointF(284.80, 139.260), version);
        p.setFont(artworkFont(29.128, this, true));
        p.drawText(QPointF(0, 181.686), heading);

        const QFont body = artworkFont(14.019, this);
        qreal baseline = 246.166;
        for (const auto &paragraph : lines) {
            QTextLayout layout(paragraph, body, this);
            QTextOption wrap;
            wrap.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
            layout.setTextOption(wrap);
            layout.beginLayout();
            qreal top = 0;
            while (true) {
                auto line = layout.createLine();
                if (!line.isValid()) break;
                line.setLineWidth(width() - 1);
                line.setPosition(QPointF(0.53, top));
                top += line.height();
            }
            layout.endLayout();
            if (layout.lineCount()) {
                const auto first = layout.lineAt(0);
                layout.draw(&p, QPointF(0, baseline - first.ascent()));
                baseline += top - first.height() + 33.647;
            }
        }
    }
};

class SetupButton final : public QPushButton {
public:
    SetupButton(const QString &text, bool primary) : QPushButton(text), primary(primary) {
        setAutoDefault(false);
        setAttribute(Qt::WA_Hover);
    }
    QSize sizeHint() const override {
        const bool home = property("welcomeButton").toBool();
        const QFont f = home ? artworkFont(11.55, this) : font();
        const QSize textSize = QFontMetrics(f, this).size(Qt::TextShowMnemonic, text());
        return {qMax(home ? 86 : 64, textSize.width() + 24), qMax(home ? 22 : 28, textSize.height() + 4)};
    }
    QSize minimumSizeHint() const override { return sizeHint(); }
private:
    bool primary;
    void paintEvent(QPaintEvent *) override {
        QStyleOptionButton option;
        initStyleOption(&option);
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        // Snap both ends in backing-store coordinates, including the widget's fractional origin.
        const auto transform = p.deviceTransform();
        const auto mapBack = transform.inverted();
        const QRectF device = transform.mapRect(QRectF(rect()));
        const QRectF frame = mapBack.mapRect(QRectF(QPointF(qRound(device.left()), qRound(device.top())),
                                                    QPointF(qRound(device.right()), qRound(device.bottom()))));
        const qreal scale = transform.m11();
        const qreal edge = qMax(1, qRound(scale)) / scale;
        const bool enabled = isEnabled();
        const QColor border = enabled ? accent : QColor("#c1cccb");
        const QColor fill = !enabled ? QColor("#edf0f0") :
            primary ? (isDown() ? QColor("#007972") : underMouse() ? QColor("#008f85") : accent) :
            (isDown() ? QColor("#ceeae7") : underMouse() ? QColor("#e7f6f4") : QColor(Qt::white));
        auto pill = [&p](const QRectF &r, const QColor &color) {
            p.setBrush(color);
            p.drawRoundedRect(r, r.height() / 2, r.height() / 2);
        };
        pill(frame, primary && enabled ? fill : border);
        pill(frame.adjusted(edge, edge, -edge, -edge), fill);
        if (hasFocus() && option.state.testFlag(QStyle::State_KeyboardFocusChange)) {
            pill(frame.adjusted(2*edge, 2*edge, -2*edge, -2*edge), primary ? Qt::white : ink);
            pill(frame.adjusted(3*edge, 3*edge, -3*edge, -3*edge), fill);
        }
        if (property("welcomeButton").toBool()) p.setFont(artworkFont(11.55, this));
        p.setPen(!enabled ? QColor("#657373") : primary ? QColor(Qt::white) : QColor("#087c76"));
        const bool mnemonics = style()->styleHint(QStyle::SH_UnderlineShortcut, &option, this);
        p.drawText(rect(), Qt::AlignCenter | (mnemonics ? Qt::TextShowMnemonic : Qt::TextHideMnemonic), text());
    }
};
}

QWidget *makeBrandPanel() { return new BrandPanel; }
QWidget *makeWelcomeText(const QString &product, const QString &version,
                         const QString &heading, const QStringList &instructions) {
    return new WelcomeText(product, version, heading, instructions);
}
QPushButton *makeSetupButton(const QString &text, bool primary) { return new SetupButton(text, primary); }

QFrame *makeSetupDivider()
{
    auto line = new QFrame;
    line->setObjectName("setupDivider");
    line->setFixedHeight(1);
    return line;
}

QFrame *makeSetupHeader(const QIcon &icon, const QString &title, const QString &hint)
{
    auto header = new QFrame;
    header->setObjectName("pageHeader");
    header->setMinimumHeight(86);
    auto layout = new QHBoxLayout(header);
    layout->setContentsMargins(0, 0, 22, 0);
    layout->setSpacing(16);
    auto badge = new QLabel;
    badge->setObjectName("headerIcon");
    badge->setFixedWidth(116);
    badge->setAlignment(Qt::AlignCenter);
    badge->setPixmap(icon.pixmap(QSize(59, 59), header->devicePixelRatioF()));
    layout->addWidget(badge);
    auto text = new QVBoxLayout;
    text->setContentsMargins(0, 12, 0, 8);
    text->setSpacing(4);
    auto heading = new QLabel(title);
    heading->setObjectName("heading");
    text->addWidget(heading);
    auto subtitle = new QLabel(hint);
    subtitle->setObjectName("pageHint");
    subtitle->setWordWrap(true);
    text->addWidget(subtitle);
    text->addStretch();
    layout->addLayout(text, 1);
    return header;
}

QTextEdit *makeLicenseView(const QString &license)
{
    auto view = new QTextEdit;
    view->setObjectName("licenseText");
    view->setReadOnly(true);
    view->setAcceptRichText(false);
    view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    view->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
    view->document()->setDocumentMargin(11);
    auto source = license;
    source.replace("\r\n", "\n");
    // Reflow the plain-text GPL for the available width while retaining headings and list indentation.
    const auto paragraphs = source.split(QRegularExpression(R"(\n(?:[ \t]*\n)+)"), Qt::SkipEmptyParts);
    QTextCursor cursor(view->document());
    bool appendix = false;
    for (const auto &paragraph : paragraphs) {
        const bool heading = paragraph.startsWith("        ");
        const bool indent = !heading && paragraph.startsWith("    ");
        QTextBlockFormat format;
        format.setTopMargin(cursor.position() ? 8 : 0);
        format.setAlignment(heading ? Qt::AlignHCenter : Qt::AlignLeft);
        if (indent) format.setLeftMargin(16);
        if (cursor.position()) cursor.insertBlock(format);
        else cursor.setBlockFormat(format);
        if (heading || paragraph.trimmed().startsWith("Copyright (C)") || (indent && appendix)) {
            auto lines = paragraph.split('\n');
            for (auto &line : lines) line = line.trimmed();
            cursor.insertText(lines.join(QChar::LineSeparator));
        } else {
            cursor.insertText(paragraph.simplified());
        }
        if (paragraph.trimmed().startsWith("How to Apply These Terms")) appendix = true;
    }
    view->moveCursor(QTextCursor::Start);
    return view;
}
