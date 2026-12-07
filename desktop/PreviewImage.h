#pragma once

#include "core/EditorSession.h"
#include "core/ImageCache.h"

#include <QCache>
#include <QImage>
#include <QObject>
#include <QRectF>

#include <memory>
#include <unordered_map>

class QPainter;
class QTemporaryDir;

QImage displayPixels(const mosaicraft::EditorPixels &pixels);

class PreviewImage : public QObject, public std::enable_shared_from_this<PreviewImage>
{
    Q_OBJECT

public:
    static std::shared_ptr<PreviewImage> openMosaic(std::shared_ptr<QTemporaryDir> directory, QSize grid,
                                                  QSize tileSize,
                                                  std::shared_ptr<const mosaicraft::EditorTileRaster> raster,
                                                  std::vector<uint32_t> cells,
                                                  std::vector<mosaicraft::EditorTileSpan> spans,
                                                  QImage target = {},
                                                  std::shared_ptr<mosaicraft::ImageCache> sharedPixels = {});
    static std::shared_ptr<PreviewImage> openPyramid(std::shared_ptr<QTemporaryDir> directory);
    static void waitForFrames();

    QSize size() const { return dimensions; }
    bool isMosaic() const { return bool(mosaic); }
    qsizetype cachedKiB() const;
    void collectMaterials(std::vector<mosaicraft::ImageCache::Material> &used) const;
    std::shared_ptr<QTemporaryDir> snapshotDirectory() const { return directory; }
    qsizetype setCacheLimitKiB(qsizetype limit);
    bool replaceTile(int position, quint32 key, mosaicraft::EditorTileSpan span);
    bool applyOverlay(double strength);
    void setInteractiveOverlay(std::optional<double> strength);
    void paint(QPainter *painter, QRectF visible, qreal density, const void *viewport = nullptr,
               QRectF demand = {});
    void viewportMoved(const void *viewport, const QRectF &demand, qreal density);
    void releaseViewport(const void *viewport);
    void retryViewports();
    bool detailPending(const void *viewport = nullptr) const;

Q_SIGNALS:
    void frameChanged(const void *viewport);

private:
    struct Mosaic;
    struct RenderRequest;
    struct Frame;
    struct Viewport;
    static Frame render(const RenderRequest &request);
    void paintMosaic(QPainter *painter, const QRectF &demand, qreal density, const void *viewport);
    void schedule(const std::shared_ptr<Viewport> &view);
    void invalidate();

    QImage loadTile(const QString &name) const;

    std::shared_ptr<QTemporaryDir> directory;
    QSize dimensions, tileSize;
    std::shared_ptr<Mosaic> mosaic;
    std::shared_ptr<mosaicraft::ImageCache> baseTiles;
    bool sharedBase = false;
    qreal overlay = 0;
    std::optional<double> interactiveOverlay;
    quint64 revision = 0;
    std::unordered_map<const void *, std::shared_ptr<Viewport>> viewports;
    quint64 tileCount = 0;
    int topLevel = 0;
    mutable QCache<QString, QImage> tiles{0};
};
