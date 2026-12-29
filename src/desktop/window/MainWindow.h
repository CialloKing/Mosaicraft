#pragma once

#include "libraries/LibraryRegistry.h"
#include "pages/library/LibraryWindowDialog.h"
#include "tasks/DesktopTasks.h"
#include "project/DesktopProject.h"
#include "core/project/ProjectService.h"

#include <QHash>
#include <QImage>
#include <QJsonObject>
#include <QJsonArray>
#include <QMainWindow>
#include <QPixmap>
#include <QStringList>

#include <memory>

#ifdef Q_OS_WIN
#include "platform/windows/WindowsFirstFrame.h"
#endif

class QAction;
class QCloseEvent;
class QComboBox;
class QDialog;
class QDragEnterEvent;
class QDropEvent;
class QGraphicsScene;
class QGraphicsView;
class QLabel;
class QListWidgetItem;
class QStandardItemModel;
class QPushButton;
class QNetworkAccessManager;
class QPaintEvent;
class QPlainTextEdit;
class QProgressBar;
class QSettings;
class QTemporaryDir;
class QTimer;
class PreviewImage;
class LibraryWindowDialog;
class LibraryCardWidget;
class MiniLibraryButton;
class StitchThumbCanvas;
class HueRibbonWidget;
class ToneBarWidget;
class HueBarListWidget;
class LightnessHistWidget;
class LabGamutPlotWidget;
class ChromaBreakdownWidget;
class LibraryMaterialsWidget;
class LibraryStitchWidget;
class LibrarySettingsWidget;

namespace Ui
{
class LibraryWindow;
class MainWindow;
}

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(QSettings &settings, QWidget *parent = nullptr);
    ~MainWindow() override;
    void start(const QString &path);
    bool openPath(const QString &path);

