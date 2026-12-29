#include "window/MainWindow.h"
#include "libraries/LibraryLocation.h"
#include "core/library/ManagedLibrary.h"
#include "LibraryPageData.h"

#include <QDir>
#include <QFileInfo>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QStringLiteral>

using library_page::displayPath;

QString MainWindow::libraryFailure(const mosaicraft::ServiceResult &result, const QString &message) const
{
    const auto &diagnostic = result.runtime.diagnostic;
    const auto code = QString::fromStdString(diagnostic.code);
    QStringList details;
    if (code == "library_incompatible")
    {
        details.append(tr("图库数据库结构或特征与当前版本不兼容。若来自旧版，请在新目录重建图库。"));
    }
    else if (code == "input_unreadable" && diagnostic.field == "inputDir")
    {
        details.append(tr("未找到可用的图片。请检查素材目录和读取权限。如果图片在子目录中，请开启「递归扫描子目录」。"));
    }
    else if (code == "library_lock_access_denied")
    {
        details.append(tr("系统拒绝访问图库操作锁。请检查程序是否有权限在图库目录创建文件及读写锁文件。"));
    }
    else if (code == "library_lock_busy")
    {
        details.append(tr("图库操作锁被其他任务占用。请等待检查、建库或同步等操作结束后重试。"));
    }
    else if (code == "library_lock_sharing_violation")
    {
        details.append(tr("其他程序打开了图库锁文件，并限制共享访问。请关闭占用该文件的程序后重试。"));
    }
    else if (code == "library_lock_read_only")
    {
        details.append(tr("图库所在的存储位置为只读。请将图库移到可写位置后重试。"));
    }
    else if (code == "library_lock_disk_full")
    {
        details.append(tr("图库所在位置的可用空间不足。请释放空间或检查磁盘配额后重试。"));
    }
    else if (code == "library_lock_path_invalid")
    {
        details.append(tr("无法定位图库操作锁。请检查目录路径、盘符或网络共享是否仍然可用。"));
    }
    else if (code == "library_lock_path_conflict")
    {
        details.append(tr("图库锁文件的位置存在同名目录。请检查下方路径并处理命名冲突。"));
    }
    else if (code == "library_lock_open_failed")
    {
        details.append(tr("无法创建或打开图库锁文件。请查看下方的系统错误和文件路径。"));
    }
    else if (code == "library_lock_failed")
    {
        details.append(tr("图库锁文件已打开，但系统无法加锁。请查看下方的系统错误。"));
    }
    const auto detail = QString::fromStdString(diagnostic.message);
    if (!message.isEmpty())
    {
        details.append(message);
    }
    if (!detail.isEmpty() && !message.contains(detail))
    {
        details.append(detail);
    }
    QStringList identifiers;
    if (!code.isEmpty())
    {
        identifiers.append(tr("错误代码 %1").arg(code));
    }
    const auto stage = QString::fromStdString(diagnostic.stage);
    if (!stage.isEmpty())
    {
        identifiers.append(tr("阶段 %1").arg(stage));
    }
    const auto field = QString::fromStdString(diagnostic.field);
    if (!field.isEmpty())
    {
        identifiers.append(tr("字段 %1").arg(field));
    }
    if (!identifiers.isEmpty())
    {
        details.append(identifiers.join(QStringLiteral(" · ")));
    }
    const auto path = QString::fromStdString(diagnostic.path);
    if (!path.isEmpty())
    {
        details.append(tr("错误涉及的路径“%1”。").arg(displayPath(path)));
    }
    return details.join('\n');
}

QString MainWindow::libraryTaskFailure(const QString &operation, const LibraryEntry &entry, const QString &database,
                                       const QString &reason) const
{
    const QPair<QString, QString> actions[] =
    {
        {"library-summary", tr("读取摘要")},
        {"library-import", tr("导入")},
        {"build-library", tr("新建")},
        {"create-managed-library", tr("新建")},
        {"append-library", tr("追加素材")},
        {"maintain-library", tr("同步来源")},
        {"report-library", tr("生成报告")},
        {"check-library", tr("完整性检查")}
    };
    auto action = operation;
    for (const auto &[key, label] : actions)
    {
        if (key == operation)
        {
            action = label;
            break;
        }
    }

    QStringList details{tr("图库“%1”的%2操作失败。").arg(entry.name, action)};
    if (!entry.root.isEmpty())
    {
        details.append(tr("图库目录“%1”。").arg(displayPath(entry.root)));
    }
    if (!database.isEmpty())
    {
        details.append(tr("数据库“%1”。").arg(displayPath(database)));
    }
    if (!entry.source.isEmpty() && (operation == "build-library" || operation == "create-managed-library" ||
                                    operation == "maintain-library" || operation == "append-library"))
    {
        details.append(tr("素材目录“%1”。").arg(displayPath(entry.source)));
    }
    details.append(reason);
    return details.join('\n');
}

QString MainWindow::libraryDatabaseUnavailable(const LibraryEntry &entry) const
{
    using namespace mosaicraft::managed_library;
    if (!QFileInfo(entry.root).isDir())
    {
        return tr("图库目录“%1”不存在或无法访问。").arg(displayPath(entry.root));
    }
    if (entry.managed)
    {
        const auto pointer = QDir(entry.root).filePath(QString(managedDirectory) + '/' + activeLibraryFile);
        return tr("无法通过“%1”定位有效的托管图库数据库。请检查活动版本文件及其指向的数据库。")
            .arg(displayPath(pointer));
    }
    return tr("图库目录中找不到可用的数据库“%1”。").arg(displayPath(QDir(entry.root).filePath(databaseFile)));
}
