#include "window/MainWindow.h"
#include "app/DesktopTheme.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "dialogs/Dialogs.h"
#include "canvas/PreviewImage.h"
#include "core/image/ImageSource.h"
#include "ui_LibraryWindow.h"
#include "ui_MainWindow.h"

#include <QAction>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QEvent>
#include <QFileInfo>
#include <QGraphicsScene>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QKeySequence>
#include <QList>
#include <QMainWindow>
#include <QMessageBox>
#include <QMimeData>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QObject>
#include <QPixmap>
#include <QSettings>
#include <QSize>
#include <QString>
#include <QStringLiteral>
#include <QTemporaryDir>
#include <QToolButton>
#include <QUrl>
#include <QVersionNumber>
#include <QWidget>
#include <QWindowStateChangeEvent>

#include <algorithm>
#include <utility>

namespace
{
const QString repositoryUrl = QStringLiteral("https://github.com/CialloKing/Mosaicraft");
const QUrl releasePage(repositoryUrl + QStringLiteral("/releases/latest"));

void applyProgramMemoryLimit(const QSettings &settings)
{
    if (!mosaicraft::setDesktopMemoryPercent(programMemoryPercent(settings)))
    {
        qWarning("Could not update the Windows working set limit. The application memory budget is still active.");
    }
}
} // namespace

QPixmap loadPreviewImage(const QString &path, QSize limit, QSize *sourceSize)
{
    if (path.isEmpty())
    {
        if (sourceSize)
        {
            *sourceSize = {};
        }
        return {};
    }
    try
    {
        const auto source = mosaicraft::openImageSource(path.toStdString());
        const auto size = source->metadata().size();
        if (sourceSize)
        {
            *sourceSize = {size.width, size.height};
        }
        const auto max = limit.isEmpty() ? QSize(4096, 4096) : limit;
        const auto pixels = source->readThumbnail({max.width(), max.height()});
        return QPixmap::fromImage(displayPixels(std::make_shared<const cv::Mat>(pixels)));
    }
    catch (const std::exception &)
    {
        return {};
    }
}

MainWindow::MainWindow(QSettings &settings, QWidget *parent)
    : QMainWindow(parent), ui(std::make_unique<Ui::MainWindow>()), settings(settings), libraries(settings),
      canvasScene(new QGraphicsScene(this)), compareScene(new QGraphicsScene(this)),
      network(new QNetworkAccessManager(this)),
      tasks(*this, QFileInfo(settings.fileName()).dir().filePath("desktop-task-history.sqlite3"))
{
    applyProgramMemoryLimit(settings);
    desktopTheme().restore(settings);
    ui->setupUi(this);
    desktopTheme().bindStyle(this, QStringLiteral(":/styles/MainWindow.qss"));
    ui->brandMark->setPixmap(windowIcon().pixmap(ui->brandMark->size(), ui->brandMark->devicePixelRatioF()));
    setAcceptDrops(true);
    recentFiles = settings.value("general/recentFiles").toStringList();
    setupMenu();
    setupEditor();
    setupExport();
    setupLibraryWindow();
    setupLogWindow();
    setupDocumentOptions();
    setupPreviewSession();
    setupTaskDialog();
    showDocument(-1);
    appendLog(tr("就绪"));
}

MainWindow::~MainWindow()
{
    tasks.shutdown();
    // The library widgets cancel their tasks during destruction. Their queue must still exist.
    libraryWindow->removeEventFilter(this);
    delete libraryWindow;
}

void MainWindow::setupMenu()
{
    ui->menuBar->setNativeMenuBar(false);
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() == QStringLiteral("windows"))
    {
        setupWindowsTitleBar();
    }
#endif
    connect(ui->actionNew, &QAction::triggered, this, &MainWindow::newDocument);
    connect(ui->actionOpen, &QAction::triggered, this, &MainWindow::chooseDocument);
    connect(ui->actionSave, &QAction::triggered, this, [this] { saveDocument(activeDocument, false); });
    connect(ui->actionSaveAs, &QAction::triggered, this, [this] { saveDocument(activeDocument, true); });
    connect(ui->actionProjectTools, &QAction::triggered, this, &MainWindow::managePortableProject);
    connect(ui->actionInspectTarget, &QAction::triggered, this, &MainWindow::inspectTarget);
    connect(ui->actionTaskHistory, &QAction::triggered, this, &MainWindow::showTaskHistory);
    connect(ui->actionExport, &QAction::triggered, this, [this] { switchWorkspace(Workspace::Export); });
    const auto openSettings = [this](SettingsPage page) {
        if (editSettings(this, settings, page, deviceProbe()))
        {
            applyProgramMemoryLimit(settings);
            updateRecentMenu();
            refreshPreviewMemory();
            updateEditorControls();
            updateOutputControls();
            updateSummaries();
            appendLog(tr("设置已保存"));
            updateLogWindow();
        }
    };
    connect(ui->actionGeneralSettings, &QAction::triggered, this, [openSettings] { openSettings(SettingsPage::General); });
    connect(ui->actionPerformance, &QAction::triggered, this, [openSettings]
    {
        openSettings(SettingsPage::Performance);
    });
    connect(ui->actionLanguage, &QAction::triggered, this, [openSettings] { openSettings(SettingsPage::Language); });
    ui->libraryManagementButton->setToolTip(QStringLiteral("%1 (%2)").arg(
        ui->libraryManagementButton->accessibleName(),
        ui->actionLibrarySettings->shortcut().toString(QKeySequence::NativeText)));
    addAction(ui->actionLibrarySettings);
    connect(ui->libraryManagementButton, &QToolButton::clicked, ui->actionLibrarySettings, &QAction::trigger);
    connect(ui->actionLibrarySettings, &QAction::enabledChanged, ui->libraryManagementButton, &QToolButton::setEnabled);
    connect(ui->actionLibrarySettings, &QAction::triggered, this, &MainWindow::showLibraryWindow);
    connect(ui->normalizeImagesButton, &QToolButton::clicked, this, &MainWindow::normalizeLibraryImages);
    connect(ui->actionLibrarySettings, &QAction::enabledChanged, ui->normalizeImagesButton, &QToolButton::setEnabled);
    connect(ui->actionDeveloperOptions, &QAction::triggered, this, [openSettings] { openSettings(SettingsPage::Developer); });
    connect(ui->actionAbout, &QAction::triggered, this, &MainWindow::showAbout);
    connect(ui->actionCheckUpdates, &QAction::triggered, this, &MainWindow::checkUpdates);
    connect(ui->editWorkspaceButton, &QToolButton::clicked, this, [this] { switchWorkspace(Workspace::Edit); });
    connect(ui->exportWorkspaceButton, &QToolButton::clicked, this, [this] { switchWorkspace(Workspace::Export); });
    updateRecentMenu();
}

