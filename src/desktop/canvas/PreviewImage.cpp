#include "PreviewImage.h"
#include "PreviewTileLoader.h"
#include "core/image/ImageCache.h"
#include "PreviewTileKeys.h"

#include <QImage>
#include <QPixmap>
#include <QRectF>
#include <QSize>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <utility>

using preview_tiles::tileSide;

PreviewImage::PreviewImage()
{
    bool comparison = false;
    const int prefetch = qEnvironmentVariableIntValue("MOSAICRAFT_PREVIEW_PREFETCH", &comparison);
    // 回放中预测虽提高首帧命中率，但交互 P95 超过容差。先只默认调度可见区域。
    prefetchEnabled = comparison && prefetch > 0;
    idleTimer.setSingleShot(true);
    idleTimer.setTimerType(Qt::PreciseTimer);
    idleTimer.setInterval(150);
    connect(&idleTimer, &QTimer::timeout, this, [this]
    {
        warmAllowed = !prefetchPaused;
        if (warmAllowed && viewportAttached)
        {
            PreviewTileLoader::instance(bool(source)).request(shared_from_this());
        }
    });

    // 合并连续滚轮的高清需求，不延迟当前帧的缓存绘制和首次整图解码。
    sourceTimer.setSingleShot(true);
    sourceTimer.setInterval(24);
    connect(&sourceTimer, &QTimer::timeout, this, [this]
    {
        PreviewTileLoader::instance(true).request(shared_from_this());
    });

    // A non-restarting timer bounds latency even if workers keep completing tiles.
    repaintTimer.setSingleShot(true);
    repaintTimer.setTimerType(Qt::PreciseTimer);
    repaintTimer.setInterval(8);
    connect(&repaintTimer, &QTimer::timeout, this, [this]
    {
        const auto dirty = std::exchange(dirtyRegion, {}).intersected(requestedRect);
        if (!dirty.isEmpty())
        {
            Q_EMIT tileReady(dirty);
        }
    });
    detailProgressTimer.setSingleShot(true);
    detailProgressTimer.setInterval(125);
    connect(&detailProgressTimer, &QTimer::timeout, this, &PreviewImage::detailProgressChanged);
}

void PreviewImage::queueDetailProgress()
{
    if (!detailProgressTimer.isActive())
    {
        detailProgressTimer.start();
    }
}

void PreviewImage::queueRepaint(QRectF dirty)
{
    dirtyRegion = dirtyRegion.united(dirty);
    if (!repaintTimer.isActive())
    {
        repaintTimer.start();
    }
}

QImage displayPixels(const mosaicraft::EditorPixels &pixels)
{
    if (!pixels || pixels->empty())
    {
        return {};
    }
    // Qt copies the image handle while Core owns the original read-only BGR buffer.
    auto owner = std::make_unique<mosaicraft::EditorPixels>(pixels);
    const QImage image(pixels->ptr(), pixels->cols, pixels->rows, qsizetype(pixels->step), QImage::Format_BGR888,
        [](void *item) { delete static_cast<mosaicraft::EditorPixels *>(item); }, owner.get());
    if (!image.isNull())
    {
        owner.release();
    }
    return image;
}

std::shared_ptr<PreviewImage> PreviewImage::openImageSource(std::shared_ptr<mosaicraft::ImageSource> source)
{
    auto image = std::make_shared<PreviewImage>();
    const auto size = source->metadata().size();
    image->source = std::move(source);
    image->dimensions = {size.width, size.height};
    image->detailTileKiB = tileSide * tileSide * 3 / 1024;
    image->prefetchEnabled = true;
    return image;
}

std::shared_ptr<PreviewImage> PreviewImage::openOverview(QSize grid, QSize tileSize, QPixmap overview)
{
    const qint64 width = qint64(grid.width()) * tileSize.width();
    const qint64 height = qint64(grid.height()) * tileSize.height();
    if (grid.isEmpty() || tileSize.isEmpty() || overview.isNull() ||
        width > std::numeric_limits<int>::max() || height > std::numeric_limits<int>::max())
    {
        return {};
    }
    auto image = std::make_shared<PreviewImage>();
    image->dimensions = {int(width), int(height)};
    image->grid = grid;
    image->tileSize = tileSize;
    image->overview = std::move(overview);
    return image;
}

