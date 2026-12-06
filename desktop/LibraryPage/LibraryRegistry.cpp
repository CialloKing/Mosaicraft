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
    const auto fail = [&](const QString &reason) {
        loaded = false;
        failure = registryText("无法读取图库列表“%1”。\n%2").arg(QDir::toNativeSeparators(filename), reason);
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
        return fail(registryText("打开文件失败。%1").arg(file.errorString()));
    }
    const auto bytes = file.readAll();
    if (file.error() != QFileDevice::NoError)
    {
        return fail(registryText("读取文件失败。%1").arg(file.errorString()));
    }
    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(bytes, &parseError);
    if (parseError.error != QJsonParseError::NoError)
    {
        return fail(registryText("JSON 在字节偏移 %1 处解析失败。%2").arg(parseError.offset).arg(parseError.errorString()));
    }
    const auto data = document.object();
    const auto version = data["version"].toInt(-1);
    if (!document.isObject())
    {
        return fail(registryText("列表文件顶层必须是 JSON 对象。"));
    }
    if (version < 0)
    {
        return fail(registryText("列表文件缺少有效的 version 字段。"));
    }
    if (version != 1)
    {
        return fail(registryText("图库列表版本为 %1，当前客户端只支持版本 1。").arg(version));
    }
    if (!data["libraries"].isArray())
    {
        return fail(registryText("列表文件缺少 libraries 数组。"));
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
        QStringList invalid;
        if (QUuid(entry.id).isNull())
        {
            invalid.append("id");
        }
        if (entry.name.isEmpty())
        {
            invalid.append("name");
        }
        if (!QDir::isAbsolutePath(entry.root))
        {
            invalid.append("root");
        }
        if (type != "managed" && type != "external")
        {
            invalid.append("type");
        }
        if (!invalid.isEmpty())
        {
            return fail(registryText("第 %1 个图库条目的以下字段无效：%2。").arg(next.size() + 1).arg(invalid.join(", ")));
        }
        if (ids.contains(entry.id))
        {
            return fail(registryText("第 %1 个图库条目的 ID 重复（%2）。").arg(next.size() + 1).arg(entry.id));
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
        failure = registryText("无法保存图库列表“%1”。\n%2").arg(QDir::toNativeSeparators(filename), message);
        return false;
    };
    const auto directory = QFileInfo(filename).absolutePath();
    if (!QDir().mkpath(directory))
    {
        return writeError(registryText("无法创建配置目录“%1”。请检查父目录权限及路径是否被普通文件占用。")
                              .arg(QDir::toNativeSeparators(directory)));
    }
    const auto lockPath = filename + ".lock";
    QLockFile lock(lockPath);
    if (!lock.tryLock())
    {
        const auto path = QDir::toNativeSeparators(lockPath);
        switch (lock.error())
        {
        case QLockFile::LockFailedError:
        {
            qint64 pid = 0;
            QString host, application;
            if (lock.getLockInfo(&pid, &host, &application))
            {
                return writeError(registryText("写入锁“%1”被 %2 上的 %3（PID %4）占用，请重试。")
                                      .arg(path, host, application).arg(pid));
            }
            return writeError(registryText("写入锁“%1”已存在或正被占用，无法读取持有者信息。请重试。").arg(path));
        }
        case QLockFile::PermissionError:
            return writeError(registryText("没有权限创建锁文件“%1”。请检查配置目录的写入权限。").arg(path));
        default:
            return writeError(registryText("创建锁文件“%1”时发生 I/O 错误。请检查磁盘空间和目录状态。").arg(path));
        }
    }
    QFile current(filename);
    QByteArray disk;
    const auto exists = current.exists();
    if (exists)
    {
        if (!current.open(QIODevice::ReadOnly))
        {
            return writeError(registryText("写入前无法打开现有列表。%1").arg(current.errorString()));
        }
        disk = current.readAll();
        if (current.error() != QFileDevice::NoError)
        {
            return writeError(registryText("写入前无法读取现有列表。%1").arg(current.errorString()));
        }
        current.close();
    }
    if (disk != revision || (exists && disk.isEmpty()))
    {
        if (!exists)
        {
            return writeError(registryText("图库列表文件已被移除。请恢复文件或重新启动客户端。"));
        }
        if (!load())
        {
            return false; // Keep the reason why the changed file could not be reloaded.
        }
        return writeError(registryText("图库列表文件已被修改。列表已刷新，请重试。"));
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
    if (!output.open(QIODevice::WriteOnly))
    {
        return writeError(registryText("无法创建用于保存列表的临时文件。%1").arg(output.errorString()));
    }
    if (output.write(bytes) != bytes.size())
    {
        return writeError(registryText("写入列表内容失败。%1").arg(output.errorString()));
    }
    if (!output.commit())
    {
        return writeError(registryText("无法用新列表替换原文件。%1").arg(output.errorString()));
    }
    items = next;
    defaultEntry = nextDefault;
    revision = bytes;
    failure.clear();
    return true;
}

bool LibraryRegistry::store(const LibraryEntry &entry, bool makeDefault)
{
    if (!loaded)
    {
        return false;
    }
    const auto *duplicate = findRoot(entry.root);
    if (duplicate && duplicate->id != entry.id)
    {
        failure = registryText("目录“%1”已登记为图库“%2”。").arg(QDir::toNativeSeparators(entry.root), duplicate->name);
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
