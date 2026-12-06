#include "LibraryRegistry.h"

#include "LibraryLocation.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QSaveFile>
#include <QSettings>
#include <QSet>
#include <QUuid>

#include <algorithm>

namespace
{
QString registryText(const char *value)
{
    return QCoreApplication::translate("LibraryRegistry", value);
}

LibraryBuildOptions readOptions(const QJsonObject &object)
{
    LibraryBuildOptions options;
    options.size = {qBound(1, object["width"].toInt(180), 8192), qBound(1, object["height"].toInt(320), 8192)};
    options.recursive = object["recursive"].toBool(true);
    options.jpegQuality = qBound(1, object["jpegQuality"].toInt(100), 100);
    options.pngLevel = qBound(0, object["pngLevel"].toInt(9), 9);
    options.webpQuality = qBound(0, object["webpQuality"].toInt(0), 100);
    options.cropMode = object["cropMode"].toString("center");
    options.cropDevice = object["cropDevice"].toString("auto");
    return options;
}

QJsonObject writeOptions(const LibraryBuildOptions &options)
{
    return {{"width", options.size.width()}, {"height", options.size.height()}, {"recursive", options.recursive},
            {"jpegQuality", options.jpegQuality}, {"pngLevel", options.pngLevel}, {"webpQuality", options.webpQuality},
            {"cropMode", options.cropMode}, {"cropDevice", options.cropDevice}};
}
}

LibraryRegistry::LibraryRegistry(QSettings &legacy)
    : filename(QFileInfo(legacy.fileName()).dir().filePath("libraries.json"))
{
    if (!load() || !revision.isEmpty())
    {
        return;
    }

    const auto root = defaultLibraryDirectory(legacy);
    const auto source = legacy.value("library/source").toString();
    const bool configured = !legacy.value("library/directory").toString().isEmpty();
    if (configured || !source.isEmpty() || !libraryDatabaseAt(root).isEmpty() || isManagedLibraryRoot(root))
    {
        auto entry = draft(root, !source.isEmpty() || isManagedLibraryRoot(root));
        entry.source = source.isEmpty() ? QString{} : normalizedLibraryPath(source);
        entry.options = libraryBuildOptions(legacy);
        // Keep the migrated entry usable in this session even if the configuration directory is read-only.
        items = {entry};
        defaultEntry = entry.id;
    }
    save(items, defaultEntry);
}

LibraryEntry LibraryRegistry::draft(const QString &root, bool managed)
{
    LibraryEntry entry;
    entry.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    entry.root = normalizedLibraryPath(root);
    entry.name = QFileInfo(entry.root).fileName();
    if (entry.name.isEmpty())
    {
        entry.name = QDir::toNativeSeparators(entry.root);
    }
    entry.managed = managed;
    return entry;
}

const LibraryEntry *LibraryRegistry::find(const QString &id) const
{
    const auto found = std::find_if(items.cbegin(), items.cend(), [&](const auto &entry) { return entry.id == id; });
    return found == items.cend() ? nullptr : &*found;
}

const LibraryEntry *LibraryRegistry::findRoot(const QString &root) const
{
    if (root.isEmpty())
    {
        return nullptr;
    }
    const auto found = std::find_if(items.cbegin(), items.cend(), [&](const auto &entry) {
        return sameLibraryPath(entry.root, root);
    });
    return found == items.cend() ? nullptr : &*found;
}

