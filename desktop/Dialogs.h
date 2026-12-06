#pragma once

#include <QSize>
#include <QString>

class QSettings;
class QWidget;

enum class SettingsPage { General, Preferences, Language, Library, Developer };

inline constexpr auto openLogWindowSetting = "developer/openLogWindow";

struct LibraryBuildOptions
{
    QSize size{180, 320};
    bool recursive = true;
    int jpegQuality = 100;
    int pngLevel = 9;
    int webpQuality = 0;
    QString cropMode = QStringLiteral("center");
    QString cropDevice = QStringLiteral("auto");
};

bool editSettings(QWidget *parent, QSettings &settings, SettingsPage page, const QString &libraryStatus, const QString &cli);
LibraryBuildOptions libraryBuildOptions(const QSettings &settings);
