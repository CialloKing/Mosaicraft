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
    palette.setColor(QPalette::Window, QColor("#535353"));
    palette.setColor(QPalette::Base, QColor("#454545"));
    palette.setColor(QPalette::AlternateBase, QColor("#4c4c4c"));
    palette.setColor(QPalette::Button, QColor("#535353"));
    palette.setColor(QPalette::WindowText, QColor("#ededed"));
    palette.setColor(QPalette::Text, QColor("#ededed"));
    palette.setColor(QPalette::ButtonText, QColor("#ededed"));
    palette.setColor(QPalette::Highlight, QColor("#1473e6"));
    palette.setColor(QPalette::HighlightedText, QColor("#ffffff"));
    palette.setColor(QPalette::ToolTipBase, QColor("#424242"));
    palette.setColor(QPalette::ToolTipText, QColor("#f0f0f0"));
    palette.setColor(QPalette::PlaceholderText, QColor("#a8a8a8"));
    palette.setColor(QPalette::Link, QColor("#6cb4ff"));
    palette.setColor(QPalette::LinkVisited, QColor("#549ce8"));
    palette.setColor(QPalette::Disabled, QPalette::Text, QColor("#9a9a9a"));
    palette.setColor(QPalette::Disabled, QPalette::ButtonText, QColor("#9a9a9a"));
    palette.setColor(QPalette::Disabled, QPalette::WindowText, QColor("#9a9a9a"));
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
