#pragma once

#include "PreviewImage.h"
#include "core/runtime/DesktopPreviewMemory.h"

#include <QThreadPool>
#include <chrono>
#include <memory>

class PreviewTileLoader final : public QObject
{
public:
    static PreviewTileLoader &instance(bool target = false);
    void request(const std::shared_ptr<PreviewImage> &image);
    ~PreviewTileLoader() override;
    bool reclaim(std::shared_ptr<const mosaicraft::EditorTileRaster> raster,
                 std::shared_ptr<QTemporaryDir> directory, size_t bytes, std::chrono::milliseconds slice);

private:
    explicit PreviewTileLoader(QObject *parent);
    void schedule();
    std::shared_ptr<mosaicraft::HostAllocation> reserve(const PreviewImage &image, quint32 asset, bool display);
    bool warm(const std::shared_ptr<PreviewImage> &image, quint32 asset);
    bool start(const std::shared_ptr<PreviewImage> &image, quint32 key, bool background, bool required = false,
               int share = 1);
    std::weak_ptr<PreviewImage> current;
    int active = 0;
    bool scanPosted = false;
    int cpuCapacity = 1;
    QThreadPool pool;
    QThreadPool spills;
};
