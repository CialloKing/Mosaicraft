#pragma once

#include "SetupElevation.h"
#include "SetupPlan.h"
#include <QDialog>
#include <QStringList>
#include <memory>

std::unique_ptr<QDialog> makeSetupWizard(const QStringList &uiLanguages, const QStringList &engineOptions,
                                       const QList<InstalledCopy> &copies,
                                       MachineInstall::Launch elevate = ShellExecuteExW);
