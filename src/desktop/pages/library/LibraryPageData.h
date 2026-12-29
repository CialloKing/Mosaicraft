#pragma once

#include "core/runtime/RuntimeContext.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonObject>
#include <QString>

namespace library_page
{
inline QJsonObject libraryStamp(const QString &database)
{
    const QFileInfo info(database), wal(database + "-wal");
    return {{"path", database}, {"size", info.size()}, {"mtime", info.lastModified().toMSecsSinceEpoch()},
            {"walSize", wal.size()}, {"walTime", wal.lastModified().toMSecsSinceEpoch()}};
}

inline QString displayPath(const QString &path)
{
    return QDir::toNativeSeparators(path);
}

inline QString withSourceWarnings(QString notice, const mosaicraft::RuntimeSnapshot &runtime)
{
    const auto &warnings = runtime.warnings;
    if (const auto skipped = warnings.find("source_skipped"); skipped != warnings.end())
    {
        notice += QCoreApplication::translate("MainWindow", "已跳过 %L1 张图片，详情见日志。").arg(skipped->second.count);
    }
    if (warnings.count("library_sync_incomplete"))
    {
        notice += QCoreApplication::translate("MainWindow", "来源有变动或未全部处理，请再次同步。");
    }
    else if (warnings.count("source_scan_skipped"))
    {
        notice += QCoreApplication::translate("MainWindow", "部分来源无法访问，详情见日志。");
    }
    return notice;
}
} // namespace library_page
