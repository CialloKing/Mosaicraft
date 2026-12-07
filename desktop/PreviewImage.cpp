#include "PreviewImage.h"

#include "core/DeepZoomLayout.h"
#include "core/DesktopPreviewMemory.h"
#include "core/WorkerPool.h"

#include <QCoreApplication>
#include <QFile>
#include <QPainter>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QXmlStreamReader>

#include <array>
#include <atomic>
#include <cmath>
#include <limits>

using mosaicraft::desktopPreviewFallbackBytes;
using mosaicraft::ImageCache;

namespace
{
constexpr uint64_t synchronousDecodeBytes = 1024 * 1024;
constexpr size_t synchronousCells = 4096;
constexpr QColor missingColor(52, 44, 48);

QThreadPool &framePool()
{
    static QThreadPool pool;
    static const bool initialized = []()
    {
        // One frame at a time limits transient memory, even when edit and export both request a render.
        pool.setMaxThreadCount(1);
        return true;
    }();
    (void)initialized;
    return pool;
}

struct CellRange
{
    int left, top, right, bottom;

    size_t count() const
    {
        return size_t(right - left) * (bottom - top);
    }
};

CellRange cellsIn(QRectF visible, QSize tile)
{
    return {int(std::floor(visible.left() / tile.width())), int(std::floor(visible.top() / tile.height())),
            int(std::ceil(visible.right() / tile.width())), int(std::ceil(visible.bottom() / tile.height()))};
}

QRectF cellRect(int column, int row, QSize tile)
{
    return {QPointF(double(column) * tile.width(), double(row) * tile.height()), QSizeF(tile)};
}

void drawCell(QPainter &painter, const QRectF &cell, const QImage &material, const QImage &target,
              QSize dimensions, qreal strength)
{
    if (material.isNull())
    {
        painter.fillRect(cell, missingColor);
        return;
    }
    painter.drawImage(cell, material, QRectF(material.rect()));
    if (strength > 0 && !target.isNull())
    {
        const auto sx = qreal(target.width()) / dimensions.width();
        const auto sy = qreal(target.height()) / dimensions.height();
        painter.setOpacity(strength);
        painter.drawImage(cell, target, {cell.x() * sx, cell.y() * sy, cell.width() * sx, cell.height() * sy});
        painter.setOpacity(1);
    }
}
}

struct PreviewImage::Mosaic
{
    QSize grid;
    std::shared_ptr<const mosaicraft::EditorTileRaster> raster;
    std::vector<uint32_t> cells;
    std::vector<mosaicraft::EditorTileSpan> spans;
    QImage target;
};

struct PreviewImage::RenderRequest
{
    std::shared_ptr<const Mosaic> mosaic;
    std::shared_ptr<QTemporaryDir> directory;
    std::shared_ptr<ImageCache> cache;
    std::shared_ptr<std::atomic_bool> canceled;
    QRectF area, visible;
    QSize dimensions, tile, deviceSize;
    qreal density, strength;
    bool smooth;
    quint64 revision;

    bool matches(const QRectF &demand, qreal pixelsPerUnit) const
    {
        return density == pixelsPerUnit && area.topLeft() == demand.topLeft() &&
               deviceSize.width() == std::ceil(demand.width() * density) &&
               deviceSize.height() == std::ceil(demand.height() * density);
    }
};

struct PreviewImage::Frame
{
    std::shared_ptr<ImageCache> cache;
    std::unique_ptr<ImageCache::Workspace> workspace;
    QImage pixels;
    qsizetype failures = 0;
};

struct PreviewImage::Viewport
{
    const void *key = nullptr;
    bool running = false, failed = false;
    size_t lastAvailable = 0;
    std::shared_ptr<RenderRequest> requested;
    std::shared_ptr<RenderRequest> completed;
    Frame frame;
};

