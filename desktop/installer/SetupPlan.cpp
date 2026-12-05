#include "SetupPlan.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSettings>
#include <QStorageInfo>
#include <QRegularExpression>
#include <QUrl>
#include <QVersionNumber>
#include <QXmlStreamReader>
#include <algorithm>
#include <limits>
#include <windows.h>
#include <shlobj.h>
#include <tlhelp32.h>

namespace {
QString folder(REFKNOWNFOLDERID id)
{
    PWSTR path = nullptr;
    if (FAILED(SHGetKnownFolderPath(id, 0, nullptr, &path))) return {};
    QString result = QDir::fromNativeSeparators(QString::fromWCharArray(path));
    CoTaskMemFree(path);
    return result;
}
}

QString setupFile(const QString &name)
{
    return QDir(QCoreApplication::applicationDirPath()).filePath(name);
}

qint64 requiredInstallBytes(const QString &mediaDirectory)
{
    const QDir media(mediaDirectory);
    QFile updates(media.filePath("repository/Updates.xml"));
    if (!updates.open(QIODevice::ReadOnly)) return -1;
    const auto engineBytes = QFileInfo(media.filePath("engine.exe")).size();
    QXmlStreamReader xml(&updates);
    while (!xml.atEnd()) {
        xml.readNext();
        if (!xml.isStartElement() || xml.name() != u"PackageUpdate") continue;
        QString name;
        qint64 payloadBytes = 0;
        while (xml.readNextStartElement()) {
            if (xml.name() == u"Name") name = xml.readElementText();
            else {
                if (xml.name() == u"UpdateFile")
                    payloadBytes = xml.attributes().value(u"UncompressedSize").toLongLong();
                xml.skipCurrentElement();
            }
        }
        // IFW also installs the maintenance executable alongside the unpacked component.
        if (!xml.hasError() && name == "org.mosaicraft.desktop" && payloadBytes > 0 &&
            payloadBytes <= (std::numeric_limits<qint64>::max)() - engineBytes)
            return payloadBytes + engineBytes;
    }
    return -1;
}

qint64 availableInstallBytes(const QString &directory)
{
    QFileInfo parent(directory);
    while (!parent.exists()) {
        const auto above = parent.absolutePath();
        if (above == parent.absoluteFilePath()) return -1;
        parent.setFile(above);
    }
    if (!parent.isDir()) return -1;
    const QStorageInfo volume(parent.absoluteFilePath());
    return volume.isReady() && volume.isValid() ? volume.bytesAvailable() : -1;
}

bool validInstallDirectory(const QString &path, bool allUsers)
{
    static const QRegularExpression drivePrefix(QStringLiteral("^[A-Za-z]:/"));
    static const QRegularExpression forbidden(QStringLiteral("[<>:\"|?*\\x00-\\x1f]"));
    const bool local = drivePrefix.match(path).hasMatch();
    const bool network = !allUsers && path.startsWith("//") && path.count('/') >= 4;
    if ((!local && !network) || forbidden.match(local ? path.mid(2) : path).hasMatch() ||
        QDir(path).isRoot()) return false;
    QFileInfo parent(path);
    while (!parent.exists()) {
        const auto name = parent.fileName();
        if (name.isEmpty() || name.endsWith('.') || name.endsWith(' ')) return false;
        parent.setFile(parent.absolutePath());
    }
    return parent.isDir();
}

QString installedAppPath(const QString &directory)
{
    const QDir root(directory);
    const QString direct = root.filePath("MosaicraftDesktop.exe");
    return QFileInfo::exists(direct) ? direct : root.filePath("bin/MosaicraftDesktop.exe");
}

bool installedAppIsRunning(const QString &directory)
{
    const QString app = installedAppPath(directory);
    const QString cli = QFileInfo(app).absolutePath() + "/mosaicraft.exe";
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W entry{sizeof(PROCESSENTRY32W)};
    bool running = false;
    for (BOOL more = Process32FirstW(snapshot, &entry); more && !running; more = Process32NextW(snapshot, &entry)) {
        const auto name = QString::fromWCharArray(entry.szExeFile).toLower();
        if (name != "mosaicraftdesktop.exe" && name != "mosaicraft.exe") continue;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
        if (!process) continue;
        QString path(32768, Qt::Uninitialized);
        DWORD length = DWORD(path.size());
        if (QueryFullProcessImageNameW(process, 0, reinterpret_cast<wchar_t *>(path.data()), &length)) {
            path.truncate(length);
            running = sameDirectory(path, app) || sameDirectory(path, cli);
        }
        CloseHandle(process);
    }
    CloseHandle(snapshot);
    return running;
}

