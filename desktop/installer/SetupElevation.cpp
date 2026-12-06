#include "SetupElevation.h"
#include "SetupProtocol.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QUuid>
#include <QWinEventNotifier>
#include <cstdio>
#include <shlobj.h>

void MachineInstall::acceptLog()
{
    if (!hostPid) return;
    while (auto socket = server.nextPendingConnection()) {
        ULONG sender = 0;
        if (!GetNamedPipeClientProcessId(reinterpret_cast<HANDLE>(socket->socketDescriptor()), &sender) ||
            sender != hostPid || stream) {
            socket->deleteLater();
            continue;
        }
        stream = socket;
        connect(socket, &QLocalSocket::readyRead, this, [this, socket]{ emit output(socket->readAll()); });
        emit output(socket->readAll());
    }
}

void MachineInstall::start(const InstallPlan &plan, bool upgrade, HWND owner)
{
    const auto channel = QUuid::createUuid().toString();
    connect(&server, &QLocalServer::newConnection, this, &MachineInstall::acceptLog, Qt::UniqueConnection);
    if (!server.listen(QString::fromWCharArray(setup::pipePrefix) + channel)) {
        emit output(server.errorString().toUtf8());
        emit finished(ERROR_OPEN_FAILED);
        return;
    }
    const int choices = int(plan.startMenu) | (int(plan.desktop) << 1) |
        (int(plan.webUi) << 2) | (int(plan.smartCrop) << 3);
    // Every argument is a single ASCII token, including paths with spaces or non-ASCII characters.
    const auto path = plan.directory.toUtf8().toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
    const auto parameters = QStringList{QString::fromWCharArray(setup::machineOption), channel,
        upgrade ? "update" : "install", QString::number(choices), QString::fromLatin1(path)}.join(' ').toStdWString();
    const QString mediaPath = qEnvironmentVariable("MOSAICRAFT_SETUP_MEDIA");
    const auto media = QDir::toNativeSeparators(mediaPath).toStdWString();
    SHELLEXECUTEINFOW request{sizeof(SHELLEXECUTEINFOW)};
    request.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    request.hwnd = owner;
    request.lpVerb = L"runas";
    request.lpFile = media.c_str();
    request.lpParameters = parameters.c_str();
    request.nShow = SW_HIDE;
    const bool validMedia = !mediaPath.isEmpty() && QDir::isAbsolutePath(mediaPath);
    if (!validMedia || !launch(&request)) {
        const DWORD error = !validMedia ? ERROR_FILE_NOT_FOUND : GetLastError();
        server.close();
        emit finished(error);
        return;
    }
    const HANDLE process = request.hProcess;
    hostPid = GetProcessId(process);
    acceptLog();
    auto done = new QWinEventNotifier(process, this);
    connect(done, &QWinEventNotifier::activated, this, [this, done, process] {
        done->setEnabled(false);
        done->deleteLater();
        DWORD status = ERROR_GEN_FAILURE;
        GetExitCodeProcess(process, &status);
        CloseHandle(process);
        acceptLog();
        if (stream) {
            emit output(stream->readAll());
            stream->deleteLater();
            stream.clear();
        }
        server.close();
        hostPid = 0;
        emit finished(status);
    });
}

int runMachineInstall(const QStringList &args)
{
    if (!IsUserAnAdmin()) return ERROR_ELEVATION_REQUIRED;
    if (args.size() != 5 || QUuid(args[1]).isNull() || (args[2] != "install" && args[2] != "update"))
        return ERROR_INVALID_PARAMETER;
    bool flagsOk = false;
    const auto choices = args[3].toUInt(&flagsOk);
    if (!flagsOk || choices > 15 || QString::number(choices) != args[3]) return ERROR_INVALID_PARAMETER;
    const bool upgrade = args[2] == "update";
    const auto bytes = QByteArray::fromBase64(args[4].toLatin1(), QByteArray::Base64UrlEncoding | QByteArray::AbortOnBase64DecodingErrors);
    const QString dir = QString::fromUtf8(bytes);
    if (dir.contains(QChar::Null) || !QDir::isAbsolutePath(dir) || QDir(dir).isRoot() ||
        QDir::cleanPath(dir) != dir || dir.startsWith("//") || QFileInfo(dir).isFile()) return ERROR_BAD_PATHNAME;
    const auto packages = availablePackages(QCoreApplication::applicationDirPath());
    const QString version = packages.value(setup::desktopPackage).version;
    const InstallPlan plan{dir, true, bool(choices & 1), bool(choices & 2), bool(choices & 4), bool(choices & 8)};
    if (version.isEmpty() || !componentsAvailable(packages, plan)) return ERROR_INVALID_DATA;
    std::unique_ptr<QLockFile> updateLock;
    if (upgrade) {
        // Only a machine-wide installation registered by the installer can supply a maintenance tool.
        if (!canOverinstall(plan, packages)) return ERROR_UNKNOWN_PRODUCT;
        QString error;
        updateLock = preparePackageUpdate(plan, packages, error);
        if (!updateLock) {
            std::fprintf(stderr, "%s\n", qPrintable(error));
            return ERROR_INSTALL_FAILURE;
        }
    } else if (QFileInfo::exists(dir + "/components.xml") || QFileInfo::exists(dir + "/MosaicraftMaintenance.exe")) {
        return ERROR_PRODUCT_VERSION;
    }

    QProcess engine;
    configureEngine(engine);
    engine.setProcessChannelMode(QProcess::ForwardedChannels);
    QStringList options{"--verbose", "--cache-path", setupFile("cache")};
    const auto program = upgrade ? dir + "/MosaicraftMaintenance.exe" : setupFile("engine.exe");
    for (const auto &command : installationCommands(plan, packages, upgrade)) {
        engine.start(program, options + command);
        if (!engine.waitForStarted() || !engine.waitForFinished(-1) || engine.exitStatus() != QProcess::NormalExit) {
            std::fprintf(stderr, "%s\n", qPrintable(engine.errorString()));
            return ERROR_INSTALL_FAILURE;
        }
        if (engine.exitCode() != 0) return engine.exitCode();
    }
    return installationMatches(plan, packages) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
}