void PreviewImage::waitForFrames()
{
    framePool().waitForDone();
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

std::shared_ptr<PreviewImage> PreviewImage::openMosaic(std::shared_ptr<QTemporaryDir> directory, QSize grid,
                                                       QSize tileSize,
                                                       std::shared_ptr<const mosaicraft::EditorTileRaster> raster,
                                                       std::vector<uint32_t> cells,
                                                       std::vector<mosaicraft::EditorTileSpan> spans, QImage target,
                                                       std::shared_ptr<ImageCache> sharedPixels)
{
    const qint64 width = qint64(grid.width()) * tileSize.width();
    const qint64 height = qint64(grid.height()) * tileSize.height();
    const qint64 count = qint64(grid.width()) * grid.height();
    if (!directory || !raster || spans.empty() || grid.isEmpty() || tileSize.isEmpty() ||
        width > std::numeric_limits<int>::max() || height > std::numeric_limits<int>::max() ||
        count > std::numeric_limits<int>::max() || size_t(count) != cells.size() ||
        std::any_of(cells.begin(), cells.end(), [&](auto key) { return key >= spans.size(); }))
    {
        return {};
    }
    auto image = std::make_shared<PreviewImage>();
    image->dimensions = {int(width), int(height)};
    image->tileSize = tileSize;
    image->directory = std::move(directory);
    image->overlay = raster->overlay;
    image->mosaic = std::make_shared<Mosaic>(Mosaic{grid, std::move(raster), std::move(cells),
                                                   std::move(spans), std::move(target)});
    image->sharedBase = bool(sharedPixels);
    image->baseTiles = sharedPixels ? std::move(sharedPixels) : std::make_shared<ImageCache>(0);
    return image;
}

std::shared_ptr<PreviewImage> PreviewImage::openPyramid(std::shared_ptr<QTemporaryDir> directory)
{
    if (!directory) return {};
    QFile descriptor(directory->filePath("pyramid/index.dzi"));
    if (!descriptor.open(QIODevice::ReadOnly) || descriptor.size() > 4096) return {};
    QXmlStreamReader xml(descriptor.readAll());
    if (!xml.readNextStartElement() || xml.name() != QStringLiteral("Image")) return {};
    const auto attributes = xml.attributes();
    const int edge = attributes.value("TileSize").toInt();
    if (edge != mosaicraft::deepZoomTileSize || attributes.value("Format") != QStringLiteral("jpg") ||
        attributes.value("Overlap") != QStringLiteral("0") || !xml.readNextStartElement() ||
        xml.name() != QStringLiteral("Size")) return {};
    const QSize size(xml.attributes().value("Width").toInt(), xml.attributes().value("Height").toInt());
    if (size.isEmpty()) return {};

    auto image = std::make_shared<PreviewImage>();
    image->dimensions = size;
    image->tileSize = {edge, edge};
    const auto levels = mosaicraft::deepZoomLevels(size.width(), size.height());
    image->topLevel = int(levels.size()) - 1;
    for (const auto &level : levels)
    {
        image->tileCount += level.files();
    }
    image->directory = std::move(directory);
    return image;
}

qsizetype PreviewImage::cachedKiB() const
{
    return tiles.totalCost() + (baseTiles && !sharedBase ? qsizetype(baseTiles->cachedBytes() / 1024) : 0);
}

void PreviewImage::collectMaterials(std::vector<ImageCache::Material> &used) const
{
    if (!mosaic)
    {
        return;
    }
    std::vector<bool> seen(mosaic->spans.size());
    for (const auto key : mosaic->cells)
    {
        if (key && !seen[key])
        {
            seen[key] = true;
            used.push_back({mosaic->raster->cacheKey(mosaic->spans[key], key), tileSize.width(), tileSize.height()});
        }
    }
}

qsizetype PreviewImage::setCacheLimitKiB(qsizetype limit)
{
    if (isMosaic())
    {
        if (sharedBase)
        {
            return 0;
        }
        baseTiles->setBudget(size_t(limit) * 1024);
        return limit;
    }
    const quint64 tileKiB = (quint64(tileSize.width()) * tileSize.height() + 255) / 256;
    if (tileKiB && tileCount <= quint64(limit) / tileKiB)
    {
        limit = qsizetype(tileCount * tileKiB);
    }
    tiles.setMaxCost(limit);
    return limit;
}

bool PreviewImage::replaceTile(int position, quint32 key, mosaicraft::EditorTileSpan span)
{
    if (!mosaic || position < 0 || size_t(position) >= mosaic->cells.size() || !key ||
        key > mosaic->spans.size())
    {
        return false;
    }
    if (!mosaic.unique())
    {
        // A frame may still be reading the old layout. Copy its index only while it is shared.
        mosaic = std::make_shared<Mosaic>(*mosaic);
    }
    if (key == mosaic->spans.size())
    {
        mosaic->spans.push_back(std::move(span));
    }
    mosaic->cells[size_t(position)] = key;
    invalidate();
    return true;
}

bool PreviewImage::applyOverlay(double strength)
{
    if (!mosaic)
    {
        return false;
    }
    const auto current = interactiveOverlay.value_or(overlay);
    overlay = strength;
    interactiveOverlay.reset();
    if (current != strength)
    {
        invalidate();
    }
    return true;
}

void PreviewImage::setInteractiveOverlay(std::optional<double> strength)
{
    if (mosaic && interactiveOverlay.value_or(overlay) != strength.value_or(overlay))
    {
        interactiveOverlay = strength;
        invalidate();
    }
    else
    {
        interactiveOverlay = strength;
    }
}

void PreviewImage::invalidate()
{
    ++revision;
    for (const auto &entry : viewports)
    {
        if (entry.second->requested)
        {
            entry.second->requested->canceled->store(true, std::memory_order_relaxed);
            entry.second->requested.reset();
        }
    }
    Q_EMIT frameChanged(nullptr);
}

void PreviewImage::releaseViewport(const void *viewport)
{
    const auto found = viewports.find(viewport);
    if (found != viewports.end())
    {
        if (found->second->requested)
        {
            found->second->requested->canceled->store(true, std::memory_order_relaxed);
        }
        viewports.erase(found);
    }
}

void PreviewImage::viewportMoved(const void *viewport, const QRectF &demand, qreal density)
{
    const auto found = viewports.find(viewport);
    if (found == viewports.end())
    {
        return;
    }
    auto &request = found->second->requested;
    if (request && !request->matches(demand, density))
    {
        // Geometry changes before Qt schedules a paint. Reject completions in that interval too.
        request->canceled->store(true, std::memory_order_relaxed);
        request.reset();
    }
}

bool PreviewImage::detailPending(const void *viewport) const
{
    const auto found = viewports.find(viewport);
    if (found == viewports.end())
    {
        return mosaic && viewport;
    }
    return !found->second->requested || found->second->failed || found->second->requested != found->second->completed;
}

void PreviewImage::retryViewports()
{
    for (const auto &entry : viewports)
    {
        auto &view = *entry.second;
        if (view.requested && !view.running && view.failed &&
            view.lastAvailable != baseTiles->freeWorkspace(desktopPreviewFallbackBytes))
        {
            view.failed = false;
            schedule(entry.second);
        }
    }
}

QImage PreviewImage::loadTile(const QString &name) const
{
    if (const auto cached = tiles.object(name)) return *cached;
    QImage tile(directory->filePath(name));
    if (!tile.isNull())
    {
        const auto bytes = tile.sizeInBytes();
        const auto cost = bytes / 1024 + (bytes % 1024 != 0);
        if (cost <= tiles.maxCost())
        {
            tiles.insert(name, new QImage(tile), cost);
        }
    }
    return tile;
}


PreviewImage::Frame PreviewImage::render(const RenderRequest &request)
{
    Frame frame;
    const auto canceled = [&] { return request.canceled->load(std::memory_order_relaxed); };
    if (canceled())
    {
        return frame;
    }
    const auto bytes = uint64_t(request.deviceSize.width()) * request.deviceSize.height() * 4;
    frame.cache = request.cache;
    frame.workspace = request.cache->tryWorkspace(bytes, true, desktopPreviewFallbackBytes);
    if (!frame.workspace)
    {
        return frame;
    }
    frame.pixels = QImage(request.deviceSize, QImage::Format_RGB32);
    if (frame.pixels.isNull())
    {
        frame.workspace.reset();
        return frame;
    }
    frame.pixels.fill(Qt::black);

    const auto range = cellsIn(request.visible, request.tile);
    const auto &layout = *request.mosaic;
    const auto &raster = *layout.raster;
    struct Material
    {
        uint32_t key;
        std::vector<QPoint> cells;
    };
    std::unordered_map<uint32_t, size_t> indices;
    std::vector<Material> materials;
    for (int y = range.top; y < range.bottom; ++y)
    {
        if (canceled())
        {
            return {};
        }
        for (int x = range.left; x < range.right; ++x)
        {
            const auto key = layout.cells[size_t(y) * layout.grid.width() + x];
            if (key)
            {
                const auto entry = indices.try_emplace(key, materials.size());
                if (entry.second)
                {
                    materials.push_back({key, {}});
                }
                materials[entry.first->second].cells.emplace_back(x, y);
            }
        }
    }
    // All batches paint into a private device-pixel frame at the same sampling phase.
    // Grouping positions by material also avoids repeated reads when no reusable cache fits.
    QPainter painter(&frame.pixels);
    painter.scale(request.density, request.density);
    painter.translate(-request.area.topLeft());
    painter.setRenderHint(QPainter::SmoothPixmapTransform, request.smooth);
    const auto draw = [&](const Material &material, const mosaicraft::EditorPixels &pixels)
    {
        const auto image = displayPixels(pixels);
        frame.failures += image.isNull();
        for (const auto &position : material.cells)
        {
            drawCell(painter, cellRect(position.x(), position.y(), request.tile), image,
                     layout.target, request.dimensions, request.strength);
        }
    };
    const auto readCached = [&](uint32_t key)
    {
        return request.cache->findShared(raster.cacheKey(layout.spans[key], key), raster.width, raster.height, true);
    };
    const bool parallel = QThread::currentThread() != QCoreApplication::instance()->thread();
    const auto slots = parallel ? std::min(4u, std::max(1u, std::thread::hardware_concurrency())) : 1u;
    std::vector<const Material *> misses;
    std::unique_ptr<mosaicraft::WorkerPool> workers;
    for (const auto &material : materials)
    {
        if (canceled())
        {
            painter.end();
            return {};
        }
        if (!layout.spans[material.key].bytes)
        {
            draw(material, {});
        }
        else if (auto pixels = readCached(material.key))
        {
            draw(material, pixels);
        }
        else
        {
            misses.push_back(&material);
        }
    }
    for (size_t first = 0; first < misses.size();)
    {
        if (canceled())
        {
            painter.end();
            return {};
        }
        const auto limit = request.cache->freeWorkspace(desktopPreviewFallbackBytes);
        uint64_t scratch = 0;
        size_t count = 0;
        for (; count < slots && first + count < misses.size(); ++count)
        {
            const auto cost = raster.decodeWorkingBytes(layout.spans[misses[first + count]->key]);
            if (cost > limit - scratch)
            {
                break;
            }
            scratch += cost;
        }
        const auto lease = count ? request.cache->tryWorkspace(scratch, true, desktopPreviewFallbackBytes) : nullptr;
        if (!lease)
        {
            painter.end();
            return {};
        }
        std::array<mosaicraft::EditorPixels, 4> decoded;
        const auto decode = [&](size_t i)
        {
            if (!canceled())
            {
                const auto key = misses[first + i]->key;
                decoded[i] = raster.loadBase(layout.spans[key], key, *request.cache);
            }
        };
        if (count > 1)
        {
            if (!workers)
            {
                workers = std::make_unique<mosaicraft::WorkerPool>(slots);
            }
            workers->run(count, decode);
        }
        else
        {
            decode(0);
        }
        for (size_t i = 0; i < count; ++i)
        {
            draw(*misses[first + i], decoded[i]);
        }
        first += count;
    }
    painter.end();
    return frame;
}

void PreviewImage::schedule(const std::shared_ptr<Viewport> &view)
{
    auto request = view->requested;
    view->running = true;
    const auto owner = weak_from_this();
    const std::weak_ptr<Viewport> receiver = view;
    view->lastAvailable = baseTiles->freeWorkspace(desktopPreviewFallbackBytes);
    auto *delivery = QCoreApplication::instance();
    framePool().start([owner, receiver, request, delivery]
    {
        auto frame = std::make_shared<Frame>();
        try
        {
            *frame = render(*request);
        }
        catch (const std::exception &)
        {
            // Allocation and decoder exceptions cannot leave the viewport permanently queued.
        }
        QMetaObject::invokeMethod(delivery, [owner, receiver, request, frame]
        {
            const auto preview = owner.lock();
            const auto view = receiver.lock();
            if (!preview || !view)
            {
                return;
            }
            view->running = false;
            if (view->requested == request)
            {
                view->completed = request;
                view->failed = frame->pixels.isNull();
                if (!view->failed)
                {
                    view->frame = std::move(*frame);
                }
                Q_EMIT preview->frameChanged(view->key);
            }
            else if (view->requested)
            {
                preview->schedule(view);
            }
        }, Qt::QueuedConnection);
    });
}

void PreviewImage::paintMosaic(QPainter *painter, const QRectF &demand, qreal density, const void *viewport)
{
    const QRectF bounds{QPointF(), QSizeF(dimensions)};
    const auto visible = demand.intersected(bounds);
    if (visible.isEmpty() || density <= 0)
    {
        return;
    }
    auto &view = viewports[viewport];
    if (!view)
    {
        view = std::make_shared<Viewport>();
        view->key = viewport;
    }
    const bool smooth = painter->testRenderHint(QPainter::SmoothPixmapTransform);
    const auto dw = std::ceil(demand.width() * density);
    const auto dh = std::ceil(demand.height() * density);
    if (dw <= 0 || dh <= 0 || dw > std::numeric_limits<int>::max() || dh > std::numeric_limits<int>::max())
    {
        return;
    }
    const QSize deviceSize{int(dw), int(dh)};
    const QRectF area(demand.topLeft(), QSizeF(deviceSize.width() / density, deviceSize.height() / density));
    if (!view->requested || view->requested->revision != revision || view->requested->area != area ||
        view->requested->density != density || view->requested->smooth != smooth)
    {
        if (view->requested)
        {
            view->requested->canceled->store(true, std::memory_order_relaxed);
        }
        view->requested = std::make_shared<RenderRequest>(RenderRequest{
            mosaic, directory, baseTiles, std::make_shared<std::atomic_bool>(false), area, visible,
            dimensions, tileSize, deviceSize, density, interactiveOverlay.value_or(overlay), smooth, revision});
        view->failed = false;
        if (!view->running)
        {
            const auto range = cellsIn(visible, tileSize);
            uint64_t scratch = 0;
            std::unordered_set<uint32_t> misses;
            bool synchronous = range.count() <= synchronousCells;
            for (int y = range.top; synchronous && y < range.bottom; ++y)
            {
                for (int x = range.left; x < range.right; ++x)
                {
                    const auto key = mosaic->cells[size_t(y) * mosaic->grid.width() + x];
                    if (key && mosaic->spans[key].bytes && !baseTiles->findShared(mosaic->raster->cacheKey(mosaic->spans[key], key),
                                                    tileSize.width(), tileSize.height()) && misses.insert(key).second)
                    {
                        scratch += mosaic->raster->decodeWorkingBytes(mosaic->spans[key]);
                        if (misses.size() > 2 || scratch > synchronousDecodeBytes)
                        {
                            synchronous = false;
                            break;
                        }
                    }
                }
            }
            const auto bytes = uint64_t(deviceSize.width()) * deviceSize.height() * 4;
            // Render hot views immediately with the same sampling as cold views.
            if (synchronous && bytes + scratch <= baseTiles->freeWorkspace(desktopPreviewFallbackBytes))
            {
                try
                {
                    auto frame = render(*view->requested);
                    if (!frame.pixels.isNull())
                    {
                        view->frame = std::move(frame);
                        view->completed = view->requested;
                        const std::weak_ptr<Viewport> rendered = view;
                        QMetaObject::invokeMethod(this, [this, rendered]
                        {
                            const auto view = rendered.lock();
                            if (view && view->requested && view->requested == view->completed)
                            {
                                Q_EMIT frameChanged(view->key);
                            }
                        }, Qt::QueuedConnection);
                    }
                }
                catch (const std::exception &)
                {
                    // The asynchronous path can retry after other transient workspace is released.
                }
            }
            if (view->completed != view->requested)
            {
                schedule(view);
            }
        }
    }
    if (!view->frame.pixels.isNull())
    {
        painter->save();
        painter->setRenderHint(QPainter::SmoothPixmapTransform, false);
        // Keeping the frame in viewport coordinates freezes its screen position while a new request runs.
        painter->drawImage(area, view->frame.pixels);
        painter->restore();
    }
    const bool current = view->completed == view->requested;
    QString status;
    if (view->failed)
    {
        status = tr("内存不足，无法绘制预览");
    }
    else if (view->frame.pixels.isNull())
    {
        status = tr("正在绘制完整预览…");
    }
    else if (current && view->frame.failures)
    {
        status = tr("%L1 张预览素材无法读取").arg(view->frame.failures);
    }
    if (!status.isEmpty())
    {
        painter->save();
        painter->translate(visible.topLeft());
        painter->scale(1 / density, 1 / density);
        const QRectF badge(8, 8, 270, 28);
        painter->fillRect(badge, QColor(35, 35, 35));
        painter->setPen(Qt::white);
        painter->drawText(badge.adjusted(8, 0, -8, 0), Qt::AlignVCenter, status);
        painter->restore();
    }
}

void PreviewImage::paint(QPainter *painter, QRectF visible, qreal density, const void *viewport, QRectF demand)
{
    const QRectF bounds{QPointF(), QSizeF(dimensions)};
    visible = visible.intersected(bounds);
    if (visible.isEmpty() || density <= 0)
    {
        return;
    }
    if (mosaic)
    {
        paintMosaic(painter, demand.isEmpty() ? visible : demand, density, viewport);
        return;
    }

    // Deep Zoom levels are powers of two. The highest level is always the native raster.
    const int reduction = density >= 1 ? 0 : qMin(topLevel, int(std::floor(std::log2(1 / density))));
    const qreal scale = std::ldexp(1.0, reduction);
    const QSizeF span(tileSize.width() * scale, tileSize.height() * scale);
    const int firstColumn = int(std::floor(visible.left() / span.width()));
    const int lastColumn = int(std::ceil(visible.right() / span.width()));
    const int firstRow = int(std::floor(visible.top() / span.height()));
    const int lastRow = int(std::ceil(visible.bottom() / span.height()));
    painter->save();
    painter->setClipRect(bounds, Qt::IntersectClip);
    for (int row = firstRow; row < lastRow; ++row)
    {
        for (int column = firstColumn; column < lastColumn; ++column)
        {
            const QPointF origin(column * span.width(), row * span.height());
            const auto tile = loadTile(QString("pyramid/index_files/%1/%2_%3.jpg").arg(topLevel - reduction).arg(column).arg(row));
            if (tile.isNull())
            {
                painter->fillRect(QRectF(origin, span), Qt::black);
            }
            else
            {
                painter->drawImage(QRectF(origin, QSizeF(tile.width() * scale, tile.height() * scale)),
                                   tile, QRectF(tile.rect()));
            }
        }
    }
    painter->restore();
}
