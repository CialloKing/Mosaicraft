#pragma once

#include "core/preview/EditorSession.h"

#include <QCache>
#include <chrono>
#include <deque>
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
    PreviewImage();
    static std::shared_ptr<PreviewImage> openOverview(QSize grid, QSize tileSize, QPixmap overview);
    static std::shared_ptr<PreviewImage> openImageSource(std::shared_ptr<mosaicraft::ImageSource> source);
    static std::shared_ptr<PreviewImage> openMosaic(std::shared_ptr<QTemporaryDir> directory, QSize grid,
                                                  QSize tileSize, QPixmap overview,
                                                  std::shared_ptr<const mosaicraft::EditorTileRaster> raster,
                                                  std::vector<uint32_t> cells,
                                                  std::vector<mosaicraft::EditorTileSpan> spans,
                                                  std::shared_ptr<mosaicraft::ImageCache> detail = {});

    QSize size() const { return dimensions; }
    qsizetype cachedKiB() const;
    std::shared_ptr<QTemporaryDir> snapshotDirectory() const { return directory; }
    qsizetype setCacheLimitKiB(qsizetype limit);
    bool replaceTile(int position, quint32 key, mosaicraft::EditorTileSpan span, QPixmap overview);
    void paint(QPainter *painter, QRectF visible, qreal density, const void *viewport = nullptr,
               QRectF demand = {});
    void releaseViewport(const void *viewport);
    void setPrefetchPaused(bool paused);
    void suspendFullWarmup(bool suspended);
    bool reclaimSnapshot(size_t bytes);
    bool detailPending() const;
    bool unavailableTile(int column, int row) const
    {
        const auto key = tileKey(column, row);
        return !key || failed.contains(key);
    }

Q_SIGNALS:
    void tileReady(QRectF region);
    void detailSettled();
    void detailProgressChanged();

private:
    friend class PreviewTileLoader;
    friend class MainWindow;
    friend class DesktopSmokeWindow;
    // Walk clipped, concentric tile rings without sorting or queuing the whole viewport.
    struct TileWalk
    {
        explicit TileWalk(QRect bounds = {});
        bool next(QPoint &position);
        bool pending() const
        {
            return !band.isEmpty() || radius <= lastRadius;
        }

        QRect bounds, band;
        QPoint center, cursor;
        int radius = 0, lastRadius = -1, side = 0;
    };

    quint32 tileKey(int column, int row) const;
    quint32 assetKey(quint32 key) const;
    QRect tileBounds(QRectF area) const;
    QRectF tileRect(QPoint position) const;
    QRect sourceCell(quint32 key) const;
    void paintSourceFallback(QPainter *painter, QRectF visible);
    void requestTiles(QRectF area, const void *viewport, qreal density, bool detail = true);
    void fillQueue(qsizetype limit);
    QRectF finishTile(quint32 key, QImage image);
    void queueRepaint(QRectF dirty);
    void queueDetailProgress();
    void updatePrefetch(QRectF visible, QPoint direction);
    bool canPrefetch();
    bool canWarmMaterials() const;
    quint32 nextPrefetch();
    quint32 nextWarmMaterial();
    qsizetype keepVisibleRecent();
    bool missingTile(quint32 key) const;

    struct SourceRequest
    {
        std::atomic_bool canceled{false};
        std::atomic_int level{0};
        std::atomic_uint64_t done{0}, total{0};
        bool overviewStarted = false;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    };
    std::shared_ptr<mosaicraft::ImageSource> source;
    std::shared_ptr<SourceRequest> request;
    QString sourceError;
    QImage sourceOverview;
    int sourceLevel = -1;
    std::shared_ptr<QTemporaryDir> directory;
    QSize dimensions, tileSize, grid;
    QPixmap overview;
    std::shared_ptr<const mosaicraft::EditorTileRaster> raster;
    std::shared_ptr<mosaicraft::ImageCache> baseTiles;
    std::vector<uint32_t> tileKeys;
    std::vector<mosaicraft::EditorTileSpan> spans;
    quint64 tileCount = 0;
    QCache<quint32, QImage> mosaicTiles{0};
    // A small working set can paint the current viewport even with the reusable cache disabled.
    QCache<quint32, QImage> visibleTiles{0};
    TileWalk walk;
    QList<TileWalk> outskirts;
    QRect outskirtsBounds;
    QPoint panDirection;
    QPointF panVelocity, zoomVelocity;
    std::chrono::steady_clock::time_point lastMotion{};
    std::deque<std::pair<std::chrono::steady_clock::time_point, qreal>> decodeLatency;
    qreal detailLatency() const;
    qreal requestedDensity = 0;
    size_t warmCursor = 0;
    std::vector<uint32_t> warmOrder;
    bool warmOrderReady = false;
    QSet<quint32> warming;
    qsizetype detailTileKiB = 0;
    QHash<quint32, QRectF> visibleRegions;
    qsizetype visibleReady = 0;
    QList<quint32> queued;
    QSet<quint64> inFlight;
    QSet<quint32> unseenReady;
    QSet<quint32> failed;
    QRectF requestedRect;
    QRectF viewportArea;
    QRectF dirtyRegion;
    QTimer repaintTimer;
    QTimer detailProgressTimer;
    QTimer idleTimer;
    QTimer sourceTimer;
    const void *requestedViewport = nullptr;
    quint64 detailJobsStarted = 0;
    bool waitingForDetail = false;
    bool viewportAttached = false;
    bool prefetchEnabled = false;
    bool prefetchPaused = false;
    bool warmAllowed = false;
    bool fullWarmupSuspended = false;
};
