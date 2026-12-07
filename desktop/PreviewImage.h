#pragma once

#include "core/EditorSession.h"

#include <QCache>
#include <QHash>
#include <QImage>
#include <QObject>
#include <QPixmap>
#include <QRectF>
#include <QSet>
#include <QTimer>

#include <memory>

class QPainter;
class QTemporaryDir;

class PreviewTileLoader;
class MainWindow;

QImage displayPixels(const mosaicraft::EditorPixels &pixels);

class PreviewImage : public QObject, public std::enable_shared_from_this<PreviewImage>
{
    Q_OBJECT

public:
    static std::shared_ptr<PreviewImage> openMosaic(std::shared_ptr<QTemporaryDir> directory, QSize grid,
                                                  QSize tileSize, QPixmap overview,
                                                  std::shared_ptr<const mosaicraft::EditorTileRaster> raster,
                                                  std::vector<uint32_t> cells,
                                                  std::vector<mosaicraft::EditorTileSpan> spans);
    static std::shared_ptr<PreviewImage> openPyramid(std::shared_ptr<QTemporaryDir> directory);

    QSize size() const { return dimensions; }
    qsizetype cachedKiB() const;
    std::shared_ptr<QTemporaryDir> snapshotDirectory() const { return directory; }
    qsizetype setCacheLimitKiB(qsizetype limit);
    bool replaceTile(int position, quint32 key, mosaicraft::EditorTileSpan span, QPixmap overview);
    void paint(QPainter *painter, QRectF visible, qreal density, const void *viewport = nullptr,
               QRectF demand = {});
    void releaseViewport(const void *viewport);
    bool detailPending() const;

Q_SIGNALS:
    void tileReady(QRectF region);
    void detailSettled();

private:
    friend class PreviewTileLoader;
    friend class MainWindow;
    PreviewImage();
    // Walk clipped, concentric tile rings without sorting or queuing the whole viewport.
    struct TileWalk
    {
        explicit TileWalk(QRect bounds = {});
        bool next(QPoint &position);
        bool pending() const { return !band.isEmpty() || radius <= lastRadius; }

        QRect bounds, band;
        QPoint center, cursor;
        int radius = 0, lastRadius = -1, side = 0;
    };

    bool isMosaic() const { return bool(raster); }
    QImage loadTile(const QString &name) const;
    quint32 tileKey(int column, int row) const;
    quint32 assetKey(quint32 key) const;
    QRect tileBounds(QRectF area) const;
    QRectF tileRect(QPoint position) const;
    void requestTiles(QRectF visible, const void *viewport);
    void fillQueue(qsizetype limit);
    QRectF finishTile(quint32 key, QImage image);
    void queueRepaint(QRectF dirty);

    std::shared_ptr<QTemporaryDir> directory;
    QSize dimensions, tileSize, grid;
    QPixmap overview;
    std::shared_ptr<const mosaicraft::EditorTileRaster> raster;
    std::shared_ptr<mosaicraft::ImageCache> baseTiles;
    std::vector<uint32_t> tileKeys;
    std::vector<mosaicraft::EditorTileSpan> spans;
    quint64 tileCount = 0;
    int topLevel = 0;
    mutable QCache<QString, QImage> tiles{0};
    QCache<quint32, QImage> mosaicTiles{0};
    // A small working set can paint the current viewport even with the reusable cache disabled.
    QCache<quint32, QImage> visibleTiles{8 * 1024};
    TileWalk walk;
    QHash<quint32, QRectF> visibleRegions;
    QList<quint32> queued;
    QSet<quint64> inFlight;
    QSet<quint32> failed;
    QRectF requestedRect;
    QRectF dirtyRegion;
    QTimer repaintTimer;
    const void *requestedViewport = nullptr;
    quint64 detailJobsStarted = 0;
    bool waitingForDetail = false;
    bool viewportAttached = false;
};
