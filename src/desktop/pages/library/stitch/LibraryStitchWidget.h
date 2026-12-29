#pragma once

#include "tasks/DesktopTasks.h"
#include "core/library/LibraryStitch.h"

#include <QTimer>
#include <QWidget>

#include <memory>

class ImagePreviewView;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QToolButton;
class StitchCanvasItem;

class LibraryStitchWidget final : public QWidget
{
    Q_OBJECT

public:
    explicit LibraryStitchWidget(DesktopTasks &tasks, QWidget *parent = nullptr);
    ~LibraryStitchWidget() override;

    void setLibrary(const QString &name, const QString &database, bool active);
    void setActive(bool active);
    void invalidate();
    bool isExporting() const { return m_exportTask != 0; }
    void cancelExport();

private:
    mosaicraft::LibraryStitchOptions currentOptions() const;
    void queueLayout();
    void loadLayout();
    void layoutUpdated(const std::shared_ptr<mosaicraft::LibraryStitchLayout> &value,
                       const mosaicraft::ServiceResult &result);
    void loadPreview();
    void showRegion(const cv::Mat &pixels, const cv::Rect &cells, bool overview);
    void updateFormat();
    void updateZoomLabel(qreal scale);
    void exportImage();
    void setExporting(bool active);
    void openPopoutWindow();

    DesktopTasks &m_tasks;
    QString m_libraryName;
    QString m_database;
    bool m_active = false;
    bool m_needsLoad = false;

    QWidget *m_layoutControls = nullptr;
    QWidget *m_outputControls = nullptr;
    QComboBox *m_aspect = nullptr;
    QLineEdit *m_customAspect = nullptr;
    QSpinBox *m_columns = nullptr;
    QComboBox *m_format = nullptr;
    QSpinBox *m_quality = nullptr;
    QSpinBox *m_pngLevel = nullptr;
    QSpinBox *m_threads = nullptr;
    QLabel *m_qualityLabel = nullptr;
    QLabel *m_pngLabel = nullptr;
    QCheckBox *m_thumbnail = nullptr;
    QLabel *m_info = nullptr;
    QLabel *m_zoomLabel = nullptr;
    QLabel *m_message = nullptr;
    QProgressBar *m_progress = nullptr;
    QPushButton *m_exportButton = nullptr;
    QToolButton *m_popoutButton = nullptr;
    ImagePreviewView *m_view = nullptr;
    StitchCanvasItem *m_canvas = nullptr;

    QTimer m_layoutDelay;
    QTimer m_previewDelay;
    quint64 m_layoutTask = 0;
    quint64 m_previewTask = 0;
    quint64 m_exportTask = 0;
    std::shared_ptr<const mosaicraft::LibraryStitchLayout> m_layout;
    cv::Rect m_lastCells;
    cv::Rect m_detailCells;
};
