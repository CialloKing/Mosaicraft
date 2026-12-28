#include "SetupPlan.h"

#include <QCoreApplication>
#include <QDir>
#include <QDomDocument>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSaveFile>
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

static SetupPackages readPackages(const QString &file, QLatin1StringView element)
{
    QFile input(file);
    if (!input.open(QIODevice::ReadOnly)) return {};
    SetupPackages packages;
    QXmlStreamReader xml(&input);
    while (!xml.atEnd()) {
        xml.readNext();
        if (!xml.isStartElement() || xml.name() != element) continue;
        QString name;
        SetupPackage package;
        while (xml.readNextStartElement()) {
            if (xml.name() == u"Name") name = xml.readElementText();
            else if (xml.name() == u"Version") package.version = xml.readElementText();
            else if (xml.name() == u"ContentSha1") package.contentSha1 = xml.readElementText();
            else {
                if (xml.name() == u"UpdateFile")
                    package.bytes = xml.attributes().value(u"UncompressedSize").toLongLong();
                xml.skipCurrentElement();
            }
        }
        if (!name.isEmpty() && !package.version.isEmpty()) packages.insert(name, package);
    }
    return xml.hasError() ? SetupPackages() : packages;
}

SetupPackages availablePackages(const QString &mediaDirectory)
{
    return readPackages(QDir(mediaDirectory).filePath("repository/Updates.xml"), QLatin1StringView("PackageUpdate"));
}

SetupPackages installedPackages(const QString &directory)
{
    return readPackages(QDir(directory).filePath("components.xml"), QLatin1StringView("Package"));
}

QStringList selectedPackages(const InstallPlan &plan)
{
    QStringList selected{setup::desktopPackage};
    if (plan.webUi) selected << setup::webPackage;
    if (plan.smartCrop) selected << setup::cropPackage;
    return selected;
}

qint64 requiredInstallBytes(const QString &mediaDirectory, const SetupPackages &packages, const InstallPlan &plan)
{
    // IFW installs a maintenance executable in addition to the unpacked components.
    qint64 bytes = QFileInfo(QDir(mediaDirectory).filePath("engine.exe")).size();
    for (const auto &id : selectedPackages(plan)) {
        const auto part = packages.value(id).bytes;
        if (part <= 0 || part > (std::numeric_limits<qint64>::max)() - bytes) return -1;
        bytes += part;
    }
    return bytes;
}

bool componentsAvailable(const SetupPackages &packages, const InstallPlan &plan)
{
    return (!plan.webUi || packages.contains(setup::webPackage)) &&
           (!plan.smartCrop || packages.contains(setup::cropPackage));
}

bool installationMatches(const InstallPlan &plan, const SetupPackages &available)
{
    const auto installed = installedPackages(plan.directory);
    const auto selected = selectedPackages(plan);
    for (const auto &id : selected) {
        const auto actual = installed.value(id);
        const auto expected = available.value(id);
        if (!installed.contains(id) || actual.version != expected.version ||
            (!expected.contentSha1.isEmpty() && actual.contentSha1 != expected.contentSha1)) return false;
    }
    for (const auto id : {setup::webPackage, setup::cropPackage}) {
        if (available.contains(id) && !selected.contains(id) && installed.contains(id)) return false;
    }
    return true;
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
    const auto bin = QFileInfo(app).dir();
    const auto cli = bin.filePath("mosaicraft.exe");
    const auto web = bin.filePath("MosaicraftWebUI.exe");
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W entry{sizeof(PROCESSENTRY32W)};
    bool running = false;
    for (BOOL more = Process32FirstW(snapshot, &entry); more && !running; more = Process32NextW(snapshot, &entry)) {
        const auto name = QString::fromWCharArray(entry.szExeFile).toLower();
        if (name != "mosaicraftdesktop.exe" && name != "mosaicraft.exe" && name != "mosaicraftwebui.exe") continue;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
        if (!process) continue;
        QString path(32768, Qt::Uninitialized);
        DWORD length = DWORD(path.size());
        if (QueryFullProcessImageNameW(process, 0, reinterpret_cast<wchar_t *>(path.data()), &length)) {
            path.truncate(length);
            running = sameDirectory(path, app) || sameDirectory(path, cli) || sameDirectory(path, web);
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

bool canReplaceVersion(const QString &installed, const QString &offered)
{
    qsizetype installedSuffix = 0, offeredSuffix = 0;
    const auto old = QVersionNumber::fromString(installed, &installedSuffix);
    const auto next = QVersionNumber::fromString(offered, &offeredSuffix);
    return !old.isNull() && !next.isNull() && installedSuffix == installed.size() && offeredSuffix == offered.size() &&
        old.normalized() <= next.normalized();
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
                const auto packages = installedPackages(dir);
                const QString version = packages.value(setup::desktopPackage).version;
                if (version.isEmpty()) continue;
                QSettings settings(dir + "/mosaicraft-install.ini", QSettings::IniFormat);
                // Before shortcut choices existed every setup created a Start menu entry only.
                copies.append({{dir, shared, settings.value("StartMenu", true).toBool(),
                                settings.value("DesktopShortcut", false).toBool(),
                                packages.contains(setup::webPackage), packages.contains(setup::cropPackage)}, version,
                               QFileInfo(dir + "/components.xml").lastModified()});
            }
        }
    }
    return copies;
}

