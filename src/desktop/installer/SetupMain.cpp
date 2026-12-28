#include "SetupPlan.h"
#include "SetupElevation.h"
#include "SetupWizard.h"

#include <QApplication>
#include <QLocale>
#include <QProcess>

int main(int argc, char **argv)
{
    if (argc > 1 && QByteArray(argv[1]) == "--machine-install") {
        QCoreApplication worker(argc, argv);
        return runMachineInstall(worker.arguments().mid(1));
    }
    QApplication app(argc, argv);
    const auto args = app.arguments().mid(1);
    QStringList cli = args;
    QStringList languages = QLocale::system().uiLanguages();
    for (int i = 0; i < cli.size(); ++i) {
        if ((cli[i] == "--lang" || cli[i] == "-g") && i + 1 < cli.size()) {
            languages = {cli.takeAt(i + 1)};
            cli.removeAt(i);
            break;
        }
        if (cli[i].startsWith("--lang=")) { languages = {cli.takeAt(i).mid(7)}; break; }
    }
    QStringList guiOptions;
    for (int i = 0; i < cli.size();) {
        if (cli[i] == "--verbose" || cli[i] == "-d" ||
            cli[i].startsWith("--cache-path=") || cli[i].startsWith("--cp="))
        {
            guiOptions << cli.takeAt(i);
        }
        else if ((cli[i] == "--cache-path" || cli[i] == "--cp") && i + 1 < cli.size())
        {
            guiOptions << cli.takeAt(i);
            guiOptions << cli.takeAt(i);
        }
        else
        {
            ++i;
        }
    }
    if (cli.isEmpty()) {
        makeSetupWizard(languages, guiOptions, installedCopies())->exec();
        return 0;
    }
    QProcess engine;
    configureEngine(engine);
    engine.setProcessChannelMode(QProcess::ForwardedChannels);
    engine.setInputChannelMode(QProcess::ForwardedInputChannel);
    engine.start(setupFile("engine.exe"), repositoryArguments() + withSetupCache(args));
    if (!engine.waitForStarted() || !engine.waitForFinished(-1) || engine.exitStatus() != QProcess::NormalExit) return 1;
    return engine.exitCode();
}
