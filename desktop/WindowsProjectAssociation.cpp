#include "WindowsProjectAssociation.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QSettings>

#include <windows.h>
#include <shlobj_core.h>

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
        if (current.isEmpty()) classes.setValue(defaultHandler, programId);
    }
    else if (classes.value(openCommand).toString().compare(command, Qt::CaseInsensitive) == 0)
    {
        // Another installation may already own the application command.
        if (current.compare(programId, Qt::CaseInsensitive) == 0) classes.remove(defaultHandler);
        classes.remove(openWith);
        classes.remove(programId);
    }

    classes.sync();
    return classes.status() == QSettings::NoError;
}

int updateWindowsProjectAssociation(bool enabled)
{
    QSettings classes(QStringLiteral("HKEY_CURRENT_USER\\Software\\Classes"), QSettings::NativeFormat);
    if (!setProjectFileAssociation(classes, QCoreApplication::applicationFilePath(), enabled))
    {
        qCritical("Could not update the current user's .mscproj file association");
        return 1;
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return 0;
}
