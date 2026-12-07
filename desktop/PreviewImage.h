#pragma once

#include "core/EditorSession.h"
#include "core/ImageCache.h"

#include <QCache>
#include <QHash>
#include <QImage>
#include <QObject>
#include <QPixmap>
#include <QRectF>
#include <QSet>

#include <memory>

class QPainter;
class QTemporaryDir;

class PreviewTileLoader;

QImage displayPixels(const mosaicraft::EditorPixels &pixels);

class PreviewImage : public QObject, public std::enable_shared_from_this<PreviewImage>
{
    Q_OBJECT

public:
    static std::shared_ptr<PreviewImage> openMosaic(std::shared_ptr<QTemporaryDir> directory, QSize grid,
                                                  QSize tileSize, QPixmap overview,
                                                  std::shared_ptr<const mosaicraft::EditorTileRaster> raster,
                                                  std::vector<uint32_t> cells,
                                                  std::vector<mosaicraft::EditorTileSpan> spans,
                                                  mosaicraft::EditorOverview layers = {}, QImage target = {},
                                                  std::shared_ptr<mosaicraft::ImageCache> sharedPixels = {});
    static std::shared_ptr<PreviewImage> openPyramid(std::shared_ptr<QTemporaryDir> directory);

    QSize size() const { return dimensions; }
    qsizetype cachedKiB() const;
    uint64_t fixedBytes() const;
    void collectMaterials(std::vector<mosaicraft::ImageCache::Material> &used) const;
    std::shared_ptr<QTemporaryDir> snapshotDirectory() const { return directory; }
    qsizetype setCacheLimitKiB(qsizetype limit);
    bool replaceTile(int position, quint32 key, mosaicraft::EditorTileSpan span, QPixmap overview,
                     mosaicraft::EditorOverview layers = {});
    bool applyOverlay(std::shared_ptr<const mosaicraft::EditorTileRaster> rendering, QPixmap overview,
                      mosaicraft::EditorOverview layers);
    void setInteractiveOverlay(std::optional<double> strength);
    void paint(QPainter *painter, QRectF visible, qreal density, const void *viewport = nullptr,
               QRectF demand = {});
    void releaseViewport(const void *viewport);
    bool detailPending() const;

Q_SIGNALS:
    void tileReady(QRectF region);

private:
    friend class PreviewTileLoader;
    bool isMosaic() const { return bool(raster); }
    QImage loadTile(const QString &name) const;
    quint32 tileKey(int column, int row) const;
    void requestTiles(QRectF visible, const void *viewport);
    void finishTile(quint32 key, QImage image);

    std::shared_ptr<QTemporaryDir> directory;
    QSize dimensions, tileSize, grid;
    QPixmap overview;
    mosaicraft::EditorOverview layers;
    QImage target;
    QPixmap interactiveOverview;
    std::optional<double> interactiveOverlay;
    std::shared_ptr<const mosaicraft::EditorTileRaster> raster;
    std::shared_ptr<mosaicraft::ImageCache> baseTiles;
    bool sharedBase = false;
    std::vector<uint32_t> tileKeys;
    std::vector<mosaicraft::EditorTileSpan> spans;
    quint64 tileCount = 0;
    int topLevel = 0;
    mutable QCache<QString, QImage> tiles{0};
    QCache<quint32, QImage> mosaicTiles{0};
    // A small working set can paint the current viewport even with the reusable cache disabled.
    QCache<quint32, QImage> visibleTiles{8 * 1024};
    QHash<quint32, QRectF> wanted;
    QHash<quint32, QImage> completedTiles;
    QRectF completedRegion;
    QList<quint32> order;
    QSet<quint32> attempted;
    QRectF requestedRect;
    const void *requestedViewport = nullptr;
    quint64 revision = 0;
    bool allRequested = true;
};
