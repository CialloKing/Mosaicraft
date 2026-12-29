#include "WindowsProjectAssociation.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QSettings>

#include <windows.h>
#include <shlobj_core.h>

namespace
{
void removeEmptyKey(HKEY hive, const wchar_t *path)
{
    // QSettings::remove can delete entire subtrees. The extension is shared with other applications.
    HKEY key = nullptr;
    if (RegOpenKeyExW(hive, path, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS)
    {
        return;
    }
    DWORD children = 0, values = 0;
    const auto status = RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, &children, nullptr, nullptr,
                                         &values, nullptr, nullptr, nullptr, nullptr);
    RegCloseKey(key);
    if (status == ERROR_SUCCESS && !children && !values)
    {
        RegDeleteKeyExW(hive, path, KEY_WOW64_64KEY, 0);
    }
}
}

bool setProjectFileAssociation(QSettings &classes, const QString &executable, bool enabled)
{
    const auto programId = QStringLiteral("Mosaicraft.Project");
    const auto defaultHandler = QStringLiteral(".mscproj/Default");
    const auto openWith = QStringLiteral(".mscproj/OpenWithProgids/") + programId;
    const auto openCommand = programId + QStringLiteral("/shell/open/command/Default");
    const auto program = QDir::toNativeSeparators(executable);
    const auto command = QStringLiteral("\"%1\" \"%2\"").arg(program, QStringLiteral("%1"));
    const auto current = classes.value(defaultHandler).toString();

    if (enabled)
    {
        const auto icon = QFileInfo(executable).dir().filePath(QStringLiteral("mosaicraft-project-icon.ico"));
        classes.setValue(programId + QStringLiteral("/Default"), QStringLiteral("Mosaicraft Project"));
        classes.setValue(programId + QStringLiteral("/DefaultIcon/Default"),
                         QStringLiteral("\"%1\",0").arg(QDir::toNativeSeparators(icon)));
        classes.setValue(openCommand, command);
        classes.setValue(openWith, QStringLiteral(""));
        if (current.isEmpty())
        {
            classes.setValue(defaultHandler, programId);
        }
    }
    else if (classes.value(openCommand).toString().compare(command, Qt::CaseInsensitive) == 0)
    {
        // Another installation may already own the application command.
        if (current.compare(programId, Qt::CaseInsensitive) == 0)
        {
            classes.remove(defaultHandler);
        }
        classes.remove(openWith);
        classes.remove(programId);
    }

    classes.sync();
    return classes.status() == QSettings::NoError;
}

int updateWindowsProjectAssociation(bool enabled, bool allUsers)
{
    const auto root = allUsers ? QStringLiteral("HKEY_LOCAL_MACHINE\\Software\\Classes")
                               : QStringLiteral("HKEY_CURRENT_USER\\Software\\Classes");
    QSettings classes(root, QSettings::Registry64Format);
    if (!setProjectFileAssociation(classes, QCoreApplication::applicationFilePath(), enabled))
    {
        qCritical("Could not update the .mscproj file association");
        return 1;
    }
    if (!enabled)
    {
        const auto hive = allUsers ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
        removeEmptyKey(hive, L"Software\\Classes\\.mscproj\\OpenWithProgids");
        removeEmptyKey(hive, L"Software\\Classes\\.mscproj");
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return 0;
}
