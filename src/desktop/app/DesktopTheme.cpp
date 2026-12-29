#include "DesktopTheme.h"

#include <QAbstractButton>
#include <QApplication>
#include <QFile>
#include <QImage>
#include <QPalette>
#include <QSettings>
#include <QStyle>
#include <QStyleHints>

#ifdef Q_OS_WIN
#include <QEvent>
#include <QGuiApplication>
#include <QWidget>
#include <dwmapi.h>
#include <qt_windows.h>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_CAPTION_COLOR
#define DWMWA_CAPTION_COLOR 35
#endif
#ifndef DWMWA_TEXT_COLOR
#define DWMWA_TEXT_COLOR 36
#endif
#endif

#include <iterator>

const DesktopTheme::Scheme DesktopTheme::schemes[] =
{
    {
        "dark", QT_TRANSLATE_NOOP("SettingsDialog", "深灰色"),
        0x323232, 0x191919, 0x2b2b2b, 0x262626, 0x292929, 0x414141, 0x474747,
        0x525252, 0x212121, 0xe1e1e1, 0xffffff, 0xb8b8b8, 0x858585
    },
    {
        "medium-dark", QT_TRANSLATE_NOOP("SettingsDialog", "中深灰色"),
        0x535353, 0x282828, 0x4b4b4b, 0x424242, 0x454545, 0x606060, 0x5c5c5c,
        0x6e6e6e, 0x383838, 0xececec, 0xffffff, 0xc4c4c4, 0x9a9a9a
    },
    {
        "medium-light", QT_TRANSLATE_NOOP("SettingsDialog", "中浅灰色"),
        0xb8b8b8, 0x6c6c6c, 0xb0b0b0, 0xa4a4a4, 0xd1d1d1, 0xc7c7c7, 0xd6d6d6,
        0x858585, 0x949494, 0x191919, 0x0f0f0f, 0x383838, 0x696969
    },
    {
        "light", QT_TRANSLATE_NOOP("SettingsDialog", "浅灰色"),
        0xf0f0f0, 0x939393, 0xe8e8e8, 0xd9d9d9, 0xfcfcfc, 0xfafafa, 0xffffff,
        0xb7b7b7, 0xcccccc, 0x292929, 0x161616, 0x545454, 0x909090
    }
};

const DesktopTheme::Accent DesktopTheme::accents[] =
{
    {
        "default", QT_TRANSLATE_NOOP("SettingsDialog", "默认值"), 0x1473e6, 0x0d66d0, 0x45a6ff
    },
    {
        "teal", QT_TRANSLATE_NOOP("SettingsDialog", "青绿色"), 0x00786e, 0x00645c, 0x45dbc2
    },
    {
        "violet", QT_TRANSLATE_NOOP("SettingsDialog", "紫色"), 0x7450c7, 0x5939ab, 0xc3a0ff
    },
    {
        "orange", QT_TRANSLATE_NOOP("SettingsDialog", "橙色"), 0xb9510c, 0x9a4208, 0xffac62
    }
};

namespace
{
template<typename Choices>
int choiceIndex(const Choices &choices, const QString &key)
{
    for (int i = 0; i < int(std::size(choices)); ++i)
    {
        if (key == choices[i].key)
        {
            return i;
        }
    }
    return -1;
}

#ifdef Q_OS_WIN
void applyWindowsCaption(QWidget *widget, const DesktopTheme::Scheme &scheme)
{
    if (!widget || !widget->isWindow() || QGuiApplication::platformName() != QStringLiteral("windows"))
    {
        return;
    }
    const auto flags = widget->windowFlags();
    const auto type = flags & Qt::WindowType_Mask;
    if (type == Qt::Popup || type == Qt::ToolTip || type == Qt::SplashScreen || type == Qt::SubWindow ||
        (flags & (Qt::FramelessWindowHint | Qt::CustomizeWindowHint)))
    {
        return;
    }
    const auto hwnd = reinterpret_cast<HWND>(widget->internalWinId());
    if (!hwnd)
    {
        return;
    }
    const BOOL dark = scheme.light() ? FALSE : TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    const COLORREF caption = RGB(scheme.window.red(), scheme.window.green(), scheme.window.blue());
    DwmSetWindowAttribute(hwnd, DWMWA_CAPTION_COLOR, &caption, sizeof(caption));
    const COLORREF text = RGB(scheme.text.red(), scheme.text.green(), scheme.text.blue());
    DwmSetWindowAttribute(hwnd, DWMWA_TEXT_COLOR, &text, sizeof(text));
}
#endif
}

DesktopTheme &desktopTheme()
{
    static DesktopTheme theme;
    return theme;
}

void DesktopTheme::restore(const QSettings &settings)
{
    apply(choiceIndex(schemes, settings.value("appearance/scheme").toString()),
          choiceIndex(accents, settings.value("appearance/accent").toString()));
}

void DesktopTheme::save(QSettings &settings) const
{
    settings.setValue("appearance/scheme", scheme().key);
    settings.setValue("appearance/accent", accent().key);
}

