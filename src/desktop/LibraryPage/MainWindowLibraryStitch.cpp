#include "MainWindow.h"
#include "LibraryLocation.h"
#include "ExportPage/ImagePreviewView.h"
#include "core/LibraryStitch.h"
#include "core/UnicodeIO.h"
#include "ui_LibraryWindow.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGraphicsItem>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPainter>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollBar>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>
#include <cmath>

namespace
{
using namespace mosaicraft;

class StitchCanvas final : public QGraphicsItem
{
public:
    StitchCanvas(int width, int height) : bounds(0, 0, width, height) {}

    QRectF boundingRect() const override { return bounds; }

    void paint(QPainter *painter, const QStyleOptionGraphicsItem *, QWidget *) override
    {
        painter->setRenderHint(QPainter::SmoothPixmapTransform);
        painter->fillRect(bounds, QColor(kLibraryStitchBackground, kLibraryStitchBackground, kLibraryStitchBackground));
        if (!overview.isNull())
        {
            painter->drawImage(bounds, overview);
        }
        if (!detail.isNull())
        {
            painter->drawImage(detailBounds, detail);
        }
    }

    QImage overview, detail;
    QRectF detailBounds;

private:
    QRectF bounds;
};

class StitchDialog final : public QDialog
{
    Q_DECLARE_TR_FUNCTIONS(LibraryStitchDialog)

public:
    StitchDialog(QWidget *parent, DesktopTasks &tasks, QString database)
        : QDialog(parent), tasks(tasks), database(std::move(database))
    {
        setAttribute(Qt::WA_DeleteOnClose);
        setWindowModality(Qt::WindowModal);
        setObjectName(QStringLiteral("libraryStitchDialog"));
        setWindowTitle(tr("图库预览与拼接导出"));
        resize(900, 680);
        auto *body = new QVBoxLayout(this);
        layoutControls = new QWidget(this);
        auto *controls = new QHBoxLayout(layoutControls);
        controls->setContentsMargins(0, 0, 0, 0);
        aspect = new QComboBox(layoutControls);
        aspect->setObjectName(QStringLiteral("libraryStitchAspect"));
        for (const auto *ratio : {"1:1", "16:9", "9:16"})
        {
            aspect->addItem(QString::fromLatin1(ratio), QString::fromLatin1(ratio));
        }
        aspect->addItem(tr("自定义比例"), QStringLiteral("ratio"));
        aspect->addItem(tr("自定义列数"), QStringLiteral("columns"));
        customAspect = new QLineEdit(QStringLiteral("4:3"), layoutControls);
        customAspect->setAccessibleName(tr("自定义比例"));
        customAspect->setMaximumWidth(94);
        columns = new QSpinBox(layoutControls);
        columns->setObjectName(QStringLiteral("libraryStitchColumns"));
        columns->setAccessibleName(tr("自定义列数"));
        columns->setRange(1, INT_MAX);
        columns->setValue(3);
        controls->addWidget(new QLabel(tr("布局"), layoutControls));
        controls->addWidget(aspect);
        controls->addWidget(customAspect);
        controls->addWidget(columns);
        controls->addStretch();
        body->addWidget(layoutControls);

        auto *viewTools = new QHBoxLayout;
        auto *fit = new QPushButton(tr("适应窗口"), this);
        auto *actualSize = new QPushButton(QStringLiteral("1:1"), this);
        actualSize->setToolTip(tr("按实际像素显示"));
        info = new QLabel(this);
        viewTools->addWidget(info, 1);
        viewTools->addWidget(fit);
        viewTools->addWidget(actualSize);
        body->addLayout(viewTools);
        view = new ImagePreviewView(this);
        view->setObjectName(QStringLiteral("libraryStitchPreview"));
        body->addWidget(view, 1);
        connect(fit, &QPushButton::clicked, view, &ImagePreviewView::fitImage);
        connect(actualSize, &QPushButton::clicked, view, &ImagePreviewView::actualSize);

        outputControls = new QWidget(this);
        auto *output = new QHBoxLayout(outputControls);
        output->setContentsMargins(0, 0, 0, 0);
        format = new QComboBox(outputControls);
        format->addItem(QStringLiteral("PNG"), QStringLiteral("png"));
        format->addItem(QStringLiteral("JPEG"), QStringLiteral("jpg"));
        format->addItem(QStringLiteral("WebP"), QStringLiteral("webp"));
        format->addItem(QStringLiteral("TIFF"), QStringLiteral("tiff"));
        quality = new QSpinBox(outputControls);
        quality->setAccessibleName(tr("质量"));
        quality->setRange(1, 100);
        quality->setValue(100);
        pngLevel = new QSpinBox(outputControls);
        pngLevel->setAccessibleName(tr("压缩级别"));
        pngLevel->setRange(1, 9);
        pngLevel->setValue(6);
        qualityLabel = new QLabel(tr("质量"), outputControls);
        pngLabel = new QLabel(tr("压缩级别"), outputControls);
        thumbnail = new QCheckBox(tr("保存结果预览图"), outputControls);
        thumbnail->setObjectName(QStringLiteral("libraryStitchThumbnail"));
        output->addWidget(new QLabel(tr("导出格式"), outputControls));
        output->addWidget(format);
        output->addWidget(qualityLabel);
        output->addWidget(quality);
        output->addWidget(pngLabel);
        output->addWidget(pngLevel);
        output->addWidget(thumbnail);
        output->addStretch();
        body->addWidget(outputControls);
        message = new QLabel(this);
        message->setTextFormat(Qt::PlainText);
        message->setWordWrap(true);
        body->addWidget(message);
        progress = new QProgressBar(this);
        progress->hide();
        body->addWidget(progress);
        auto *actions = new QHBoxLayout;
        actions->addStretch();
        save = new QPushButton(tr("导出…"), this);
        save->setObjectName(QStringLiteral("libraryStitchExport"));
        close = new QPushButton(tr("关闭"), this);
        actions->addWidget(close);
        actions->addWidget(save);
        body->addLayout(actions);

        layoutDelay.setSingleShot(true);
        layoutDelay.setInterval(180);
        previewDelay.setSingleShot(true);
        previewDelay.setInterval(100);
        connect(&layoutDelay, &QTimer::timeout, this, &StitchDialog::loadLayout);
        connect(&previewDelay, &QTimer::timeout, this, &StitchDialog::loadPreview);
        connect(aspect, &QComboBox::currentIndexChanged, this, &StitchDialog::queueLayout);
        connect(customAspect, &QLineEdit::textChanged, this, &StitchDialog::queueLayout);
        connect(columns, &QSpinBox::valueChanged, this, &StitchDialog::queueLayout);
        connect(format, &QComboBox::currentIndexChanged, this, &StitchDialog::updateFormat);
        connect(view, &ImagePreviewView::zoomChanged, this, [this] { previewDelay.start(); });
        connect(view->horizontalScrollBar(), &QScrollBar::valueChanged, this, [this] { previewDelay.start(); });
        connect(view->verticalScrollBar(), &QScrollBar::valueChanged, this, [this] { previewDelay.start(); });
        connect(save, &QPushButton::clicked, this, &StitchDialog::exportImage);
        connect(close, &QPushButton::clicked, this, &StitchDialog::reject);
        connect(this, &QDialog::finished, this, [this]
        {
            this->tasks.cancel(layoutTask);
            this->tasks.cancel(previewTask);
        });
        queueLayout();
    }

