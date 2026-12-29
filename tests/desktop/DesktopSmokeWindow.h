#pragma once

#include "window/MainWindow.h"

#include <QDir>
#include <functional>

class DesktopSmokeWindow : public MainWindow
{
public:
    DesktopSmokeWindow(QSettings &settings, const QDir &root, const QString &captureDirectory);
    int workspace();
    int canvas();
    int library();
    int preview();
    int exportProject();
    int exportImageFormats();
    int checkBackend(const QString &backend);

private:
    bool prepareLibrary();
    QString activeLibrary() const;
    bool waitUntil(const std::function<void()> &start, const std::function<bool()> &done);
    bool waitForWork(const std::function<void()> &start);
    bool capture(const QString &name, QWidget *widget);
    const QDir root;
    const QString captureDirectory;
    const QString target;
    const QString project;
    LibraryEntry managed;
};

bool require(bool passed, const char *label);
QImage makeFixture(int index, const QSize &size);
QImage nativePreviewTile(PreviewImage &preview, QSize size, QPoint origin = {});