void DesktopTheme::apply(int schemeId, int accentId)
{
    // 未配置或来自其他版本的未知选项分别回退，不影响另一个选项。
    if (schemeId < 0 || schemeId >= int(std::size(schemes)))
    {
        schemeId = 1;
    }
    if (accentId < 0 || accentId >= int(std::size(accents)))
    {
        accentId = 0;
    }
    if (initialized && schemeId == schemeIndex && accentId == accentIndex)
    {
        return;
    }
    initialized = true;
    schemeIndex = schemeId;
    accentIndex = accentId;
    const auto &s = scheme();
    const auto &a = accent();
#if defined(Q_OS_WIN) && QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    // 原生标题栏与 Qt 控件同步，切换深浅模式后再覆盖系统调色板。
    QGuiApplication::styleHints()->setColorScheme(s.light() ? Qt::ColorScheme::Light : Qt::ColorScheme::Dark);
#endif
#ifdef Q_OS_WIN
    if (!captionFilterInstalled && qApp)
    {
        qApp->installEventFilter(this);
        captionFilterInstalled = true;
    }
#endif
    QPalette palette(s.window);
    palette.setColor(QPalette::Window, s.window);
    palette.setColor(QPalette::Base, s.field);
    palette.setColor(QPalette::AlternateBase, s.panel);
    palette.setColor(QPalette::Button, s.window);
    palette.setColor(QPalette::Mid, s.border);
    constexpr QPalette::ColorRole textRoles[] =
    {
        QPalette::WindowText, QPalette::Text, QPalette::ButtonText
    };
    for (auto role : textRoles)
    {
        palette.setColor(role, s.text);
        palette.setColor(QPalette::Disabled, role, s.disabled);
    }
    palette.setColor(QPalette::Highlight, a.fill);
    palette.setColor(QPalette::HighlightedText, Qt::white);
    palette.setColor(QPalette::ToolTipBase, s.well);
    palette.setColor(QPalette::ToolTipText, s.text);
    palette.setColor(QPalette::PlaceholderText, s.muted);
    palette.setColor(QPalette::Link, outline());
    palette.setColor(QPalette::LinkVisited, outline());
    QApplication::setPalette(palette);
#ifdef Q_OS_WIN
    for (QWidget *widget : QApplication::topLevelWidgets())
    {
        applyWindowsCaption(widget, s);
    }
#endif
    Q_EMIT changed();
}

#ifdef Q_OS_WIN
bool DesktopTheme::eventFilter(QObject *watched, QEvent *event)
{
    if (initialized && (event->type() == QEvent::Show || event->type() == QEvent::WinIdChange))
    {
        applyWindowsCaption(qobject_cast<QWidget *>(watched), scheme());
    }
    return QObject::eventFilter(watched, event);
}
#endif

void DesktopTheme::bind(QObject *context, const std::function<void()> &refresh)
{
    refresh();
    connect(this, &DesktopTheme::changed, context, refresh);
}

void DesktopTheme::setTone(QWidget *widget, const QString &tone)
{
    if (widget->property("tone").toString() == tone)
    {
        return;
    }
    // Qt 不会在动态属性改变时重新计算样式选择器。
    widget->setProperty("tone", tone);
    widget->style()->unpolish(widget);
    widget->style()->polish(widget);
    widget->update();
}

void DesktopTheme::bindStyle(QWidget *widget, const QString &resource)
{
    QFile file(resource);
    if (!file.open(QIODevice::ReadOnly))
    {
        qWarning() << "Cannot read desktop style" << resource;
        return;
    }
    // 始终从同一份模板生成，反复预览和取消不会沿用上一次替换的颜色。
    bind(widget, [this, widget, source = QString::fromUtf8(file.readAll())]
    {
        const auto &s = scheme();
        const auto &a = accent();
        QString style = source;
        style.replace("@buttonPressed", s.well.name());
        style.replace("@buttonHover", s.light() ? s.selected.name() : s.hover.name());
        style.replace("@buttonBg", s.light() ? s.window.name() : s.field.name());
        style.replace("@pillBorder", s.disabled.name());
        style.replace("@window", s.window.name());
        style.replace("@canvas", s.canvas.name());
        style.replace("@panel", s.panel.name());
        style.replace("@well", s.well.name());
        style.replace("@field", s.field.name());
        style.replace("@hover", s.hover.name());
        style.replace("@selected", s.selected.name());
        style.replace("@border", s.border.name());
        style.replace("@divider", s.divider.name());
        style.replace("@text", s.text.name());
        style.replace("@heading", s.heading.name());
        style.replace("@muted", s.muted.name());
        style.replace("@disabled", s.disabled.name());
        style.replace("@accent", a.fill.name());
        style.replace("@pressed", a.hover.name());
        style.replace("@outline", outline().name());
        style.replace("@success", s.light() ? "#005638" : "#86edb2");
        style.replace("@warning", s.warning().name());
        style.replace("@danger", s.danger().name());
        style.replace("@icons", s.light() ? ":/icons/light" : ":/icons");
        Q_ASSERT(!style.contains('@'));
        widget->setStyleSheet(style);
    });
}

void DesktopTheme::bindIcon(QAbstractButton *button, const QString &resource)
{
    bind(button, [this, button, resource]
    {
        // 工具栏的双色图标保留明暗层次，应用图标和图像内容不参与换色。
        QImage image(resource);
        if (scheme().light())
        {
            image.invertPixels(QImage::InvertRgb);
        }
        button->setIcon(QIcon(QPixmap::fromImage(image)));
    });
}
