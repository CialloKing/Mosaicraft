#include "desktop/DesktopSmokeWindow.h"
#include "app/DesktopApplication.h"
#include "core/DesktopPreviewMemory.h"
#include "core/ProcessResources.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QSettings>
#include <QTemporaryDir>
#include <QTranslator>

int main(int argc, char *argv[])
{
    mosaicraft::configureOpenCvScheduling();
    QApplication app(argc, argv);
    configureDesktopApplication(app);
    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addOption({"smoke-test", "Run the desktop interaction checks (default)."});
    parser.addOption({"smoke-backend", "Exercise a specific preview or inference backend.", "backend"});
    parser.addOption({"capture-dir", "Save UI captures in this directory.", "directory"});
    parser.addOption({"suite", "Run one group: workspace, canvas, library, preview or export.", "name"});
    parser.process(app);
    const auto suite = parser.value("suite");
    const auto backend = parser.value("smoke-backend");
    const auto captures = parser.value("capture-dir");
    if ((!captures.isEmpty() && !QDir().mkpath(captures)) ||
        (parser.isSet("suite") && (suite.isEmpty() || parser.isSet("smoke-backend"))))
    {
        parser.showHelp(1);
    }

    mosaicraft::setDesktopMemoryTestSample({16 * mosaicraft::hostGiB, 12 * mosaicraft::hostGiB});
    const auto run = [&](auto check)
    {
        // Each group owns its settings, task history and library, including during package acceptance.
        QTemporaryDir scratch(QDir::current().filePath("desktop-smoke-XXXXXX"));
        const QDir root(scratch.path());
        if (!require(scratch.isValid() && root.mkdir("config"), "smoke workspace"))
        {
            return 1;
        }
        QSettings settings(root.filePath("config/smoke.ini"), QSettings::IniFormat);
        settings.setValue("preferences/backend", "cpu");
        settings.setValue("preferences/threads", 2);
        settings.setValue("general/cli", root.filePath("missing-cli.exe"));
        QTranslator translator;
        installDesktopLanguage(app, settings, translator);
        DesktopSmokeWindow window(settings, root, captures);
        window.show();
        return check(window);
    };
    if (parser.isSet("smoke-backend"))
    {
        return run([&](auto &window) { return window.checkBackend(backend); });
    }
    struct Suite
    {
        const char *name;
        int (DesktopSmokeWindow::*check)();
    };
    const Suite suites[] =
    {
        {"workspace", &DesktopSmokeWindow::workspace},
        {"canvas", &DesktopSmokeWindow::canvas},
        {"library", &DesktopSmokeWindow::library},
        {"preview", &DesktopSmokeWindow::preview},
        {"export", &DesktopSmokeWindow::exportProject},
        {"codecs", &DesktopSmokeWindow::exportImageFormats}
    };
    for (const auto &entry : suites)
    {
        if (suite.isEmpty() || suite == entry.name)
        {
            qInfo() << "Desktop smoke:" << entry.name;
            const int status = run([&](auto &window) { return (window.*entry.check)(); });
            if (status || !suite.isEmpty())
            {
                return status;
            }
        }
    }
    return require(suite.isEmpty(), "unknown desktop suite") ? 0 : 1;
}
