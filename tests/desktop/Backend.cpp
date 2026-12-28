#include "DesktopSmokeWindow.h"
#include "dialogs/Dialogs.h"
#include "libraries/LibraryLocation.h"
#include "ui_MainWindow.h"

#include <QApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSettings>
#include <QTemporaryDir>
#include <QTimer>

int DesktopSmokeWindow::checkBackend(const QString &backend)
{
    const auto testSmartCrop = [&](const QString &cropDevice, const QString &cropMode, bool managedCrop)
    {
        settings.setValue("preferences/backend", "cpu");
        settings.setValue("preferences/threads", 2);
        const auto name = cropDevice + "-" + cropMode;
        const auto library = root.filePath(name + "-library");
        const auto source = root.filePath(name + "-source");
        const bool dual = cropDevice == "cuda+vulkan";
        const int inferenceCount = dual ? 12 : 1;
        if (!require(QDir().mkpath(source), "smart crop fixture directory"))
        {
            return false;
        }
        for (int i = 0; i < inferenceCount; ++i)
        {
            if (!require(makeFixture(i, {320, 240}).save(QDir(source).filePath(QString("%1.png").arg(i))),
                         "smart crop material fixture"))
            {
                return false;
            }
        }
        // A matching size and format is indexed without running inference.
        if (!dual && !require(makeFixture(9, {180, 320}).save(QDir(source).filePath("matching.png")),
                              "already normalized smart crop fixture"))
        {
            return false;
        }
        QTimer configureDialog;
        connect(&configureDialog, &QTimer::timeout, this, [&]
        {
            auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            auto *crop = dialog ? dialog->findChild<QComboBox *>("libraryCropMode") : nullptr;
            auto *device = dialog ? dialog->findChild<QComboBox *>("libraryCropDevice") : nullptr;
            if (!crop || !device || crop->findData(cropMode) < 0 || device->findData(cropDevice) < 0)
            {
                return;
            }
            configureDialog.stop();
            auto *type = dialog->findChild<QComboBox *>("libraryType");
            type->setCurrentIndex(type->findData(managedCrop));
            dialog->findChild<QLineEdit *>("libraryName")->setText(name);
            dialog->findChild<QLineEdit *>("librarySource")->setText(source);
            dialog->findChild<QLineEdit *>("libraryDirectory")->setText(library);
            crop->setCurrentIndex(crop->findData(cropMode));
            device->setCurrentIndex(device->findData(cropDevice));
            dialog->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Save)->click();
        });
        QTimer dialogTimeout;
        dialogTimeout.setSingleShot(true);
        connect(&dialogTimeout, &QTimer::timeout, this, []
        {
            if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                dialog && dialog->findChild<QComboBox *>("libraryCropDevice"))
            {
                dialog->reject();
            }
        });
        configureDialog.start(25);
        dialogTimeout.start(10000);
        if (dual)
        {
            settings.setValue("preferences/threads", 4);
        }
        // Extraction stays on CPU so a successful build checks the selected inference policy independently.
        const auto logStart = logOutput->toPlainText().size();
        const bool built = waitForWork([&] { createLibrary(); });
        settings.setValue("preferences/threads", 2);
        const auto *entry = libraries.findRoot(library);
        const auto database = libraryDatabaseAt(library, managedCrop);
        const auto health = mosaicraft::DatabaseService().health({database.toStdString(), true});
        const auto &report = health.health;
        const auto inference = QRegularExpression("CPU (\\d+).*CUDA (\\d+).*Vulkan (\\d+)")
            .match(logOutput->toPlainText(), logStart);
        const int cpu = inference.captured(1).toInt();
        const int cuda = inference.captured(2).toInt();
        const int vulkan = inference.captured(3).toInt();
        if (!require(built && entry && entry->managed == managedCrop && entry->options.cropMode == cropMode &&
                     entry->options.cropDevice == cropDevice &&
                     health.status.ok && report.total == (dual ? inferenceCount : inferenceCount + 1) &&
                     report.missingFiles == 0 && report.unreadableFiles == 0 &&
                     report.invalidFeatures == 0 && report.corruptImages == 0 && inference.hasMatch() &&
                     (cpu > 0) == (cropDevice == "cpu") && (cuda > 0) == (dual || cropDevice == "cuda") &&
                     (vulkan > 0) == (dual || cropDevice == "vulkan") && cpu + cuda + vulkan == inferenceCount,
                     "new Qt library stores features and uses the selected smart crop devices"))
        {
            qWarning().noquote() << logOutput->toPlainText();
            return false;
        }
        qInfo().noquote() << "Qt smart crop library passed" << name << "with" << report.total
                          << "records and inference counts" << inference.captured(0);
        return true;
    };
    if (backend == "cpu")
    {
        // Keep the package check focused on the Qt dialog and both models.
        return testSmartCrop("cpu", "smart-real", false) && testSmartCrop("cpu", "smart-anime", true) ? 0 : 1;
    }
    if (!prepareLibrary())
    {
        return 1;
    }
    if (!require(backend == "cuda" || backend == "vulkan" || backend == "auto", "requested smoke backend"))
    {
        return 1;
    }
    QStringList cropDevices;
    if (backend == "cuda" && qEnvironmentVariableIntValue("MOSAICRAFT_DESKTOP_SMOKE_CUDA_CROP") == 1)
    {
        cropDevices << "cuda";
    }
    if (backend == "vulkan" && qEnvironmentVariableIntValue("MOSAICRAFT_DESKTOP_SMOKE_VULKAN_CROP") == 1)
    {
        cropDevices << "vulkan";
    }
    if (backend == "cuda" && qEnvironmentVariableIntValue("MOSAICRAFT_DESKTOP_SMOKE_DUAL_CROP") == 1)
    {
        if (mosaicraft::smartCropVulkanCapabilities().cudaVulkan)
        {
            cropDevices << "cuda+vulkan";
        }
        else
        {
            qInfo("Skipped mixed smart crop smoke: no separate CUDA and AMD/Intel Vulkan adapters");
        }
    }
    for (const auto &cropDevice : cropDevices)
    {
        if (!testSmartCrop(cropDevice, "smart-real", cropDevice != "cuda"))
        {
            return 1;
        }
    }
    settings.setValue("preferences/backend", backend);
    QTemporaryDir snapshot(root.filePath("backend-preview-XXXXXX"));
    auto request = buildMosaicRequest(documents[activeDocument], root.filePath("backend.png"), true);
    request.dbPath = activeLibrary().toStdString();
    request.config.outW = 32;
    request.config.outH = 32;
    request.config.tileW = 16;
    request.config.tileH = 16;
    request.config.seed = 9;
    const auto runsOn = [&backend](const std::string &actual)
    {
        if (backend == "cuda")
        {
            return actual == "template_cuda" || actual == "compatible_cuda";
        }
        return actual == (backend == "auto" ? "cpu" : "vulkan");
    };
    std::optional<mosaicraft::EditorPreviewResult> result;
    bool finished = false;
    const bool completed = snapshot.isValid() && waitUntil([&]
    {
        submitTask([request = std::move(request), path = std::filesystem::u8path(snapshot.path().toStdString())]
                   (auto &session, auto &runtime) mutable
        {
            return session.preview({std::move(request), std::move(path)}, runtime);
        }, [&](quint64, DesktopTaskResult reply)
        {
            if (auto *preview = std::get_if<mosaicraft::EditorPreviewResult>(&reply))
            {
                result = std::move(*preview);
            }
            finished = true;
        });
    }, [&] { return finished; });
    if (result)
    {
        qInfo() << "Preview feature and score backend:" << result->status.runtime.featureBackend
                << result->status.runtime.scoreBackend << result->status.message;
    }
    const bool hasDiskSpans = result && std::any_of(result->tiles.begin(), result->tiles.end(), [](const auto &span)
    {
        return span.bytes && !span.compressed;
    });
    return require(completed && result && result->status.ok && result->overview && result->reference &&
                   runsOn(result->status.runtime.featureBackend) && runsOn(result->status.runtime.scoreBackend) &&
                   result->raster && result->tiles.size() > 1 &&
                   QFileInfo(QDir(snapshot.path()).filePath("materials.bin")).isFile() == hasDiskSpans,
                   "packaged preview backend") ? 0 : 1;
}
