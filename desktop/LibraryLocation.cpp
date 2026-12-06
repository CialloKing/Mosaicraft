#include "LibraryLocation.h"
#include "core/ManagedLibrary.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QStandardPaths>

using namespace mosaicraft::managed_library;

QString defaultLibraryDirectory(const QSettings &settings)
{
    const auto configured = settings.value("library/directory").toString();
    if (!configured.isEmpty()) return QFileInfo(configured).absoluteFilePath();

    const QDir appData(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation));
    const auto library = appData.filePath("library");
    const QDir legacy(QDir::current().absoluteFilePath("library"));
    if (settings.value("library/source").toString().isEmpty() && !QFileInfo::exists(library) &&
        QFileInfo(legacy.filePath(databaseFile)).isFile())
    {
        return legacy.absolutePath();
    }
    return library;
}

QString normalizedLibraryPath(const QString &path)
{
    if (path.isEmpty())
    {
        return {};
    }
    const QFileInfo info(path);
    const auto canonical = info.canonicalFilePath();
    return QDir::cleanPath(canonical.isEmpty() ? info.absoluteFilePath() : canonical);
}

bool sameLibraryPath(const QString &a, const QString &b)
{
#ifdef Q_OS_WIN
    constexpr auto sensitivity = Qt::CaseInsensitive;
#else
    constexpr auto sensitivity = Qt::CaseSensitive;
#endif
    return normalizedLibraryPath(a).compare(normalizedLibraryPath(b), sensitivity) == 0;
}

bool isManagedLibraryRoot(const QString &root)
{
    if (root.isEmpty())
    {
        return false;
    }
    return QFileInfo::exists(QDir(root).filePath(QString(managedDirectory) + '/' + activeLibraryFile));
}

QString libraryDatabaseAt(const QString &root, std::optional<bool> managed)
{
    if (root.isEmpty())
    {
        return {};
    }
    const QDir library(root);
    const QDir generations(library.filePath(managedDirectory));
    QFile pointer(generations.filePath(activeLibraryFile));
    if (managed.value_or(true) && pointer.exists())
    {
        if (pointer.open(QIODevice::ReadOnly))
        {
            const auto name = pointer.read(64);
            if (pointer.atEnd() && isLibraryGeneration(name.toStdString()))
            {
                return containedFile(library.absolutePath(),
                                     QString(managedDirectory) + '/' + QString::fromLatin1(name) + '/' + databaseFile);
            }
        }
        return {};
    }
    return containedFile(library.absolutePath(), databaseFile);
}

QString libraryRootForDatabase(const QString &database)
{
    if (database.isEmpty())
    {
        return {};
    }
    auto dir = QFileInfo(database).absoluteDir();
    const auto generation = dir.dirName();
    if (isLibraryGeneration(generation.toStdString()))
    {
        // Use the path structure even after maintenance has removed this generation.
        const QDir parent(QFileInfo(dir.absolutePath()).absolutePath());
        if (parent.dirName() == managedDirectory)
        {
            return normalizedLibraryPath(QFileInfo(parent.absolutePath()).absolutePath());
        }
    }
    return normalizedLibraryPath(dir.absolutePath());
}

QString defaultLibraryDatabase(const QSettings &settings)
{
    return libraryDatabaseAt(defaultLibraryDirectory(settings));
}

QString containedFile(const QString &directory, const QString &relativePath)
{
    if (relativePath.isEmpty() || relativePath.contains('\\') || relativePath.contains(':') ||
        QDir::isAbsolutePath(relativePath) || QDir::cleanPath(relativePath) != relativePath ||
        relativePath.split('/').contains(".."))
    {
        return {};
    }
    const QFileInfo info(QDir(directory).filePath(relativePath));
    const auto root = QFileInfo(directory).canonicalFilePath();
    const auto path = info.canonicalFilePath();
    if (!info.isFile() || root.isEmpty() || path.isEmpty()) return {};
    const auto relative = QDir(root).relativeFilePath(path);
    return !QDir::isAbsolutePath(relative) && relative != ".." && !relative.startsWith("../") ? path : QString{};
}
