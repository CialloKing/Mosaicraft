#include "DesktopApplication.h"

#include <QApplication>
#include <QFont>
#include <QIcon>
#include <QLibraryInfo>
#include <QLocale>
#include <QPalette>
#include <QSettings>
#include <QTranslator>

void configureDesktopApplication(QApplication &app)
{
    app.setAttribute(Qt::AA_DontCreateNativeWidgetSiblings);
    app.setApplicationName("Mosaicraft Desktop");
    app.setOrganizationName("Mosaicraft");
    app.setApplicationVersion(MOSAICRAFT_DESKTOP_VERSION);
    app.setWindowIcon(QIcon(QStringLiteral(":/icons/mosaicraft-icon.png")));
    app.setStyle("Fusion");

    QPalette palette;
    palette.setColor(QPalette::Window, QColor("#2c2c2c"));
    palette.setColor(QPalette::Base, QColor("#242424"));
    palette.setColor(QPalette::AlternateBase, QColor("#333333"));
    palette.setColor(QPalette::Button, QColor("#383838"));
    palette.setColor(QPalette::WindowText, QColor("#e3e3e3"));
    palette.setColor(QPalette::Text, QColor("#e3e3e3"));
    palette.setColor(QPalette::ButtonText, QColor("#e3e3e3"));
    palette.setColor(QPalette::Highlight, QColor("#595959"));
    palette.setColor(QPalette::HighlightedText, QColor("#f6f6f6"));
    palette.setColor(QPalette::ToolTipBase, QColor("#404040"));
    palette.setColor(QPalette::ToolTipText, QColor("#e3e3e3"));
    palette.setColor(QPalette::PlaceholderText, QColor("#a3a3a3"));
    palette.setColor(QPalette::Link, QColor("#d0d0d0"));
    palette.setColor(QPalette::LinkVisited, QColor("#b8b8b8"));
    palette.setColor(QPalette::Disabled, QPalette::Text, QColor("#858585"));
    palette.setColor(QPalette::Disabled, QPalette::ButtonText, QColor("#858585"));
    palette.setColor(QPalette::Disabled, QPalette::WindowText, QColor("#858585"));
    app.setPalette(palette);
}

void installDesktopLanguage(QApplication &app, const QSettings &settings, QTranslator &translator)
{
    const auto language = settings.value("language/locale", "zh_CN").toString();
    const bool english = language == "en" || (language == "system" && QLocale::system().language() != QLocale::Chinese);
#ifdef Q_OS_WIN
    app.setFont(QFont(english ? "Segoe UI" : "Microsoft YaHei UI", 10));
#endif
    const auto translations = QLibraryInfo::path(QLibraryInfo::TranslationsPath);
    const bool loaded = english ? translator.load(":/i18n/mosaicraft_en.qm")
                                : translator.load(":/i18n/qtbase_zh_CN.qm") ||
                                  translator.load("qtbase_zh_CN", translations) ||
                                  translator.load("qt_zh_CN", translations);
    if (loaded)
    {
        app.installTranslator(&translator);
    }
}