bool LibraryRegistry::load()
{
    auto fail = [&] {
        loaded = false;
        failure = registryText("无法读取图库列表。%1").arg(QDir::toNativeSeparators(filename));
        return false;
    };
    QFile file(filename);
    if (!file.exists())
    {
        loaded = true;
        return true;
    }
    if (!file.open(QIODevice::ReadOnly))
    {
        return fail();
    }
    const auto bytes = file.readAll();
    const auto data = QJsonDocument::fromJson(bytes).object();
    if (data["version"].toInt() != 1 || !data["libraries"].isArray())
    {
        return fail();
    }
    QVector<LibraryEntry> next;
    QSet<QString> ids;
    for (const auto &value : data["libraries"].toArray())
    {
        const auto object = value.toObject();
        LibraryEntry entry;
        entry.id = object["id"].toString();
        entry.name = object["name"].toString();
        entry.root = object["root"].toString();
        const auto type = object["type"].toString();
        if (QUuid(entry.id).isNull() || ids.contains(entry.id) || entry.name.isEmpty() ||
            !QDir::isAbsolutePath(entry.root) || (type != "managed" && type != "external"))
        {
            return fail();
        }
        ids.insert(entry.id);
        entry.managed = type == "managed";
        entry.checkOnStartup = object["checkOnStartup"].toBool();
        entry.source = object["source"].toString();
        entry.options = readOptions(object["buildOptions"].toObject());
        entry.check = object["check"].toObject();
        next.append(std::move(entry));
    }
    const auto nextDefault = data["defaultLibraryId"].toString();
    items = std::move(next);
    defaultEntry = ids.contains(nextDefault) ? nextDefault : QString{};
    revision = bytes;
    loaded = true;
    failure.clear();
    return true;
}

bool LibraryRegistry::save(const QVector<LibraryEntry> &next, const QString &nextDefault)
{
    if (!loaded)
    {
        return false;
    }
    const auto writeError = [&](const QString &message) {
        failure = registryText("无法保存图库列表。%1").arg(message);
        return false;
    };
    if (!QDir().mkpath(QFileInfo(filename).absolutePath()))
    {
        return writeError(QDir::toNativeSeparators(filename));
    }
    const auto lockPath = filename + ".lock";
    QLockFile lock(lockPath);
    if (!lock.tryLock())
    {
        const auto path = QDir::toNativeSeparators(lockPath);
        switch (lock.error())
        {
        case QLockFile::LockFailedError:
            return writeError(registryText("图库列表的写入锁正被占用，请重试。%1").arg(path));
        case QLockFile::PermissionError:
            return writeError(registryText("没有权限创建图库列表的锁文件。%1").arg(path));
        default:
            return writeError(registryText("无法创建图库列表的锁文件。请检查磁盘空间和配置目录。%1").arg(path));
        }
    }
    QFile current(filename);
    QByteArray disk;
    if (current.exists())
    {
        if (!current.open(QIODevice::ReadOnly))
        {
            return writeError(current.errorString());
        }
        disk = current.readAll();
        current.close();
    }
    if (disk != revision || (current.exists() && disk.isEmpty()))
    {
        if (current.exists() && load())
        {
            failure = registryText("其他窗口已更改图库列表。列表已刷新，请重试。");
            return false;
        }
        return writeError(registryText("图库列表已在外部更改。请重新启动。"));
    }

    QJsonArray libraries;
    for (const auto &entry : next)
    {
        libraries.append(QJsonObject{{"id", entry.id}, {"name", entry.name}, {"root", entry.root},
                                     {"type", entry.managed ? "managed" : "external"}, {"source", entry.source},
                                     {"buildOptions", writeOptions(entry.options)}, {"check", entry.check},
                                     {"checkOnStartup", entry.checkOnStartup}});
    }
    const auto bytes = QJsonDocument(QJsonObject{{"version", 1}, {"defaultLibraryId", nextDefault},
                                                 {"libraries", libraries}}).toJson();
    QSaveFile output(filename);
    if (!output.open(QIODevice::WriteOnly) || output.write(bytes) != bytes.size() || !output.commit())
    {
        return writeError(output.errorString());
    }
    items = next;
    defaultEntry = nextDefault;
    revision = bytes;
    failure.clear();
    return true;
}

bool LibraryRegistry::store(const LibraryEntry &entry, bool makeDefault)
{
    const auto *duplicate = findRoot(entry.root);
    if (duplicate && duplicate->id != entry.id)
    {
        failure = registryText("该图库已在列表中。");
        return false;
    }
    auto next = items;
    const auto found = std::find_if(next.begin(), next.end(), [&](const auto &item) { return item.id == entry.id; });
    if (found == next.end())
    {
        next.append(entry);
    }
    else
    {
        *found = entry;
    }
    return save(next, makeDefault ? entry.id : defaultEntry);
}

bool LibraryRegistry::remove(const QString &id)
{
    auto next = items;
    next.erase(std::remove_if(next.begin(), next.end(), [&](const auto &entry) { return entry.id == id; }), next.end());
    return save(next, id == defaultEntry ? QString{} : defaultEntry);
}
