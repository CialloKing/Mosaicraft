#include "DesktopSmokeWindow.h"
#include "canvas/CanvasImageItem.h"
#include "canvas/PreviewImage.h"

#include <QApplication>
#include <QEventLoop>
#include <QFileInfo>
#include <QGraphicsScene>
#include <QPainter>
#include <QTemporaryDir>
#include <QTimer>

namespace
{
QImage renderCanvasSample(const QImage &image, QSize size, bool smooth = false)
{
    QGraphicsScene scene;
    auto item = new CanvasImageItem(QPixmap::fromImage(image), smooth);
    scene.addItem(item);
    scene.setSceneRect(item->boundingRect());
    QImage result(size, QImage::Format_RGB32);
    result.fill(Qt::black);
    QPainter painter(&result);
    scene.render(&painter, QRectF(result.rect()), scene.sceneRect(), Qt::IgnoreAspectRatio);
    return result;
}
}

QImage nativePreviewTile(PreviewImage &preview, QSize size, QPoint origin)
{
    QImage image(size, QImage::Format_RGB32);
    const auto draw = [&]
    {
        image.fill(Qt::black);
        QPainter painter(&image);
        painter.translate(-origin);
        preview.paint(&painter, QRectF(origin, size), 1);
    };
    draw();
    if (preview.detailPending())
    {
        QEventLoop loop;
        QObject::connect(&preview, &PreviewImage::detailSettled, &loop, &QEventLoop::quit);
        QTimer::singleShot(2000, &loop, &QEventLoop::quit);
        loop.exec();
        draw();
        if (preview.detailPending())
        {
            return {};
        }
    }
    return image;
}

