#include "DesktopSmokeWindow.h"
#include "libraries/LibraryLocation.h"
#include "ui_MainWindow.h"

#include <QApplication>
#include <QEventLoop>
#include <QLinearGradient>
#include <QMessageBox>
#include <QPainter>
#include <QPlainTextEdit>
#include <QSettings>
#include <QTemporaryDir>
#include <QTimer>
#include <cstdio>

DesktopSmokeWindow::DesktopSmokeWindow(QSettings &settings, const QDir &root, const QString &captureDirectory)
    : MainWindow(settings), root(root), captureDirectory(captureDirectory),
      target(root.filePath(QStringLiteral("目标图 · 蓝调.png"))),
      project(root.filePath(QStringLiteral("蓝调作品.mscproj")))
{
    resize(1440, 900);
}

bool require(bool passed, const char *label)
{
    if (!passed)
    {
        std::fprintf(stderr, "Desktop smoke check failed: %s\n", label);
    }
    return passed;
}

bool DesktopSmokeWindow::capture(const QString &name, QWidget *widget)
{
    QApplication::processEvents();
    return captureDirectory.isEmpty() || widget->grab().save(QDir(captureDirectory).filePath(name + ".png"));
}

bool DesktopSmokeWindow::waitUntil(const std::function<void()> &start, const std::function<bool()> &done)
{
    QEventLoop wait;
    QTimer poll;
    connect(&poll, &QTimer::timeout, &wait, [&]
    {
        if (auto *message = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
        {
            message->reject();
        }
        if (done())
        {
            wait.quit();
        }
    });
    poll.start(25);
    QTimer::singleShot(100000, &wait, &QEventLoop::quit);
    start();
    if (!done())
    {
        wait.exec();
    }
    return done();
}

bool DesktopSmokeWindow::waitForWork(const std::function<void()> &start)
{
    return waitUntil(start, [this] { return !busy(); });
}

QImage makeFixture(int index, const QSize &size)
{
    QImage image(size, QImage::Format_RGB32);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.scale(size.width() / 320.0, size.height() / 240.0);
    const int hue = (195 + index * 23) % 360;
    QLinearGradient gradient(0, 0, 320, 240);
    gradient.setColorAt(0, QColor::fromHsl(hue, 100, 37));
    gradient.setColorAt(1, QColor::fromHsl((hue + 45) % 360, 121, 137));
    painter.fillRect(QRect(0, 0, 320, 240), gradient);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor::fromHsl((hue + 118) % 360, 160, 202));
    painter.drawEllipse(QPointF(164 + (index % 4) * 25, 76), 29, 29);
    painter.setBrush(QColor::fromHsl((hue + 14) % 360, 109, 107));
    painter.drawPolygon(QPolygonF{{0, 172}, {69, 113}, {132, 158}, {210, 104}, {320, 161}, {320, 240}, {0, 240}});
    painter.setBrush(QColor::fromHsl(hue, 112, 47));
    painter.drawPolygon(QPolygonF{{0, 207}, {102, 160}, {190, 202}, {262, 145}, {320, 184}, {320, 240}, {0, 240}});
    return image;
}

QString DesktopSmokeWindow::activeLibrary() const
{
    return libraryDatabaseAt(managed.root, true);
}

bool DesktopSmokeWindow::prepareLibrary()
{
    if (!require(makeFixture(0, {960, 720}).save(target) && openPath(target), "open fixture document"))
    {
        return false;
    }
    documents[activeDocument].file = project;
    ui->seedEdit->setText("1024");
    ui->adaptiveWeights->setChecked(false);
    ui->tileWidth->setValue(24);
    ui->tileHeight->setValue(32);
    previewFiles = std::make_unique<QTemporaryDir>(root.filePath("preview-XXXXXX"));
    const auto source = root.filePath(QStringLiteral("原始素材"));
    const auto built = root.filePath(QStringLiteral("默认素材库"));
    const auto bitmap = QDir(source).filePath("source.bmp");
    const auto second = QDir(source).filePath("second.png");
    if (!require(QDir().mkpath(source) && makeFixture(2, {320, 240}).save(bitmap) &&
                 makeFixture(9, {180, 320}).save(second), "material source fixtures"))
    {
        return false;
    }
    managed = LibraryRegistry::draft(built, true);
    managed.source = source;
    if (!require(waitForWork([&]
    {
                     runLibraryTask("create-managed-library", libraryBuildRequest(managed),
                                    tr("正在建库…"), managed, true);
                 }) && QFileInfo(activeLibrary()).isFile() && libraries.defaultId() == managed.id,
                 "managed library is published and registered"))
    {
        qWarning().noquote() << logOutput->toPlainText();
        return false;
    }
    bindLibrary(documents[activeDocument], managed);
    return true;
}
