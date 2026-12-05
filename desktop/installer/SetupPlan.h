#pragma once

#include <QStringList>
#include <QList>
#include <QDateTime>
#include <optional>

struct InstallPlan {
    QString directory;
    bool allUsers = false;
    bool startMenu = true;
    bool desktop = false;
};

struct InstalledCopy {
    InstallPlan plan;
    QString version;
    QDateTime lastChanged;
};

QString setupFile(const QString &name);
qint64 requiredInstallBytes(const QString &mediaDirectory);
qint64 availableInstallBytes(const QString &directory);
bool validInstallDirectory(const QString &directory, bool allUsers);
bool installedAppIsRunning(const QString &directory);
QString installedAppPath(const QString &directory);
QString defaultDirectory(bool allUsers);
QString shortcutLocation(bool allUsers, bool desktop);
QString installedVersion(const QString &directory);
QList<InstalledCopy> installedCopies(std::optional<bool> allUsers = {});
bool sameDirectory(const QString &a, const QString &b);
bool olderVersion(const QString &installed, const QString &offered);
QStringList repositoryArguments();
QStringList serviceArguments(const InstallPlan &plan, bool upgrade, const QString &version);
void configureEngine(class QProcess &process);
