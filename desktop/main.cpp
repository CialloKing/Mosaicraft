#include "MainWindow.h"
#include "core/ProcessResources.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QFont>
#include <QIcon>
#include <QLibraryInfo>
#include <QLocale>
#include <QPalette>
#include <QSettings>
#include <QTemporaryDir>
#include <QTranslator>

#ifdef Q_OS_WIN
#include "WindowsPortableSettings.h"
#include "WindowsProjectAssociation.h"

#include <QFileInfo>
#include <QMessageBox>
#endif

int main(int argc, char *argv[])
{
    mosaicraft::configureOpenCvScheduling();
#ifdef Q_OS_WIN
    if (argc == 2)
    {
        const QByteArray option(argv[1]);
        if (option == "--register-project-file" || option == "--unregister-project-file")
        {
            const QCoreApplication app(argc, argv);
            return updateWindowsProjectAssociation(option == "--register-project-file");
        }
    }
#endif
    QApplication app(argc, argv);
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

    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addPositionalArgument("file", "Desktop project (.mscproj), portable project (directory, project.json or index.html), or target image.");
    const QCommandLineOption settingsFile("settings-file", "Use a separate INI file and store the library list beside it.", "path");
    parser.addOption(settingsFile);
    parser.addOption({"smoke-test", "Run local UI smoke checks without user settings."});
    parser.addOption({"smoke-backend", "Check preview on cuda, vulkan or auto, or test CPU smart crop with cpu.", "backend"});
    parser.addOption({"capture-dir", "Save smoke-test workspace captures in this folder.", "directory"});
    parser.process(app);
    const bool smoke = parser.isSet("smoke-test") || parser.isSet("capture-dir") || parser.isSet("smoke-backend");
    auto iniPath = parser.value(settingsFile);
    std::unique_ptr<QTemporaryDir> scratch;
    if (smoke)
    {
        scratch = std::make_unique<QTemporaryDir>();
        if (!scratch->isValid())
        {
            return 1;
        }
        iniPath = QDir(scratch->path()).filePath("smoke.ini");
    }
#ifdef Q_OS_WIN
    else if (iniPath.isEmpty())
    {
        iniPath = windowsPortableSettingsFile(QDir(QCoreApplication::applicationDirPath()));
        if (!iniPath.isEmpty() && !QFileInfo(iniPath).isFile())
        {
            const QSettings userSettings(QSettings::IniFormat, QSettings::UserScope, app.organizationName(), app.applicationName());
            QString error;
            if (!migrateWindowsPortableSettings(userSettings.fileName(), iniPath, error))
            {
                QMessageBox::critical(nullptr, app.applicationName(), error);
                return 1;
            }
        }
    }
#endif
    auto settings = iniPath.isEmpty()
        ? std::make_unique<QSettings>(QSettings::IniFormat, QSettings::UserScope, app.organizationName(), app.applicationName())
        : std::make_unique<QSettings>(iniPath, QSettings::IniFormat);
    const auto language = settings->value("language/locale", "zh_CN").toString();
    const bool english = language == "en" || (language == "system" && QLocale::system().language() != QLocale::Chinese);
#ifdef Q_OS_WIN
    app.setFont(QFont(english ? "Segoe UI" : "Microsoft YaHei UI", 10));
#endif
    const auto translations = QLibraryInfo::path(QLibraryInfo::TranslationsPath);
    QTranslator translator;
    const bool loaded = english ? translator.load(":/i18n/mosaicraft_en.qm")
                                : translator.load(":/i18n/qtbase_zh_CN.qm") ||
                                  translator.load("qtbase_zh_CN", translations) ||
                                  translator.load("qt_zh_CN", translations);
    if (loaded)
    {
        app.installTranslator(&translator);
    }

    MainWindow window(*settings);
    if (smoke)
    {
        window.show();
        return window.smokeTest(parser.value("capture-dir"), parser.value("smoke-backend"));
    }
    window.start(parser.positionalArguments().value(0));
    return app.exec();
}
