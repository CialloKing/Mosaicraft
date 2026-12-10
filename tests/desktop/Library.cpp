#include "DesktopSmokeWindow.h"
#include "Dialogs.h"
#include "LibraryLocation.h"
#include "LibraryPage/LibraryDialog.h"
#include "ui_MainWindow.h"
#include "ui_LibraryWindow.h"

#include <QApplication>
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QGraphicsView>
#include <QInputDialog>
#include <QJsonDocument>
#include <QLockFile>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSettings>
#include <QSpinBox>
#include <QStatusBar>
#include <QTimer>

#ifdef Q_OS_WIN
#include "WindowsPortableSettings.h"
#endif

int DesktopSmokeWindow::library()
{
    {
        const auto registryPath = root.filePath("libraries.json");
        QFile invalid(registryPath);
        const auto readError = [&](const QByteArray &contents)
        {
            if (!invalid.open(QIODevice::WriteOnly))
            {
                return QString{};
            }
            invalid.write(contents);
            invalid.close();
            QSettings registrySettings(root.filePath("registry.ini"), QSettings::IniFormat);
            return LibraryRegistry(registrySettings).error();
        };
        const auto malformed = readError("{");
        const auto unsupported = readError(R"({"version":99,"libraries":[]})");
        if (!require(malformed.contains("JSON") && malformed.contains("libraries.json") &&
                     unsupported.contains("99") && unsupported.contains("libraries.json") &&
                     malformed != unsupported && invalid.remove(), "library list distinguishes malformed JSON from an unsupported version"))
        {
            return 1;
        }
    }
    if (!prepareLibrary())
    {
        return 1;
    }
    const auto &source = managed.source;
    const auto &built = managed.root;
    const auto firstLibrary = activeLibrary();
    {
        auto edited = managed;
        bool makeDefault = false, presetWorks = false;
        QTimer::singleShot(0, this, [&]
        {
            if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget()))
            {
                auto *presets = dialog->findChild<QComboBox *>("librarySizePreset");
                auto *width = dialog->findChild<QSpinBox *>("libraryNormalizedWidth");
                auto *height = dialog->findChild<QSpinBox *>("libraryNormalizedHeight");
                auto *buttons = dialog->findChild<QDialogButtonBox *>();
                if (!presets || !width || !height || !buttons)
                {
                    dialog->reject();
                    return;
                }
                const bool restored = presets->currentData().toSize() == edited.options.size;
                const QSize landscape(512, 384);
                presets->setCurrentIndex(presets->findData(landscape));
                const bool filled = presets->currentData().toSize() == landscape &&
                                    QSize(width->value(), height->value()) == landscape;
                width->setValue(513);
                width->setValue(512);
                const bool staysCustom = presets->currentIndex() == 0 && height->value() == 384;
                presets->setCurrentIndex(presets->findData(QSize(256, 256)));
                height->setValue(257);
                presetWorks = restored && filled && staysCustom && presets->currentIndex() == 0;
                buttons->button(QDialogButtonBox::Save)->click();
            }
        });
        if (!require(editLibraryEntry(this, edited, false, makeDefault, deviceProbe()) && presetWorks &&
                     edited.options.size == QSize(256, 257), "size presets fill both dimensions and manual edits select Custom"))
        {
            return 1;
        }
    }
    const auto migrationFolder = root.filePath("legacy-config");
    {
        QSettings previous(QDir(migrationFolder).filePath("settings.ini"), QSettings::IniFormat);
        previous.setValue("library/source", source);
        previous.setValue("library/directory", built);
        previous.setValue("library/width", 256);
        LibraryRegistry migrated(previous);
        const auto *entry = migrated.find(migrated.defaultId());
        if (!require(entry && entry->managed && entry->options.size.width() == 256 &&
                     sameLibraryPath(entry->root, built) && migrated.findRoot(built + "/.") == entry &&
                     previous.value("library/width").toInt() == 256, "legacy configuration migrates once and keeps the old values"))
        {
            return 1;
        }
        const auto migratedId = entry->id;
        LibraryRegistry reopened(previous);
        if (!require(reopened.defaultId() == migratedId && reopened.entries().size() == 1, "migration retains a stable library ID"))
        {
            return 1;
        }
#ifdef Q_OS_WIN
        const QDir portable(root.filePath("portable desktop"));
        if (!require(root.mkdir("portable desktop") && windowsPortableSettingsFile(portable).isEmpty(),
                     "an unmarked Windows desktop uses the user settings"))
        {
            return 1;
        }
        QFile marker(portable.filePath("mosaicraft-portable.flag"));
        if (!require(marker.open(QIODevice::WriteOnly), "portable package marker"))
        {
            return 1;
        }
        marker.close();
        const auto localFile = windowsPortableSettingsFile(portable);
        previous.setValue("language/locale", "en");
        previous.sync();
        QString error;
        if (!require(localFile == portable.filePath("mosaicraft.ini") &&
                     migrateWindowsPortableSettings(previous.fileName(), localFile, error), "copy Windows user settings"))
        {
            qWarning().noquote() << error;
            return 1;
        }
        QSettings local(localFile, QSettings::IniFormat);
        const LibraryRegistry localLibraries(local);
        if (!require(local.value("language/locale").toString() == "en" && localLibraries.defaultId() == migratedId &&
                     localLibraries.entries().size() == reopened.entries().size(), "copy settings and library bindings"))
        {
            return 1;
        }
        local.setValue("language/locale", "zh_CN");
        local.sync();
        if (!require(migrateWindowsPortableSettings(previous.fileName(), localFile, error) &&
                     QSettings(localFile, QSettings::IniFormat).value("language/locale").toString() == "zh_CN" &&
                     previous.value("language/locale").toString() == "en", "portable settings remain independent after migration"))
        {
            return 1;
        }
        const auto freshFile = portable.filePath("fresh.ini");
        if (!require(migrateWindowsPortableSettings(root.filePath("missing/user.ini"), freshFile, error) &&
                     QFileInfo(freshFile).isFile(), "portable settings initialize without a Windows user profile"))
        {
            return 1;
        }
#endif
    }
    {
        MainWindow startup(settings);
        if (!require(waitUntil([&] { startup.start(target); }, [&] { return startup.activeDocument == 0; }) &&
                     !startup.jobTask && startup.isVisible() && !startup.busy() &&
                     startup.documents[0].libraryId == managed.id && activeLibrary() == firstLibrary &&
                     startup.libraries.error().isEmpty(), "startup loads the saved binding without maintenance"))
        {
            return 1;
        }
    }
    settings.setValue(openLogWindowSetting, true);
    updateLogWindow();
    if (!require(logOutput->toPlainText().contains(tr("图库已建成。")) &&
                 capture("11-developer-log", logWindow), "library process diagnostics appear in the log window"))
    {
        return 1;
    }
    logWindow->close();
    if (!require(logWindow->isHidden() && isVisible() && !settings.value(openLogWindowSetting).toBool(),
                 "closing the log clears its setting and keeps the main window open"))
    {
        return 1;
    }
    const auto independent = LibraryRegistry::draft(root.filePath("independent"), false);
    auto independentBuild = independent;
    independentBuild.source = source;
    const auto independentDb = QDir(independent.root).filePath("mosaicraft.db");
    if (!require(waitForWork([&]
    {
                     runLibraryTask("build-library", libraryBuildRequest(independentBuild),
                                    tr("正在建库…"), independentBuild, true);
                 }) && QFileInfo(independentDb).isFile() && libraries.defaultId() == independent.id &&
                 documentLibrary(documents[activeDocument]) == firstLibrary,
                 "changing the default leaves the open project's binding intact"))
    {
        return 1;
    }
    auto invalid = LibraryRegistry::draft(root.filePath("invalid"), false);
    const auto invalidDb = QDir(invalid.root).filePath("mosaicraft.db");
    QFile incompatible(invalidDb);
    if (!require(QDir().mkpath(invalid.root) && incompatible.open(QIODevice::WriteOnly) &&
                 incompatible.write("broken database") == 15, "incompatible library fixture"))
    {
        return 1;
    }
    incompatible.close();
    if (!require(waitForWork([&]
    {
                     runLibraryTask("library-import", libraryReadRequest(invalidDb), tr("正在读取图库…"), invalid);
                 }) && !libraries.find(invalid.id) &&
                 libraryUi->libraryFeedback->text().contains("library_incompatible") &&
                 libraryUi->libraryFeedback->text().contains(QDir::toNativeSeparators(invalidDb)),
                 "an incompatible database is rejected with its diagnostic code and path"))
    {
        return 1;
    }
    const auto blockedLock = invalidDb + ".library.lock";
    if (!require(QFile::remove(blockedLock) && QDir().mkdir(blockedLock) &&
                 waitForWork([&]
                 {
                     runLibraryTask("library-import", libraryReadRequest(invalidDb), tr("正在读取图库…"), invalid);
                 }) && !libraries.find(invalid.id) &&
                 libraryUi->libraryFeedback->text().contains(tr("图库锁文件的位置存在同名目录。请检查下方路径并处理命名冲突。")) &&
                 libraryUi->libraryFeedback->text().contains("library_lock_path_conflict") &&
                 libraryUi->libraryFeedback->text().contains(QFileInfo(blockedLock).fileName()),
                 "import reports a lock path conflict separately from an incompatible database"))
    {
        return 1;
    }
    refreshLibraryPage(independent.id);
    const auto appendInput = root.filePath("append-input");
    auto append = independent;
    append.source = appendInput;
    if (!require(QDir().mkpath(appendInput) && makeFixture(7, {180, 320}).save(QDir(appendInput).filePath("new.png")) &&
                 waitForWork([&]
                 {
                     runLibraryTask("append-library", libraryBuildRequest(append, true), tr("正在追加素材…"), append);
                 }) && librarySummaries.value(independent.id)["total"].toInt() == 3,
                 "append inherits dimensions and updates the card count"))
    {
        return 1;
    }
    showLibraryWindow();
    libraryUi->libraryStitchButton->click();
    auto *stitch = libraryWindow->findChild<QDialog *>("libraryStitchDialog");
    if (!require(stitch != nullptr, "the library stitch action opens its preview"))
    {
        return 1;
    }
    auto *stitchAspect = stitch->findChild<QComboBox *>("libraryStitchAspect");
    auto *stitchColumns = stitch->findChild<QSpinBox *>("libraryStitchColumns");
    auto *stitchExport = stitch->findChild<QPushButton *>("libraryStitchExport");
    auto *stitchView = stitch->findChild<QGraphicsView *>("libraryStitchPreview");
    stitchAspect->setCurrentIndex(stitchAspect->findData("columns"));
    stitchColumns->setValue(2);
    if (!require(waitUntil([] {}, [&] { return stitchExport->isEnabled(); }) &&
                 stitchView->sceneRect().size() == QSizeF(360, 640), "the preview uses the selected integer grid"))
    {
        return 1;
    }
    stitch->findChild<QCheckBox *>("libraryStitchThumbnail")->setChecked(true);
    const auto stitchPath = root.filePath("library-stitch.png");
    const auto thumbPath = root.filePath("library-stitch_preview.jpg");
    // 真实窗口平台也使用可由测试填写文件名的 Qt 对话框。
    const auto nativeDialogsDisabled = QApplication::testAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    const bool stitched = waitUntil([&]
    {
        QTimer::singleShot(0, this, [&]
        {
            if (auto *dialog = qobject_cast<QFileDialog *>(QApplication::activeModalWidget()))
            {
                dialog->selectFile(stitchPath);
                QMetaObject::invokeMethod(dialog, "accept");
            }
        });
        stitchExport->click();
    }, [&] { return stitchExport->isEnabled() && QFileInfo::exists(stitchPath); });
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs, nativeDialogsDisabled);
    if (!require(stitched &&
                 QImage(stitchPath).size() == QSize(360, 640) &&
                 QImage(stitchPath).pixelColor(270, 480) == QColor(64, 64, 64) &&
                 QFileInfo::exists(thumbPath), "Qt exports the preview layout, its blank slot and the thumbnail"))
    {
        return 1;
    }
    stitch->reject();
    bool checkProgress = false;
    const auto progressConnection = connect(taskProgress, &QProgressBar::valueChanged, this, [&](int value)
    {
        checkProgress |= taskDialog->parentWidget() == libraryWindow && taskDialog->isVisible() &&
                         taskProgress->maximum() == 100 && value > 0 &&
                         taskCounts->text().contains("3 / 3 张");
    });
    const bool checked = waitForWork([&]
    {
        QTimer::singleShot(0, this, []
        {
            if (auto *mode = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            {
                mode->defaultButton()->click();
            }
        });
        checkSelectedLibrary();
    });
    disconnect(progressConnection);
    if (!require(checked && checkProgress && libraries.find(independent.id)->check["ok"].toBool(),
                 "library check shows completed image counts in its own window"))
    {
        return 1;
    }
    auto canceled = independentBuild;
    canceled.root = root.filePath("canceled-build");
    bool progressReturnedToMain = false;
    if (!require(waitForWork([&]
    {
                     runLibraryTask("build-library", libraryBuildRequest(canceled), tr("正在建库…"), canceled);
                     libraryWindow->close();
                     progressReturnedToMain = taskDialog->parentWidget() == this && taskCancel->isVisible();
                     taskCancel->click();
                 }) && !QFileInfo::exists(canceled.root) && libraries.find(independent.id) &&
                 progressReturnedToMain && libraryUi->libraryFeedback->text() == tr("任务已取消。"),
                 "closing the library window keeps the active task cancelable from the main window"))
    {
        return 1;
    }
    showLibraryWindow();
    const auto asset = QFileInfo(independentDb).dir().filePath("000000.png");
    const bool removedAsset = QFile::remove(asset);
    const bool checkedMissingAsset = removedAsset && waitForWork([&]
    {
        QTimer::singleShot(0, this, []
        {
            if (auto *mode = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            {
                mode->defaultButton()->click();
            }
        });
        checkSelectedLibrary();
    });
    const auto *checkedLibrary = libraries.find(independent.id);
    const bool missingAssetReported = checkedLibrary && !checkedLibrary->check["ok"].toBool() &&
        checkedLibrary->check["health"].toObject()["missingFiles"].toInt() == 1;
    bool reportOpened = false;
    if (checkedMissingAsset && missingAssetReported)
    {
        QTimer::singleShot(0, this, []
        {
            if (auto *dialog = qobject_cast<QInputDialog *>(QApplication::activeModalWidget()))
            {
                dialog->accept();
            }
        });
        reportOpened = waitForWork([&] { showLibraryReport(); });
    }
    if (!require(removedAsset && checkedMissingAsset && missingAssetReported && reportOpened &&
                 libraryUi->libraryViews->currentWidget() == libraryUi->libraryReportPage,
                 "a failed integrity check retains counts and the report opens"))
    {
        qWarning() << "missing asset check diagnostics" << removedAsset << checkedMissingAsset << missingAssetReported
                   << (checkedLibrary ? checkedLibrary->check : QJsonObject{}) << reportOpened
                   << libraryUi->libraryViews->currentWidget()->objectName();
        return 1;
    }
    qint64 covered = 0;
    for (int row = 0; row < libraryUi->reportCoverage->rowCount(); ++row)
    {
        for (int column = 0; column < libraryUi->reportCoverage->columnCount(); ++column)
        {
            covered += libraryUi->reportCoverage->item(row, column)->data(Qt::UserRole).toLongLong();
        }
    }
    if (!require(covered == 3 && capture("12-library-report", libraryWindow), "coverage matrix counts every library record"))
    {
        return 1;
    }
    libraryUi->reportBackButton->click();
    if (!require(libraryUi->libraryViews->currentWidget() == libraryUi->libraryOverview,
                 "the report back button returns to the library list"))
    {
        return 1;
    }
    refreshLibraryPage(managed.id);
    const auto badImage = QDir(source).filePath("bad.png");
    QFile damaged(badImage);
    if (!require(damaged.open(QIODevice::WriteOnly) && damaged.write("damaged") == 7, "corrupt input fixture"))
    {
        return 1;
    }
    damaged.close();
    if (!require(waitForWork([&] { syncLibrary(); }) && activeLibrary() == firstLibrary && QFileInfo(firstLibrary).isFile() &&
                 QFile::remove(badImage), "failed managed sync keeps the active generation"))
    {
        return 1;
    }
    refreshLibraryPage(independent.id);
    const auto removeSelected = [&]
    {
        QTimer::singleShot(0, this, []
        {
            if (auto *message = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            {
                message->button(QMessageBox::Yes)->click();
            }
        });
        libraryUi->libraryRemoveButton->click();
    };
    {
        const auto lockPath = QFileInfo(settings.fileName()).dir().filePath("libraries.json.lock");
        QLockFile lock(lockPath);
        if (!require(lock.tryLock(), "library registry lock fixture"))
        {
            return 1;
        }
        removeSelected();
        if (!require(libraries.find(independent.id) && libraryUi->libraryFeedback->text().contains(independent.name) &&
                     libraryUi->libraryFeedback->text().contains("libraries.json.lock") &&
                     libraryUi->libraryFeedback->text().contains(QString::number(QApplication::applicationPid())),
                     "removal blocked by a lock reports the affected library, lock path and holder PID"))
        {
            return 1;
        }
    }
    removeSelected();
    LibraryRegistry reopened(settings);
    if (!require(!libraries.find(independent.id) && !reopened.find(independent.id) && reopened.error().isEmpty() &&
                 libraries.defaultId().isEmpty() && reopened.defaultId().isEmpty() && QFileInfo(independentDb).isFile() &&
                 libraries.store(managed, true), "unregistering removes only the default registration"))
    {
        return 1;
    }
    const auto imported = LibraryRegistry::draft(independent.root, false);
    if (!require(waitForWork([&]
    {
                     runLibraryTask("library-import", libraryReadRequest(independentDb), tr("正在读取图库…"), imported);
                 }) && libraries.findRoot(independent.root + "/.") == libraries.find(imported.id) &&
                 librarySummaries.value(imported.id)["total"].toInt() == 3,
                 "import registers the existing standalone library and normalizes its path"))
    {
        return 1;
    }
    {
        QSettings launchSettings(root.filePath("startup-check/settings.ini"), QSettings::IniFormat);
        LibraryRegistry entries(launchSettings);
        auto optedIn = imported;
        optedIn.checkOnStartup = true;
        if (!require(entries.store(optedIn) && entries.store(managed, true), "startup check preferences fixture"))
        {
            return 1;
        }

        bool backgroundChecked = false;
        MainWindow startup(launchSettings);
        connect(startup.backgroundProgressBar, &QProgressBar::valueChanged, &startup, [&](int value)
        {
            backgroundChecked |= startup.statusBar()->isVisible() && !startup.busy() &&
                                 startup.taskDialog->isHidden() && startup.backgroundProgressBar->maximum() == 100 &&
                                 value > 0 && startup.backgroundProgressLabel->text().contains("张/秒");
        });
        startup.start({});
        if (!require(startup.isVisible() && !startup.busy() && !startup.startupTask &&
                     startup.ui->workspaces->currentWidget() == startup.ui->editPage &&
                     waitUntil([] {}, [&] { return !startup.libraries.find(imported.id)->check.isEmpty(); }) &&
                     backgroundChecked && !startup.statusBar()->isVisible() && !startup.busy() && startup.taskDialog->isHidden() &&
                     startup.libraries.find(managed.id)->check.isEmpty() &&
                     startup.libraries.find(imported.id)->check["health"].toObject()["missingFiles"].toInt() == 1,
                     "startup shows the editor first and checks only the opted-in library in the background"))
        {
            return 1;
        }
        startup.refreshLibraryPage(imported.id);
        bool restored = false;
        QTimer::singleShot(0, &startup, [&]
        {
            if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget()))
            {
                auto *option = dialog->findChild<QCheckBox *>("libraryCheckOnStartup");
                auto *buttons = dialog->findChild<QDialogButtonBox *>();
                restored = option && option->isChecked() && buttons;
                if (restored)
                {
                    option->setChecked(false);
                    buttons->button(QDialogButtonBox::Save)->click();
                }
                else
                {
                    dialog->reject();
                }
            }
        });
        startup.editLibrary();
        const LibraryRegistry reopened(launchSettings);
        if (!require(restored && !reopened.find(imported.id)->checkOnStartup &&
                     reopened.find(imported.id)->check["health"].isObject(),
                     "turning off startup checks keeps the previous result and persists the preference"))
        {
            return 1;
        }
    }
    libraryWindow->close();
    if (!require(documentLibrary(documents[activeDocument]) == activeLibrary(), "project resolves its bound library"))
    {
        return 1;
    }
    return 0;
}
