#pragma once

#include "SetupElevation.h"
#include "SetupPlan.h"
#include <QDialog>
#include <QStringList>
#include <memory>

std::unique_ptr<QDialog> makeSetupWizard(const QStringList &uiLanguages, const QStringList &engineOptions = {},
                                       MachineInstall::Launch elevate = ShellExecuteExW,
                                       const QList<InstalledCopy> &copies = installedCopies());
