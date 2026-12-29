#pragma once

#include <QDateTime>
#include <QList>
#include <QLockFile>
#include <QMap>
#include <QStringList>
#include <memory>
#include <optional>

namespace setup {
inline constexpr char desktopPackage[] = "org.mosaicraft.desktop";
inline constexpr char webPackage[] = "org.mosaicraft.webui";
inline constexpr char cropPackage[] = "org.mosaicraft.smartcrop";
}

struct InstallPlan {
    QString directory;
    bool allUsers = false;
    bool startMenu = true;
    bool desktop = false;
    bool webUi = false;
    bool smartCrop = false;
};

struct SetupPackage {
    QString version;
    qint64 bytes = 0;
    QString contentSha1;
};
using SetupPackages = QMap<QString, SetupPackage>;

struct InstalledCopy {
    InstallPlan plan;
    QString version;
    QDateTime lastChanged;
};

QString setupFile(const QString &name);
SetupPackages availablePackages(const QString &mediaDirectory);
SetupPackages installedPackages(const QString &directory);
QStringList selectedPackages(const InstallPlan &plan);
qint64 requiredInstallBytes(const QString &mediaDirectory, const SetupPackages &packages, const InstallPlan &plan);
bool componentsAvailable(const SetupPackages &packages, const InstallPlan &plan);
bool installationMatches(const InstallPlan &plan, const SetupPackages &available);
qint64 availableInstallBytes(const QString &directory);
bool validInstallDirectory(const QString &directory, bool allUsers);
bool installedAppIsRunning(const QString &directory);
QString installedAppPath(const QString &directory);
QString defaultDirectory(bool allUsers);
QString shortcutLocation(bool allUsers, bool desktop);
QList<InstalledCopy> installedCopies(std::optional<bool> allUsers = {});
bool sameDirectory(const QString &a, const QString &b);
bool canReplaceVersion(const QString &installed, const QString &offered);
bool canOverinstall(const InstallPlan &plan, const SetupPackages &available);
std::unique_ptr<QLockFile> preparePackageUpdate(const InstallPlan &plan, const SetupPackages &available, QString &error);
QStringList repositoryArguments();
QStringList withSetupCache(const QStringList &options);
QList<QStringList> installationCommands(const InstallPlan &plan, const SetupPackages &available, bool upgrade);
void configureEngine(class QProcess &process);