int DesktopSmokeWindow::canvas()
{

    QImage checker(2, 2, QImage::Format_RGB32);
    checker.fill(Qt::black);
    checker.setPixelColor(0, 0, Qt::white);
    const auto enlarged = renderCanvasSample(checker, {10, 10});
    for (int y = 0; y < enlarged.height(); ++y)
    {
        for (int x = 0; x < enlarged.width(); ++x)
        {
            if (!require(enlarged.pixel(x, y) == checker.pixel(x / 5, y / 5), "nearest-neighbor enlargement"))
            {
                return 1;
            }
        }
    }
    const auto gridded = renderCanvasSample(checker, {12, 12});
    if (!require(gridded.pixelColor(2, 2) == Qt::white && gridded.pixelColor(9, 2) == Qt::black &&
                 gridded.pixelColor(6, 2) != Qt::black && gridded.pixelColor(6, 2) != Qt::white,
                 "pixel grid at 600 percent"))
    {
        return 1;
    }
    const auto smooth = renderCanvasSample(checker, {10, 10}, true);
    if (!require(smooth.pixelColor(4, 2).red() > 0 && smooth.pixelColor(4, 2).red() < 255,
                 "smooth image-viewer enlargement"))
    {
        return 1;
    }
    QImage stripe(4, 4, QImage::Format_RGB32);
    stripe.fill(Qt::black);
    for (int y = 0; y < stripe.height(); ++y)
    {
        stripe.setPixelColor(0, y, Qt::white);
    }
    const int filtered = renderCanvasSample(stripe, {1, 1}).pixelColor(0, 0).red();
    if (!require(filtered >= 60 && filtered <= 65, "area-filtered reduction"))
    {
        return 1;
    }
    {
        // 细红线在总览中会被平均。冻结 GUI 回调，检查切层的第一帧而非最终高清帧。
        cv::Mat pixels(256, 4096, CV_8UC3, cv::Scalar(255, 0, 0));
        pixels.col(512).setTo(cv::Scalar(0, 0, 255));
        const auto source = PreviewImage::openImageSource(std::make_shared<mosaicraft::TargetImage>(pixels));
        source->setPrefetchPaused(true);
        const auto initial = nativePreviewTile(*source, {128, 64}, {512, 0});
        const auto request = source->request;
        const auto draw = [&](int x, qreal density)
        {
            QImage frame(128, 64, QImage::Format_RGB32);
            frame.fill(Qt::black);
            QPainter painter(&frame);
            painter.translate(-x, 0);
            source->paint(&painter, QRectF(x, 0, 128, 64), density);
            return frame;
        };
        const auto smaller = draw(512, 0.5);
        const auto unseen = draw(3968, 0.25);
        const auto started = source->detailJobsStarted;
        const auto restored = draw(512, 1);
        if (!require(!initial.isNull() && initial.pixelColor(0, 0) == Qt::red && smaller == initial &&
                     unseen.pixelColor(127, 63) == Qt::blue && restored == initial && source->request == request &&
                     !request->canceled && source->detailJobsStarted == started,
                     "source zoom retains detail, covers uncached pans and reuses the original LOD"))
        {
            return 1;
        }
        source->releaseViewport(nullptr);
    }
    {
        // Isolate two cold canvases from the main window's repaint and memory timers.
        const auto snapshot = std::make_shared<QTemporaryDir>(root.filePath("tile-snapshot-XXXXXX"));
        const auto makePreview = [&](const QString &name, QColor color, bool inMemory)
        {
            const auto file = snapshot->filePath(name);
            QImage tile(24, 32, QImage::Format_RGB32);
            tile.fill(color);
            if (!tile.save(file, "PNG"))
            {
                return std::shared_ptr<PreviewImage>{};
            }
            auto raster = std::make_shared<mosaicraft::EditorTileRaster>();
            raster->file = file.toStdU16String();
            raster->width = 24;
            raster->height = 32;
            mosaicraft::EditorTileSpan span{0, uint64_t(QFileInfo(file).size())};
            if (inMemory)
            {
                QFile encoded(file);
                if (!encoded.open(QIODevice::ReadOnly))
                {
                    return std::shared_ptr<PreviewImage>{};
                }
                const auto bytes = encoded.readAll();
                span = mosaicraft::EditorTileSpan::fromMemory(std::vector<uint8_t>(bytes.begin(), bytes.end()));
                raster->file.clear();
            }
            tile.fill(Qt::black);
            return PreviewImage::openMosaic(snapshot, {1, 1}, tile.size(), QPixmap::fromImage(tile), raster,
                                            {1}, {{}, std::move(span)});
        };
        const auto old = makePreview("old.png", Qt::red, false);
        const auto current = makePreview("active.png", Qt::green, true);
        if (!require(old && current, "viewport switch fixtures"))
        {
            return 1;
        }
        bool lateTile = false;
        connect(old.get(), &PreviewImage::tileReady, this, [&] { lateTile = true; });
        {
            QImage frame(24, 32, QImage::Format_RGB32);
            QPainter painter(&frame);
            old->paint(&painter, QRectF(frame.rect()), 1);
        }
        const bool queuedBeforeSwitch = old->detailPending();
        const auto switched = nativePreviewTile(*current, {24, 32});
        if (!require(queuedBeforeSwitch && !old->detailPending() && !lateTile && !switched.isNull() &&
                     switched.pixelColor(0, 0) == Qt::green, "viewport switch discards old detail and repaints active pixels"))
        {
            return 1;
        }

        // Move before processing the worker's GUI callback. Both cells use the same snapshot bytes.
        const auto repeated = PreviewImage::openMosaic(snapshot, {4, 1}, {24, 32}, old->overview, old->raster,
                                                       {1, 1, 1, 1}, old->spans);
        QImage frame(24, 32, QImage::Format_RGB32);
        {
            QPainter painter(&frame);
            for (int x = 0; x < 96; x += 24)
            {
                repeated->paint(&painter, QRectF(x, 0, 24, 32), 1);
            }
        }
        const auto moved = nativePreviewTile(*repeated, frame.size(), {72, 0});
        if (!require(repeated->mosaicTiles.totalCost() == 0 && repeated->detailJobsStarted == 1 &&
                     !moved.isNull() && moved.pixelColor(0, 0) == Qt::red,
                     "fast panning reuses in-flight detail with zero reusable budget"))
        {
            return 1;
        }

        QFile green(snapshot->filePath("active.png"));
        QFile bundle(snapshot->filePath("old.png"));
        const auto offset = old->spans[1].bytes;
        if (!green.open(QIODevice::ReadOnly) || !bundle.open(QIODevice::Append) ||
            bundle.write(green.readAll()) != green.size() || !bundle.flush())
        {
            return 1;
        }
        const auto bytes = uint64_t(green.size());
        bundle.close();
        auto blend = std::make_shared<mosaicraft::EditorTileRaster>(*old->raster);
        blend->columns = blend->rows = 1;
        blend->overlay = 0.5;
        blend->reference = std::make_shared<mosaicraft::TargetImage>(cv::Mat(32, 24, CV_8UC3, cv::Scalar()));
        const auto edited = PreviewImage::openMosaic(snapshot, {1, 1}, frame.size(), old->overview, blend,
                                                     {1}, old->spans);
        {
            QPainter painter(&frame);
            edited->paint(&painter, frame.rect(), 1);
        }
        const bool replaced = edited->replaceTile(0, 2, {offset, bytes}, old->overview);
        const auto after = nativePreviewTile(*edited, frame.size());
        if (!require(replaced && edited->detailJobsStarted == 2 && !after.isNull() &&
                     after.pixelColor(0, 0) == QColor(0, 128, 0),
                     "late mixed detail cannot overwrite a replacement"))
        {
            return 1;
        }

        const auto prefetched = PreviewImage::openMosaic(snapshot, {6, 1}, frame.size(), old->overview, old->raster,
                                                         {1, 2, 0, 0, 0, 0}, {{}, {0, offset}, {offset, bytes}});
        prefetched->prefetchEnabled = true;
        prefetched->setCacheLimitKiB(64);
        prefetched->setPrefetchPaused(true);
        const auto foreground = nativePreviewTile(*prefetched, frame.size());
        const bool paused = prefetched->detailJobsStarted == 1;
        prefetched->setPrefetchPaused(false);
        QEventLoop warmup;
        QTimer poll;
        connect(&poll, &QTimer::timeout, &warmup, [&]
        {
            if (prefetched->mosaicTiles.contains(2))
            {
                warmup.quit();
            }
        });
        poll.start(5);
        QTimer::singleShot(2000, &warmup, &QEventLoop::quit);
        warmup.exec();
        const bool readyBeforePan = prefetched->mosaicTiles.contains(2);
        const auto revealed = nativePreviewTile(*prefetched, frame.size(), {24, 0});
        if (!require(paused && readyBeforePan && !foreground.isNull() && foreground.pixelColor(0, 0) == Qt::red &&
                     prefetched->detailJobsStarted == 2 && !revealed.isNull() && revealed.pixelColor(0, 0) == Qt::green &&
                     prefetched->mosaicTiles.contains(1), "prefetch respects pause and keeps the foreground cached"))
        {
            return 1;
        }

        prefetched->releaseViewport(nullptr);
        prefetched->setCacheLimitKiB(0);
        prefetched->setCacheLimitKiB(64);
        {
            QPainter painter(&frame);
            prefetched->paint(&painter, frame.rect(), 0.1);
        }
        const bool overviewStartsCold = prefetched->detailJobsStarted == 2;
        QTimer::singleShot(2000, &warmup, &QEventLoop::quit);
        warmup.exec();
        if (!require(overviewStartsCold && prefetched->mosaicTiles.contains(1) && prefetched->mosaicTiles.contains(2),
                     "an idle overview can warm the entire small snapshot"))
        {
            return 1;
        }
    }
    return 0;
}
