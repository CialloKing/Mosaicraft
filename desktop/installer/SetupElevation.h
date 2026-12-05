#pragma once

#include "SetupPlan.h"
#include <QLocalServer>
#include <QLocalSocket>
#include <QPointer>
#include <windows.h>
#include <shellapi.h>

class MachineInstall : public QObject {
    Q_OBJECT
public:
    using Launch = decltype(&ShellExecuteExW);
    explicit MachineInstall(Launch launch = ShellExecuteExW) : launch(launch) {}
    void start(const InstallPlan &plan, bool upgrade, HWND owner);
signals:
    void output(const QByteArray &bytes);
    void finished(DWORD status);
private:
    const Launch launch;
    QLocalServer server;
    QPointer<QLocalSocket> stream;
    DWORD hostPid = 0;
    void acceptLog();
};

int runMachineInstall(const QStringList &arguments);