bool canOverinstall(const InstallPlan &plan, const SetupPackages &available)
{
    const auto version = available.value(setup::desktopPackage).version;
    const auto copies = installedCopies(plan.allUsers);
    return std::any_of(copies.cbegin(), copies.cend(), [&](const auto &copy) {
        return sameDirectory(copy.plan.directory, plan.directory) && canReplaceVersion(copy.version, version);
    });
}

std::unique_ptr<QLockFile> preparePackageUpdate(const InstallPlan &plan, const SetupPackages &available, QString &error)
{
    const QDir target(plan.directory);
    auto lock = std::make_unique<QLockFile>(target.filePath(".mosaicraft-setup.lock"));
    lock->setStaleLockTime(0);
    if (!lock->tryLock()) {
        error = "Another installer is using the target directory, or the directory is not writable.";
        return {};
    }
    if (installedAppIsRunning(plan.directory)) {
        error = "Close the running Mosaicraft processes before replacing this installation.";
        return {};
    }

    QFile manifest(target.filePath("components.xml"));
    QDomDocument document;
    if (QFileInfo(manifest).isSymLink() || !manifest.open(QIODevice::ReadOnly) ||
        !document.setContent(&manifest) || document.documentElement().tagName() != "Packages") {
        error = "Could not read the installed component list: " + manifest.fileName();
        return {};
    }
    manifest.close();

    const auto selected = selectedPackages(plan);
    bool foundDesktop = false;
    bool changed = false;
    for (auto component = document.documentElement().firstChildElement("Package"); !component.isNull();
         component = component.nextSiblingElement("Package")) {
        const auto id = component.firstChildElement("Name").text();
        if (!selected.contains(id)) continue;
        const auto offered = available.value(id);
        if (!canReplaceVersion(component.firstChildElement("Version").text(), offered.version) ||
            offered.contentSha1.isEmpty()) {
            error = "This package cannot replace the installed component: " + id;
            return {};
        }
        foundDesktop = foundDesktop || id == setup::desktopPackage;
        // IFW compares these update markers even when the requested payload is already installed.
        // Keep the component version and uninstall records so IFW can perform its normal update.
        for (const auto tag : {"ContentSha1", "LastUpdateDate"}) {
            const auto marker = component.firstChildElement(tag);
            if (!marker.isNull()) {
                component.removeChild(marker);
                changed = true;
            }
        }
    }
    if (!foundDesktop) {
        error = "The Mosaicraft Desktop component is missing from the installed component list.";
        return {};
    }
    if (changed) {
        QSaveFile output(manifest.fileName());
        const auto xml = document.toByteArray(2);
        if (!output.open(QIODevice::WriteOnly) || output.write(xml) != xml.size() || !output.commit()) {
            error = "Could not prepare the installed component list: " + output.errorString();
            return {};
        }
    }
    return lock;
}

QStringList repositoryArguments()
{
    return {"--set-temp-repository", QUrl::fromLocalFile(setupFile("repository") + '/').toString(QUrl::FullyEncoded)};
}

QStringList withSetupCache(const QStringList &options)
{
    for (const auto &option : options)
    {
        if (option == "--cache-path" || option == "--cp" ||
            option.startsWith("--cache-path=") || option.startsWith("--cp="))
        {
            return options;
        }
    }
    // IFW remembers this path and recreates it on uninstall. Using the host's unique
    // temporary directory directly lets IFW remove it without leaving an empty parent.
    const auto cache = qEnvironmentVariableIsSet("MOSAICRAFT_SETUP_MEDIA")
        ? QCoreApplication::applicationDirPath() : setupFile("cache");
    return QStringList() << "--cache-path" << cache << options;
}

QList<QStringList> installationCommands(const InstallPlan &plan, const SetupPackages &available, bool upgrade)
{
    const auto selected = selectedPackages(plan);
    const auto settings = QStringList{"AllUsers=" + QString(plan.allUsers ? "true" : "false"),
        "MosaicraftStartMenu=" + QString(plan.startMenu ? "true" : "false"),
        "MosaicraftDesktopShortcut=" + QString(plan.desktop ? "true" : "false")};
    const auto options = repositoryArguments() + QStringList{"--accept-licenses", "--default-answer", "--confirm-command"};
    if (!upgrade) return {options + QStringList{"--root", plan.directory, "install"} + selected + settings};

    const auto installed = installedPackages(plan.directory);
    QList<QStringList> commands;
    QStringList update, add, remove;
    for (const auto &id : selected) {
        if (!installed.contains(id)) add << id;
        else update << id;
    }
    for (const auto id : {setup::webPackage, setup::cropPackage}) {
        if (available.contains(id) && installed.contains(id) && !selected.contains(id)) remove << id;
    }
    // IFW uses separate maintenance commands to update installed packages and add new ones.
    if (!update.isEmpty()) commands << (options + QStringList{"update"} + update + settings);
    if (!add.isEmpty()) commands << (options + QStringList{"install"} + add + settings);
    if (!remove.isEmpty()) commands << (options + QStringList{"remove"} + remove + settings);
    return commands;
}

void configureEngine(QProcess &process)
{
    process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags |= CREATE_NO_WINDOW;
    });
}