QString defaultDirectory(bool allUsers)
{
    const QString base = folder(allUsers ? FOLDERID_ProgramFiles : FOLDERID_UserProgramFiles);
    return base.isEmpty() ? QString() : base + "/Mosaicraft";
}

QString shortcutLocation(bool allUsers, bool desktop)
{
    const QString base = desktop ? folder(allUsers ? FOLDERID_PublicDesktop : FOLDERID_Desktop)
                                 : folder(allUsers ? FOLDERID_CommonPrograms : FOLDERID_Programs);
    return base.isEmpty() ? QString() : base + (desktop ? "/Mosaicraft.lnk" : "/Mosaicraft/Mosaicraft.lnk");
}

bool sameDirectory(const QString &a, const QString &b)
{
    return QDir::cleanPath(QDir::fromNativeSeparators(a)).compare(
        QDir::cleanPath(QDir::fromNativeSeparators(b)), Qt::CaseInsensitive) == 0;
}

bool olderVersion(const QString &installed, const QString &offered)
{
    const auto old = QVersionNumber::fromString(installed);
    const auto next = QVersionNumber::fromString(offered);
    return !old.isNull() && !next.isNull() && old.normalized() < next.normalized();
}

QString installedVersion(const QString &directory)
{
    QFile manifest(QDir(directory).filePath("components.xml"));
    if (!manifest.open(QIODevice::ReadOnly)) return {};
    QXmlStreamReader xml(&manifest);
    while (!xml.atEnd()) {
        xml.readNext();
        if (!xml.isStartElement() || xml.name() != u"Package") continue;
        QString name, version;
        while (xml.readNextStartElement()) {
            if (xml.name() == u"Name") name = xml.readElementText();
            else if (xml.name() == u"Version") version = xml.readElementText();
            else xml.skipCurrentElement();
        }
        if (name == "org.mosaicraft.desktop" && !xml.hasError()) return version;
    }
    return {};
}

QList<InstalledCopy> installedCopies(std::optional<bool> allUsers)
{
    QList<InstalledCopy> copies;
    for (bool shared : {false, true}) {
        if (allUsers && shared != *allUsers) continue;
        const QString hive = shared ? "HKEY_LOCAL_MACHINE" : "HKEY_CURRENT_USER";
        for (auto format : {QSettings::Registry64Format, QSettings::Registry32Format}) {
            QSettings apps(hive + "\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall", format);
            for (const auto &key : apps.childGroups()) {
                const QString prefix = key + '/';
                if (apps.value(prefix + "DisplayName").toString() != "Mosaicraft Desktop" ||
                    apps.value(prefix + "Publisher").toString() != "Mosaicraft") continue;
                const QString dir = QDir::fromNativeSeparators(apps.value(prefix + "InstallLocation").toString());
                if (!QDir::isAbsolutePath(dir) || !QFileInfo::exists(dir + "/MosaicraftMaintenance.exe")) continue;
                if (std::any_of(copies.cbegin(), copies.cend(), [&](const auto &c) {
                    return c.plan.allUsers == shared && sameDirectory(dir, c.plan.directory);
                })) continue;
                const QString version = installedVersion(dir);
                if (version.isEmpty()) continue;
                QSettings settings(dir + "/mosaicraft-install.ini", QSettings::IniFormat);
                // Before shortcut choices existed every setup created a Start menu entry only.
                copies.append({{dir, shared, settings.value("StartMenu", true).toBool(),
                                settings.value("DesktopShortcut", false).toBool()}, version,
                               QFileInfo(dir + "/components.xml").lastModified()});
            }
        }
    }
    return copies;
}

QStringList repositoryArguments()
{
    return {"--set-temp-repository", QUrl::fromLocalFile(setupFile("repository") + '/').toString(QUrl::FullyEncoded)};
}

QStringList serviceArguments(const InstallPlan &p, bool upgrade, const QString &version)
{
    QStringList args = repositoryArguments();
    args << "--accept-licenses" << "--default-answer" << "--confirm-command";
    if (!upgrade) args << "--root" << p.directory;
    args << (upgrade ? "update" : "install") << "org.mosaicraft.desktop"
         << ("AllUsers=" + QString(p.allUsers ? "true" : "false"))
         << ("MosaicraftStartMenu=" + QString(p.startMenu ? "true" : "false"))
         << ("MosaicraftDesktopShortcut=" + QString(p.desktop ? "true" : "false"))
         << ("ProductVersion=" + version);
    return args;
}

void configureEngine(QProcess &process)
{
    process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags |= CREATE_NO_WINDOW;
    });
}