    void reject() override
    {
        if (exportTask)
        {
            tasks.cancel(exportTask);
            close->setEnabled(false);
            message->setText(tr("正在取消导出…"));
            return;
        }
        QDialog::reject();
    }

private:
    LibraryStitchOptions options() const
    {
        const auto mode = aspect->currentData().toString();
        if (mode == QStringLiteral("columns"))
        {
            return {{}, columns->value()};
        }
        const auto value = mode == QStringLiteral("ratio") ? customAspect->text().trimmed() : mode;
        return {(value.isEmpty() ? QStringLiteral("invalid") : value).toStdString(), 0};
    }

    void queueLayout()
    {
        const auto mode = aspect->currentData().toString();
        columns->setVisible(mode == QStringLiteral("columns"));
        customAspect->setVisible(mode == QStringLiteral("ratio"));
        tasks.cancel(layoutTask);
        tasks.cancel(previewTask);
        layoutTask = previewTask = 0;
        layout.reset();
        lastCells = detailCells = {};
        canvas = nullptr;
        view->setCanvasItem(nullptr);
        info->setText(tr("正在读取图库…"));
        message->clear();
        save->setEnabled(false);
        layoutDelay.start();
    }

    void loadLayout()
    {
        const auto path = database.toStdString();
        const auto chosen = options();
        const auto value = std::make_shared<LibraryStitchLayout>();
        const QPointer<StitchDialog> self(this);
        layoutTask = tasks.submit([path, chosen, value](auto &, auto &)
        {
            return planLibraryStitch(path, chosen, *value);
        }, [self, value](quint64 id, DesktopTaskResult result)
        {
            if (!self || self->layoutTask != id)
            {
                return;
            }
            self->layoutTask = 0;
            self->layoutUpdated(value, std::get<ServiceResult>(result));
        }, {}, {}, true);
    }

