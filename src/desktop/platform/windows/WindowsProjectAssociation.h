#pragma once

class QSettings;
class QString;

bool setProjectFileAssociation(QSettings &classes, const QString &executable, bool enabled);
int updateWindowsProjectAssociation(bool enabled, bool allUsers);