std::shared_ptr<PreviewImage> PreviewImage::openMosaic(std::shared_ptr<QTemporaryDir> directory, QSize grid,
                                                       QSize tileSize, QPixmap overview,
                                                       std::shared_ptr<const mosaicraft::EditorTileRaster> raster,
                                                       std::vector<uint32_t> keys,
                                                       std::vector<mosaicraft::EditorTileSpan> spans,
                                                       std::shared_ptr<mosaicraft::ImageCache> detail)
{
    auto image = openOverview(grid, tileSize, std::move(overview));
    const qint64 cells = qint64(grid.width()) * grid.height();
    if (!image || !directory || !raster || spans.empty() ||
        cells > std::numeric_limits<int>::max() || size_t(cells) != keys.size())
    {
        return {};
    }

    image->tileCount = raster->reference ? cells : spans.size() - 1;
    image->detailTileKiB = qsizetype((quint64(tileSize.width()) * tileSize.height() * 3 + 1023) / 1024);
    image->tileKeys = std::move(keys);
    image->spans = std::move(spans);
    image->raster = std::move(raster);
    image->baseTiles = image->raster->decodedCache();
    if (!image->baseTiles && detail && !image->raster->reference)
    {
        // 无叠加时 QImage 直接持有素材像素，移交所有权后只计入显示缓存。
        const auto decoded = detail->takeImages();
        image->mosaicTiles.setMaxCost(image->detailTileKiB * qsizetype(decoded.size()));
        for (const auto &[key, pixels] : decoded)
        {
            image->mosaicTiles.insert(quint32(key), new QImage(displayPixels(pixels)), image->detailTileKiB);
        }
    }
    if (!image->baseTiles)
    {
        image->baseTiles = detail && image->raster->reference ? std::move(detail) : std::make_shared<mosaicraft::ImageCache>(0);
    }
    image->directory = std::move(directory);
    return image;
}

qsizetype PreviewImage::cachedKiB() const
{
    const auto baseBytes = baseTiles ? baseTiles->cachedBytes() : 0;
    qsizetype shared = 0;
    if (raster && !raster->reference && baseBytes)
    {
        const auto countShared = [&](const auto &cache)
        {
            for (const auto key : cache.keys())
            {
                auto pixels = baseTiles->find(int(key), tileSize.width(), tileSize.height());
                if (!pixels)
                {
                    pixels = baseTiles->find(int(key), 0, 0);
                }
                const auto *display = cache.object(key);
                if (pixels && pixels->data == display->constBits())
                {
                    shared += (display->sizeInBytes() + 1023) / 1024;
                }
            }
        };
        countShared(mosaicTiles);
        countShared(visibleTiles);
    }
    return visibleTiles.totalCost() + mosaicTiles.totalCost() - shared + qsizetype((baseBytes + 1023) / 1024)
           + (sourceOverview.sizeInBytes() + 1023) / 1024;
}

qsizetype PreviewImage::setCacheLimitKiB(qsizetype limit)
{
    if (!raster)
    {
        return 0;
    }
    // 素材重复引用不会增加解码工作集，边缘格按完整格估算上界。
    const quint64 tileKiB = (quint64(tileSize.width()) * tileSize.height() + 255) / 256;
    const auto baseCount = raster && raster->reference && baseTiles ? spans.size() - 1 : 0;
    const auto displayCount = tileCount + baseCount;
    if (tileKiB && displayCount <= quint64(limit) / tileKiB)
    {
        limit = qsizetype(displayCount * tileKiB);
    }
    const auto demand = [limit, tile = detailTileKiB](quint64 count)
    {
        return count > quint64(limit / tile) ? limit : qsizetype(count * tile);
    };
    const auto baseDemand = demand(spans.size() - 1);
    const auto displayDemand = demand(tileCount);
    // 全部工作集放得下时给原尺寸素材留足空间。只放得下部分时给当前视口和方向预取留出大头。
    const auto baseLimit = raster->decodedCache() ? std::min(baseDemand, std::max(limit / 4, limit - displayDemand)) : 0;
    const auto detailLimit = limit - baseLimit;
    const auto previous = mosaicTiles.maxCost();
    if (detailLimit < mosaicTiles.totalCost())
    {
        keepVisibleRecent();
    }
    baseTiles->setBudget(size_t(baseLimit) * 1024);
    mosaicTiles.setMaxCost(detailLimit);
    if (previous != detailLimit)
    {
        warmCursor = 0;
        if (viewportAttached && !requestedRect.isEmpty())
        {
            // Reconsider demand after eviction or after the temporary cache gains space.
            walk = TileWalk();
            requestTiles(requestedRect, requestedViewport, requestedDensity);
        }
        else if (viewportAttached && (canPrefetch() || canWarmMaterials()))
        {
            PreviewTileLoader::instance(bool(source)).request(shared_from_this());
        }
    }
    return limit;
}

bool PreviewImage::replaceTile(int position, quint32 key, mosaicraft::EditorTileSpan span, QPixmap newOverview)
{
    if (position < 0 || size_t(position) >= tileKeys.size() || !key || key > spans.size() || newOverview.isNull())
    {
        return false;
    }
    if (key == spans.size())
    {
        spans.push_back(span);
    }
    tileKeys[size_t(position)] = key;
    warmOrder.clear();
    warmCursor = 0;
    warmOrderReady = false;
    if (raster->reference)
    {
        const auto cell = quint32(position) + 1;
        mosaicTiles.remove(cell);
        visibleTiles.remove(cell);
        failed.remove(cell);
    }
    else
    {
        tileCount = qMin(tileKeys.size(), spans.size() - 1);
    }
    overview = std::move(newOverview);
    // Rebuild the demand index without invalidating unrelated cached pixels.
    walk = TileWalk();
    outskirtsBounds = {};
    if (viewportAttached && !requestedRect.isEmpty())
    {
        requestTiles(requestedRect, requestedViewport, requestedDensity);
    }
    return true;
}
