#include "app/DesktopApplication.h"
#include "window/MainWindow.h"
#include "core/runtime/ProcessResources.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QSettings>
#include <QTranslator>

#ifdef Q_OS_WIN
#include "platform/windows/WindowsPortableSettings.h"
#include "platform/windows/WindowsProjectAssociation.h"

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
    configureDesktopApplication(app);

    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addPositionalArgument("file", "Desktop project (.mscproj), portable project (directory, project.json or index.html), or target image.");
    const QCommandLineOption settingsFile("settings-file", "Use a separate INI file and store the library list beside it.", "path");
    parser.addOption(settingsFile);
    parser.process(app);
    auto iniPath = parser.value(settingsFile);
#ifdef Q_OS_WIN
    if (iniPath.isEmpty())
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
    QTranslator translator;
    installDesktopLanguage(app, *settings, translator);

    MainWindow window(*settings);
    window.start(parser.positionalArguments().value(0));
    return app.exec();
}
