#include "DesktopApplication.h"

#include <QApplication>
#include <QFont>
#include <QIcon>
#include <QLibraryInfo>
#include <QLocale>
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
