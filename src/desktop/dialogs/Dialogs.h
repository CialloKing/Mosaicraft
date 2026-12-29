#pragma once

#include <QSize>
#include <QString>

#include <functional>

class QDialog;
class QDialogButtonBox;
class QPushButton;
class QSettings;
class QWidget;

enum class SettingsPage
{
    General,
    Performance,
    Language,
    Developer
};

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

struct DesktopCapabilities;
using DeviceProbe = std::function<void(QDialog &, std::function<void(const DesktopCapabilities &)>)>;

void styleDialogButtons(QDialogButtonBox *buttons, QPushButton *primary = nullptr);
bool editSettings(QWidget *parent, QSettings &settings, SettingsPage page, const DeviceProbe &probe);
int programMemoryPercent(const QSettings &settings);
LibraryBuildOptions libraryBuildOptions(const QSettings &settings);
