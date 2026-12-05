#pragma once

#include "SetupElevation.h"
#include <QDialog>
#include <QStringList>
#include <memory>

std::unique_ptr<QDialog> makeSetupWizard(const QStringList &uiLanguages, const QStringList &engineOptions = {},
                                       MachineInstall::Launch elevate = ShellExecuteExW);
