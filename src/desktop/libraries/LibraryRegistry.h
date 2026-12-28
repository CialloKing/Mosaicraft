#pragma once

#include "dialogs/Dialogs.h"

#include <QJsonObject>
#include <QString>
#include <QVector>

struct LibraryEntry
{
    QString id;
    QString name;
    QString root;
    QString source;
    bool managed = false;
    bool checkOnStartup = false;
    LibraryBuildOptions options;
    QJsonObject check;
};

class LibraryRegistry
{
public:
    explicit LibraryRegistry(QSettings &legacy);
    const QVector<LibraryEntry> &entries() const { return items; }
    const QString &defaultId() const { return defaultEntry; }
    const QString &error() const { return failure; }
    const LibraryEntry *find(const QString &id) const;
    const LibraryEntry *findRoot(const QString &root) const;
    bool store(const LibraryEntry &entry, bool makeDefault = false);
    bool remove(const QString &id);
    static LibraryEntry draft(const QString &root, bool managed);

private:
    bool load();
    bool save(const QVector<LibraryEntry> &next, const QString &nextDefault);
    QString filename;
    QByteArray revision;
    QString failure;
    QVector<LibraryEntry> items;
    QString defaultEntry;
    bool loaded = false;
};
