#pragma once

class QDir;
class QString;

QString windowsPortableSettingsFile(const QDir &executableDirectory);
bool migrateWindowsPortableSettings(const QString &userFile, const QString &portableFile, QString &error);
