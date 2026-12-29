#include "WindowsPortableSettings.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QSaveFile>

namespace
{
bool seedFile(const QString &source, const QString &destination, bool createEmpty, QString &error)
{
    QByteArray contents;
    if (QFileInfo::exists(source))
    {
        QFile input(source);
        if (input.open(QIODevice::ReadOnly))
        {
            contents = input.readAll();
        }
        if (!input.isOpen() || input.error() != QFileDevice::NoError)
        {
            error = QStringLiteral("无法读取用户配置“%1”。\n%2")
                        .arg(QDir::toNativeSeparators(source), input.errorString());
            return false;
        }
    }
    else if (!createEmpty)
    {
        return true;
    }

    QSaveFile output(destination);
    if (!output.open(QIODevice::WriteOnly) || output.write(contents) != contents.size() || !output.commit())
    {
        error = QStringLiteral("无法写入便携配置“%1”。\n%2")
                    .arg(QDir::toNativeSeparators(destination), output.errorString());
        return false;
    }
    return true;
}
}

QString windowsPortableSettingsFile(const QDir &executableDirectory)
{
    if (QFileInfo(executableDirectory.filePath("mosaicraft-portable.flag")).isFile())
    {
        return executableDirectory.filePath("mosaicraft.ini");
    }
    return {};
}

bool migrateWindowsPortableSettings(const QString &userFile, const QString &portableFile, QString &error)
{
    if (QFileInfo(portableFile).isFile())
    {
        return true;
    }

    QLockFile migrationLock(portableFile + ".migration.lock");
    if (!migrationLock.tryLock(5000))
    {
        error = QStringLiteral("无法初始化便携配置“%1”。请确认目录可写后重试。")
                    .arg(QDir::toNativeSeparators(portableFile));
        return false;
    }
    if (QFileInfo(portableFile).isFile())
    {
        return true;
    }

    // Publish the INI last so that a failed migration can be retried on the next launch.
    const auto userLibraries = QFileInfo(userFile).dir().filePath("libraries.json");
    const auto portableLibraries = QFileInfo(portableFile).dir().filePath("libraries.json");
    if (!QFileInfo::exists(portableLibraries) && !seedFile(userLibraries, portableLibraries, false, error))
    {
        return false;
    }
    return seedFile(userFile, portableFile, true, error);
}