protected:
    void closeEvent(QCloseEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    bool eventFilter(QObject *object, QEvent *event) override;
#ifdef Q_OS_WIN
    void paintEvent(QPaintEvent *event) override;
    bool nativeEvent(const QByteArray &eventType, void *message, qintptr *result) override;
#endif

private:
    friend class DesktopSmokeWindow;
    enum class Workspace { Edit, Export };
    enum class Job { None, Export, PortablePreview, Library, Tool };
    enum class ViewMode { Target, Result, Compare };

    struct Document
    {
        QString file;
        QString manifest;
        QString target;
        QString library;
        QString libraryId;
        QString libraryRoot;
        bool libraryManaged = false;
        QString resultImage;
        QPixmap resultThumbnail;
        QString outputLocation;
        QString resultMessage;
        QSize sourceSize;
        QSize resultSize;
        QSize projectGrid;
        QSize projectTile;
        QSize previewGrid;
        std::shared_ptr<PreviewImage> preview, targetPreview, referencePreview;
        QImage reference;
        std::optional<mosaicraft::MosaicRequest> previewRequest;
        std::optional<DesktopPreviewInfo> previewInfo;
        bool previewOptionsCurrent = false;
        QJsonArray edits;
        QList<QJsonArray> undoEdits, redoEdits;
        std::shared_ptr<std::vector<int>> previewIds;
        QImage heatmap;
        QString layout;
        QJsonObject options;
        int id = -1;
        int selectedTile = -1;
        ViewMode view = ViewMode::Target;
        bool exportSucceeded = false;
        bool dirty = false;
    };

    struct JobState
    {
        Job type = Job::None;
        int documentIndex = -1;
        QString destination;
        QString libraryOperation;
        LibraryEntry libraryEntry;
        bool makeDefault = false;
        bool cancelRequested = false;
    };

    void setupMenu();
#ifdef Q_OS_WIN
    void setupWindowsTitleBar();
#endif
    void setupEditor();
    void setupExport();
    void showOutputPlan();
    void inspectTarget();
    void managePortableProject();
    void showToolReport(const QString &title, const QString &report);
    QString outputDestination() const;
    void setupDocumentOptions();
    void setupLibraryWindow();
    void showLibraryWindow();
    void startLibraryChecks();
    void checkNextStartupLibrary();
    void finishStartupLibraryCheck(quint64 id, DesktopTaskResult result);
    void cancelStartupLibraryCheck(const QString &id);
    void setupLogWindow();
    void updateLogWindow();
    void appendLog(const QString &text, bool completeLine = true);
    void showTaskProgress(quint64 id, const mosaicraft::ProgressSnapshot &progress);
    quint64 submitTask(DesktopTasks::Work work, DesktopTasks::Completion done, bool background = false,
                       std::optional<DesktopTaskRecord> record = {});
    DesktopTaskRecord documentTaskRecord(const QString &type, const QString &destination,
                                         nlohmann::json request, bool monitor) const;
    static DesktopTaskRecord buildTaskRecord(const QString &type, const mosaicraft::BuildRequest &request,
                                             const LibraryEntry &entry);
    void showTaskHistory();
    void restoreTaskParameters(const QJsonObject &record);
    void restoreLibraryTask(const QString &type, const QJsonObject &request);
    void restoreLibraryParameters(const QString &type, mosaicraft::BuildRequest request,
                                  const QString &id, const QString &name);
    void yieldStartupCheck();
    std::function<void(QDialog &, std::function<void(const DesktopCapabilities &)>)> deviceProbe();
    void probeCapabilities(QDialog &dialog, std::function<void(const DesktopCapabilities &)> done);
    QString progressStageLabel(const QString &stage) const;
    void setupTaskDialog();
    void showTaskDialog(QWidget *window);
    void setTaskMessage(const QString &message);
    void dismissTaskDialog();
    void stopTasks();
    void finishClosing();
    void switchWorkspace(Workspace workspace);
    void newDocument();
    bool openBoundPath(const QString &path, const LibraryEntry *binding, bool previewPortable = true);
    void addDocument(Document document);
    void showDocument(int index);
    QString documentName(const Document &document) const;
    void updateTab();
    void closeDocument(int index);
    bool confirmClose(int index);
    bool saveDocument(int index, bool saveAs);
    void chooseDocument();
    void rememberFile(const QString &path);
    void updateRecentMenu();
    bool busy() const;
    bool previewCurrent() const;
    void updateEditorControls();
    void setViewMode(ViewMode mode);
    void refreshCanvas(bool preserveView = false);
    void fitCanvas();
    void setZoom(qreal factor, bool fit);
    void placeCanvas();
    bool handleCanvasEvent(QObject *object, QEvent *event);
    void updateEditorAspectRatios();
    void setupPreviewSession();
    void refreshPreviewMemory();
    void updatePreviewPrefetch();
    void distributePreviewMemory(qsizetype budgetKiB);
    void closePreviewSession();
    void generatePreview();
    void startPreview(const QImage &savedOverview = {});
    bool matchesSnapshotOptions(const Document &document) const;
    bool finishPortablePreview(const JobState &completed, mosaicraft::EditorPreviewResult &result,
                               QString &message);
    void selectTile(QGraphicsView *view, const QPoint &point);
    void replaceTile(QListWidgetItem *item);
    void loadSelectedTile();
    void restoreEdits(int direction, bool clearAll = false);
    void generateHeatmap();
    void updateTileInspection(const mosaicraft::EditorCandidatesResult *result = nullptr);
    void startEditorTask(const QString &operation, DesktopTasks::Work work,
                         std::optional<mosaicraft::MosaicRequest> request = {},
                         std::optional<mosaicraft::EditorEdit> edit = {},
                         std::optional<QJsonArray> nextEdits = {}, int direction = 0);
    void finishEditorTask(quint64 id, DesktopTaskResult result, std::optional<mosaicraft::MosaicRequest> request,
                          std::optional<mosaicraft::EditorEdit> edit, std::optional<QJsonArray> nextEdits, int direction);
    bool matchesPreview(const mosaicraft::MosaicRequest &request, const mosaicraft::MosaicRequest &previous) const;
    void formChanged();
    QJsonObject captureOptions() const;
    void applyOptions(const QJsonObject &options);
    void updateSummaries();
    void updateOutputControls();
    void refreshExportPreview();
    void chooseOutput();
    static void setupZipCompression(QComboBox *combo);
    std::optional<int> htmlZipLevel() const;
    QString suggestedOutput() const;
    mosaicraft::MosaicRequest buildMosaicRequest(const Document &document, const QString &destination,
                                                 bool preview = false) const;
    mosaicraft::ProjectRequest buildProjectRequest(const Document &document, const QString &destination,
                                                   bool preview = false) const;
    bool outputQualityExplicit = false;
    mosaicraft::AvifEncodingOptions avifOptions;
    void syncAvifControls();
    void readAvifControls();
    void applyEncodingOptions(mosaicraft::MosaicEngine::Config &config) const;
    void applyExecutionOptions(mosaicraft::MosaicEngine::Config &config, bool useDevice) const;
    void exportDocument();
    void runExport(const QString &destination);
    void finishExport(const JobState &completed, bool ok, const mosaicraft::ServiceResult &body);
    void runJob(Job type, const QString &destination);
    void runToolTask(bool inLibrary, const QString &message, DesktopTasks::Work work,
                     std::function<void(const DesktopToolResult &)> done, std::optional<DesktopTaskRecord> record = {});
    void runNormalization(mosaicraft::BuildRequest request, const LibraryEntry &entry);
    void showLibraryMaterials();
    void showLibraryStitch();
    void normalizeLibraryImages();
    void purgeLibraryRecords();
    void exportLibraryUsage(const QString &database, const QString &selectionMode);
    void libraryMaterialsChanged(const LibraryEntry &entry, const QString &notice);
    void finishJob(quint64 id, DesktopTaskResult result);
    void refreshLibraryPage(const QString &select = {});
    void selectLibrary(const QString &id, bool force = false);
    void setLibrarySidebarCollapsed(bool collapsed);
    void setLibraryTab(int index);
    bool confirmLibrarySettingsLeave();
    bool saveLibrarySettings(const LibraryEntry &edited);
    void setDefaultLibraryById(const QString &id);
    void openLibraryDirectoryById(const QString &id);
    void removeLibraryById(const QString &id);
    void showLibraryCardMenu(const QString &id, const QPoint &globalPos);
    void updateLibraryActions();
    void refreshLibraryDetail();
    void renderLibraryOverview(const LibraryEntry &entry, const QJsonObject &stats);
    void loadLibrarySummaries();
    void loadLibraryThumbnails();
    void requestLibraryReport(bool foreground = false);
    void importLibrary();
    void createLibrary();
    void editLibrary();
    void appendLibrary();
    void syncLibrary();
    void checkSelectedLibrary(bool deep = false);
    QString saveLibraryCheck(const QString &id, const QString &database, bool ok, const mosaicraft::DesktopLibraryResult &result,
                             const QString &message);
    QString libraryFailure(const mosaicraft::ServiceResult &result, const QString &message) const;
    QString libraryTaskFailure(const QString &operation, const LibraryEntry &entry, const QString &database,
                               const QString &reason) const;
    QString libraryDatabaseUnavailable(const LibraryEntry &entry) const;
    void showLibraryReport();
    void renderLibraryReport(const LibraryEntry &entry, const QJsonObject &stats);
    static mosaicraft::BuildRequest libraryReadRequest(const QString &database, const QString &root = {});
    mosaicraft::BuildRequest libraryBuildRequest(const LibraryEntry &entry, bool append = false) const;
    void invalidateLibraryPreviews(const QString &root);
    void cancelLibraryTask();
    bool runLibraryTask(const QString &operation, mosaicraft::BuildRequest request, const QString &message,
                        const LibraryEntry &entry = {}, bool makeDefault = false, mosaicraft::DatabaseRequest read = {});
    void finishLibraryTask(const JobState &task, const mosaicraft::DesktopLibraryResult &result, const QString &message);
    void bindLibrary(Document &document, const LibraryEntry &entry) const;
    void refreshDocumentLibrarySelector();
    void applyDocumentLibrary(const LibraryEntry &entry);
    QString documentLibraryRoot(const Document &document) const;
    bool chooseProjectLibrary(LibraryEntry &entry, bool allowEmpty, const QString &selected = {});
    bool ensureDocumentLibrary(Document &document);
    QString documentLibrary(const Document &document) const;
    void showAbout();
    void checkUpdates();

    std::unique_ptr<Ui::MainWindow> ui;
#ifdef Q_OS_WIN
    WindowsFirstFrame firstFrame;
#endif
    QSettings &settings;
    LibraryRegistry libraries;
    QGraphicsScene *canvasScene;
    QGraphicsScene *compareScene;
    QNetworkAccessManager *network;
    DesktopTasks tasks;
    quint64 jobTask = 0, editorTask = 0, startupTask = 0;
    QStringList startupLibraryChecks;
    qsizetype startupChecksCompleted = 0;
    QString startupLibraryId;
    QString startupLibraryDatabase;
    QDialog *logWindow = nullptr;
    QPlainTextEdit *logOutput = nullptr;
    QWidget *taskDialog = nullptr;
    QLabel *taskMessage = nullptr;
    QLabel *taskCounts = nullptr;
    QProgressBar *taskProgress = nullptr;
    QLabel *taskProgressPercent = nullptr;
    QLabel *backgroundProgressLabel = nullptr;
    QProgressBar *backgroundProgressBar = nullptr;
    QLabel *backgroundProgressPercent = nullptr;
    QPushButton *taskCancel = nullptr;
    std::unique_ptr<QTemporaryDir> previewFiles;
    std::shared_ptr<QTemporaryDir> pendingPreview;
    QList<QWidget *> fields;
    QVector<Document> documents;
    QJsonObject defaultOptions;
    struct LibraryThumbCache
    {
        QJsonObject stamp;
        QPixmap pixmap;
    };

    LibraryWindowDialog *libraryWindow = nullptr;
    std::unique_ptr<Ui::LibraryWindow> libraryUi;
    QString selectedLibraryId;
    bool librarySidebarCollapsed = false;
    bool libraryCapabilitiesProbed = false;
    int libraryTabIndex = 0;
    QHash<QString, LibraryCardWidget *> libraryCards;
    QHash<QString, MiniLibraryButton *> libraryMiniButtons;
    StitchThumbCanvas *overviewStitchCanvas = nullptr;
    HueRibbonWidget *overviewHueRibbon = nullptr;
    ToneBarWidget *overviewToneBar = nullptr;
    HueBarListWidget *reportHueBars = nullptr;
    LightnessHistWidget *reportLHist = nullptr;
    LabGamutPlotWidget *reportLabPlot = nullptr;
    ChromaBreakdownWidget *reportChromaBars = nullptr;
    LibraryMaterialsWidget *libraryMaterialsWidget = nullptr;
    LibraryStitchWidget *libraryStitchWidget = nullptr;
    LibrarySettingsWidget *librarySettingsWidget = nullptr;
    QTimer *reportChromaDelay = nullptr;
    quint64 libraryReportTask = 0;
    QHash<QString, quint64> libraryThumbTasks;
    QHash<QString, LibraryThumbCache> libraryThumbs;
    QHash<QString, QJsonObject> libraryReports;
    QHash<QString, QJsonObject> librarySummaries;
    QStringList recentFiles;
    JobState job;
    QPointF canvasCenter;
    QPoint mouseStart;
    QPointF panStart;
    QGraphicsView *dragView = nullptr;
    qreal zoom = 1;
    QString editorOperation, pendingExport;
    int editorOwner = -1;
    int currentCandidate = 0;
    QAction *heatmapLayer = nullptr, *repeatLayer = nullptr, *editLayer = nullptr;
    QAction *emptyLayer = nullptr, *missingLayer = nullptr;
    QAction *restoreTileAction = nullptr, *clearEditsAction = nullptr, *undoEditAction = nullptr, *redoEditAction = nullptr;
    int nextDocumentId = 0;
    int activeDocument = -1;
    bool fitView = true;
    bool closing = false;
};

QPixmap loadPreviewImage(const QString &path, QSize limit, QSize *sourceSize = nullptr);