    void layoutUpdated(const std::shared_ptr<LibraryStitchLayout> &value, const ServiceResult &result)
    {
        if (!result.ok)
        {
            info->clear();
            message->setText(QString::fromStdString(result.message));
            return;
        }
        layout = value;
        info->setText(tr("%L1 张 · %L2 列 × %L3 行 · %L4 × %L5 像素")
            .arg(layout->ordered.size()).arg(layout->columns).arg(layout->rows).arg(layout->width()).arg(layout->height()));
        canvas = new StitchCanvas(layout->width(), layout->height());
        view->setCanvasItem(canvas);
        updateFormat();
        previewDelay.start();
    }

    void loadPreview()
    {
        if (!canvas || exportTask)
        {
            return;
        }
        const auto scale = view->transform().m11();
        const bool overview = scale * std::max(layout->width(), layout->height()) <= 1350;
        if (overview && !canvas->overview.isNull())
        {
            return;
        }
        cv::Rect region(0, 0, layout->columns, layout->rows);
        if (!overview)
        {
            const auto visible = view->mapToScene(view->viewport()->rect()).boundingRect().intersected(canvas->boundingRect());
            if (visible.isEmpty())
            {
                return;
            }
            const int left = static_cast<int>(visible.left() / layout->tileWidth);
            const int top = static_cast<int>(visible.top() / layout->tileHeight);
            const int right = static_cast<int>(std::ceil(visible.right() / layout->tileWidth));
            const int bottom = static_cast<int>(std::ceil(visible.bottom() / layout->tileHeight));
            region = cv::Rect(left, top, right - left, bottom - top);
        }
        if ((previewTask && region == lastCells) || (!overview && region == detailCells))
        {
            return;
        }
        tasks.cancel(previewTask);
        lastCells = region;
        const auto value = layout;
        const auto pixels = std::make_shared<cv::Mat>();
        const QPointer<StitchDialog> self(this);
        previewTask = tasks.submit([value, pixels, region, overview](auto &, auto &runtime)
        {
            *pixels = renderLibraryStitchPreview(*value, region, overview ? 1200 : 1600, &runtime);
            return ServiceResult::success();
        }, [self, region, overview, pixels](quint64 id, DesktopTaskResult result)
        {
            if (!self || self->previewTask != id)
            {
                return;
            }
            self->previewTask = 0;
            if (!std::get<ServiceResult>(result).ok || pixels->empty())
            {
                return;
            }
            self->showRegion(*pixels, region, overview);
        }, {}, {}, true);
    }

    void showRegion(const cv::Mat &pixels, const cv::Rect &cells, bool overview)
    {
        auto image = QImage(pixels.data, pixels.cols, pixels.rows, pixels.step, QImage::Format_BGR888).copy();
        if (overview)
        {
            canvas->overview = std::move(image);
        }
        else
        {
            detailCells = cells;
            canvas->detail = std::move(image);
            canvas->detailBounds = QRectF(cells.x * layout->tileWidth, cells.y * layout->tileHeight,
                cells.width * layout->tileWidth, cells.height * layout->tileHeight);
        }
        canvas->update();
    }

    void updateFormat()
    {
        const auto codec = format->currentData().toString();
        const bool lossy = codec == QStringLiteral("jpg") || codec == QStringLiteral("webp");
        quality->setVisible(lossy);
        qualityLabel->setVisible(lossy);
        const bool png = codec == QStringLiteral("png");
        pngLevel->setVisible(png);
        pngLabel->setVisible(png);
        if (layout)
        {
            detail::OutputPlan plan;
            std::string error;
            save->setEnabled(!exportTask && planLibraryStitchOutput(*layout, "gallery", codec.toStdString(), plan, error));
            message->setText(QString::fromStdString(error));
        }
    }

