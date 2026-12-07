#pragma once

#include <QByteArray>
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

class PreviewImage : public QObject, public std::enable_shared_from_this<PreviewImage>
{
    Q_OBJECT

public:
    static std::shared_ptr<PreviewImage> openMosaic(std::shared_ptr<QTemporaryDir> directory, QSize grid,
                                                   QSize tileSize, QPixmap overview, qint64 distinctTiles = -1);
    static std::shared_ptr<PreviewImage> openPyramid(std::shared_ptr<QTemporaryDir> directory);

    QSize size() const { return dimensions; }
    qsizetype cachedKiB() const
    {
        return tiles.totalCost() + mosaicTiles.totalCost();
    }
    qsizetype setCacheLimitKiB(qsizetype limit);
    bool replaceTile(int position, quint32 key, QPixmap overview);
    void paint(QPainter *painter, QRectF visible, qreal density, const void *viewport = nullptr,
               QRectF demand = {});
    void releaseViewport(const void *viewport);
    bool detailPending() const;

Q_SIGNALS:
    void tileReady(QRectF region);

private:
    friend class PreviewTileLoader;
    bool isMosaic() const { return grid.isValid(); }
    QImage loadTile(const QString &name) const;
    quint32 tileKey(int column, int row) const;
    void requestTiles(QRectF visible, const void *viewport);
    void finishTile(quint32 key, QImage image);

    std::shared_ptr<QTemporaryDir> directory;
    QSize dimensions, tileSize, grid;
    QPixmap overview;
    QByteArray tileKeys;
    quint64 tileCount = 0;
    int topLevel = 0;
    mutable QCache<QString, QImage> tiles{0};
    QCache<quint32, QImage> mosaicTiles{0};
    // A small working set can paint the current viewport even with the reusable cache disabled.
    QCache<quint32, QImage> visibleTiles{8 * 1024};
    QHash<quint32, QRectF> wanted;
    QList<quint32> order;
    QSet<quint32> attempted;
    QRectF requestedRect;
    const void *requestedViewport = nullptr;
    quint64 revision = 0;
    bool allRequested = true;
};