void MainWindow::switchWorkspace(Workspace workspace)
{
    ui->workspaces->setCurrentIndex(static_cast<int>(workspace));
    const QList<QToolButton *> buttons{ui->editWorkspaceButton, ui->exportWorkspaceButton};
    buttons[static_cast<int>(workspace)]->setChecked(true);
    if (workspace == Workspace::Export)
    {
        updateSummaries();
        refreshExportPreview();
    }
}

bool MainWindow::eventFilter(QObject *object, QEvent *event)
{
    if (event->type() == QEvent::Resize || event->type() == QEvent::Move)
    {
        if (object == ui->workspaceRoot && taskDialog->parentWidget() == this)
        {
            taskDialog->setGeometry(ui->workspaceRoot->geometry());
        }
        else if (object == libraryWindow && taskDialog->parentWidget() == libraryWindow)
        {
            taskDialog->setGeometry(libraryUi->libraryContent->geometry());
        }
    }
    if (object == libraryWindow && event->type() == QEvent::WindowStateChange &&
        libraryWindow->isVisible() && !closing && job.type == Job::Library && !taskDialog->isHidden())
    {
        const bool wasMinimized = static_cast<QWindowStateChangeEvent *>(event)->oldState().testFlag(Qt::WindowMinimized);
        const bool minimized = libraryWindow->isMinimized();
        if (minimized != wasMinimized)
        {
            showTaskDialog(minimized ? this : static_cast<QWidget *>(libraryWindow));
        }
    }
    return handleCanvasEvent(object, event) || QMainWindow::eventFilter(object, event);
}

void MainWindow::dragEnterEvent(QDragEnterEvent *event)
{
    if (!busy() && ui->workspaces->currentWidget() == ui->editPage &&
        event->mimeData()->hasUrls() && event->mimeData()->urls().size() == 1 &&
        event->mimeData()->urls().front().isLocalFile())
    {
        event->acceptProposedAction();
    }
}

void MainWindow::dropEvent(QDropEvent *event)
{
    if (!busy() && event->mimeData()->hasUrls() && event->mimeData()->urls().size() == 1 &&
        openPath(event->mimeData()->urls().front().toLocalFile()))
    {
        event->acceptProposedAction();
    }
}

void MainWindow::showAbout()
{
    QMessageBox::about(this, tr("关于 Mosaicraft"),
        QStringLiteral("<p>Mosaicraft Desktop %1</p><p>%2<br>%3</p>"
                       "<p><a href=\"%4\">%5</a></p><p>%6</p>")
            .arg(QCoreApplication::applicationVersion().toHtmlEscaped(),
                 tr("作者：CialloKing、SteveYu000").toHtmlEscaped(),
                 tr("许可证：GNU GPL v3（GPL-3.0-only）").toHtmlEscaped(),
                 repositoryUrl, tr("GitHub 仓库").toHtmlEscaped(),
                 tr("Mosaicraft 对图标与品牌标识保留所有权利，独立使用须经书面许可。").toHtmlEscaped()));
}

void MainWindow::checkUpdates()
{
    ui->actionCheckUpdates->setEnabled(false);
    appendLog(tr("正在检查更新…"));
    QNetworkRequest request(QUrl("https://api.github.com/repos/CialloKing/Mosaicraft/releases/latest"));
    request.setRawHeader("Accept", "application/vnd.github+json");
    request.setHeader(QNetworkRequest::UserAgentHeader, "Mosaicraft Desktop");
    request.setTransferTimeout(10000);
    auto reply = network->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        ui->actionCheckUpdates->setEnabled(true);
        if (closing) return;
        if (reply->error() != QNetworkReply::NoError)
        {
            QMessageBox::warning(this, tr("检查更新"), tr("无法检查更新：%1").arg(reply->errorString()));
            return;
        }
        auto version = QJsonDocument::fromJson(reply->readAll()).object()["tag_name"].toString();
        if (version.startsWith('v')) version.remove(0, 1);
        const auto latest = QVersionNumber::fromString(version);
        const auto current = QVersionNumber::fromString(QCoreApplication::applicationVersion());
        if (latest.isNull())
        {
            QMessageBox::warning(this, tr("检查更新"), tr("没有收到可识别的发布版本。"));
        }
        else if (latest > current)
        {
            if (QMessageBox::question(this, tr("检查更新"), tr("Mosaicraft 已发布 %1。打开发布页？").arg(version)) == QMessageBox::Yes)
            {
                QDesktopServices::openUrl(releasePage);
            }
        }
        else
        {
            QMessageBox::information(this, tr("检查更新"), tr("没有发现更新的 Mosaicraft 发布版本。"));
        }
    });
}