    void exportImage()
    {
        LibraryStitchRequest request;
        request.dbPath = database.toStdString();
        request.version = layout->version;
        request.layout = options();
        request.format = format->currentData().toString().toStdString();
        request.quality = quality->value();
        request.pngLevel = pngLevel->value();
        request.thumbnail = thumbnail->isChecked();
        const auto extension = QString::fromStdString(request.format);
        const auto selected = QFileDialog::getSaveFileName(this, tr("保存图库拼接图"),
            QDir::home().filePath(QStringLiteral("gallery.") + extension),
            QStringLiteral("%1 (*.%2)").arg(format->currentText(), extension), nullptr, QFileDialog::DontConfirmOverwrite);
        if (selected.isEmpty())
        {
            return;
        }
        request.outputPath = detail::outputPathForFormat(selected.toStdString(), request.format);
        const auto target = u8path(request.outputPath);
        auto preview = target;
        preview.replace_extension();
        preview += "_preview.jpg";
        if (QFileInfo::exists(QString::fromStdString(request.outputPath)) ||
            (request.thumbnail && QFileInfo::exists(QString::fromStdString(pathToUtf8(preview)))))
        {
            if (QMessageBox::question(this, windowTitle(), tr("输出文件已存在。替换现有文件？")) != QMessageBox::Yes)
            {
                return;
            }
            request.overwrite = true;
        }
        tasks.cancel(previewTask);
        previewTask = 0;
        setExporting(true);
        const QPointer<StitchDialog> self(this);
        exportTask = tasks.submit([request](auto &, auto &runtime)
        {
            return exportLibraryStitch(request, runtime);
        }, [self](quint64 id, DesktopTaskResult result)
        {
            if (!self || self->exportTask != id)
            {
                return;
            }
            self->exportTask = 0;
            self->setExporting(false);
            const auto &status = std::get<ServiceResult>(result);
            const auto &diagnostic = status.runtime.diagnostic.message;
            self->message->setText(status.ok ? tr("已保存拼接图。") :
                QString::fromStdString(diagnostic.empty() ? status.message : diagnostic));
            if (status.runtime.diagnostic.code == "preview_conflict")
            {
                self->queueLayout();
            }
            self->previewDelay.start();
        }, [self](quint64 id, const ProgressSnapshot &update)
        {
            if (self && self->exportTask == id)
            {
                const auto percent = update.stagePercent();
                self->progress->setRange(0, percent ? 100 : 0);
                self->progress->setValue(percent ? qRound(*percent) : 0);
            }
        });
    }

    void setExporting(bool active)
    {
        layoutControls->setEnabled(!active);
        outputControls->setEnabled(!active);
        save->setEnabled(!active);
        progress->setVisible(active);
        progress->setRange(0, 0);
        close->setEnabled(true);
        close->setText(active ? tr("取消导出") : tr("关闭"));
        if (active)
        {
            message->setText(tr("正在导出图库拼接图…"));
        }
    }

    DesktopTasks &tasks;
    QString database;
    QWidget *layoutControls, *outputControls;
    QComboBox *aspect, *format;
    QLineEdit *customAspect;
    QSpinBox *columns, *quality, *pngLevel;
    QLabel *info, *message, *qualityLabel, *pngLabel;
    QCheckBox *thumbnail;
    QPushButton *save, *close;
    QProgressBar *progress;
    ImagePreviewView *view;
    StitchCanvas *canvas = nullptr;
    QTimer layoutDelay, previewDelay;
    quint64 layoutTask = 0, previewTask = 0, exportTask = 0;
    std::shared_ptr<const LibraryStitchLayout> layout;
    cv::Rect lastCells, detailCells;
};
} // namespace

void MainWindow::showLibraryStitch()
{
    const auto *entry = libraries.find(libraryUi->libraryList->currentIndex().data(Qt::UserRole).toString());
    if (entry && !busy())
    {
        (new StitchDialog(libraryWindow, tasks, libraryDatabaseAt(entry->root, entry->managed)))->show();
    }
}
