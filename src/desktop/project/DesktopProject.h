#pragma once

#include "core/preview/EditorSession.h"

#include <QImage>
#include <QJsonObject>

struct DesktopPreviewInfo
{
    QSize grid, tile;
    qint64 seed = -1;
    double targetBlend = 0;
    QString layout, matchingKey;
    int threads = 0;
    mosaicraft::EditorPreviewIdentity identity;
};

struct DesktopProject
{
    QJsonObject body;
    std::optional<DesktopPreviewInfo> preview;
    std::shared_ptr<std::vector<int>> imageIds;
    QImage overview;
    bool damagedPreview = false;
};

DesktopProject readDesktopProject(const QString &path);
bool writeDesktopProject(const QString &path, const DesktopProject &project, QString &error);
