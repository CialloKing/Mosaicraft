#pragma once

#include <QString>
#include <optional>

class QSettings;

QString defaultLibraryDirectory(const QSettings &settings);
QString defaultLibraryDatabase(const QSettings &settings);
QString normalizedLibraryPath(const QString &path);
bool sameLibraryPath(const QString &a, const QString &b);
bool isManagedLibraryRoot(const QString &root);
QString libraryDatabaseAt(const QString &root, std::optional<bool> managed = std::nullopt);
QString libraryRootForDatabase(const QString &database);
QString containedFile(const QString &directory, const QString &relativePath);
