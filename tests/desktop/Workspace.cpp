#include "DesktopSmokeWindow.h"
#include "dialogs/Dialogs.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "libraries/LibraryLocation.h"
#include "ui_MainWindow.h"

#include <QApplication>
#include <QButtonGroup>
#include <QGraphicsItem>
#include <QDialogButtonBox>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLabel>
#include <QLocale>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSettings>
#include <QSlider>
#include <QSpinBox>
#include <QTimer>

#ifdef Q_OS_WIN
#include "windows/WindowsAvifHandler.h"
#include "platform/windows/WindowsProjectAssociation.h"
#endif

int DesktopSmokeWindow::workspace()
{
#ifdef Q_OS_WIN
    {
        // 私有配置单元不会注册到系统，测试不需要管理员权限。
        const auto file = QDir::toNativeSeparators(root.filePath("handlers.dat")).toStdWString();
        HKEY hive = nullptr;
        if (!require(RegLoadAppKeyW(file.c_str(), &hive, KEY_ALL_ACCESS, REG_PROCESS_APPKEY, 0) == ERROR_SUCCESS,
                     "open isolated AVIF handler registry"))
        {
            return 1;
        }
        using avifHandler::State;
        const wchar_t original[] = L"{12345678-1234-4321-ABCD-0123456789AB}";
        wchar_t value[39];
        DWORD bytes = sizeof(value);
        const bool roundTrip = avifHandler::state(hive) == State::Missing &&
            RegSetKeyValueW(hive, avifHandler::active, nullptr, REG_SZ, L"", sizeof(wchar_t)) == ERROR_SUCCESS &&
            avifHandler::state(hive) == State::Unreadable && avifHandler::setDisabled(hive, true) != ERROR_SUCCESS &&
            RegSetKeyValueW(hive, avifHandler::active, nullptr, REG_SZ, original, sizeof(original)) == ERROR_SUCCESS &&
            avifHandler::state(hive) == State::Enabled && avifHandler::setDisabled(hive, true) == ERROR_SUCCESS &&
            avifHandler::state(hive) == State::Disabled &&
            RegSetKeyValueW(hive, avifHandler::backup, nullptr, REG_SZ, L"", sizeof(wchar_t)) == ERROR_SUCCESS &&
            avifHandler::setDisabled(hive, false) != ERROR_SUCCESS &&
            RegSetKeyValueW(hive, avifHandler::backup, nullptr, REG_SZ, original, sizeof(original)) == ERROR_SUCCESS &&
            avifHandler::setDisabled(hive, false) == ERROR_SUCCESS &&
            RegGetValueW(hive, avifHandler::active, nullptr, RRF_RT_REG_SZ, nullptr, value, &bytes) == ERROR_SUCCESS &&
            wcscmp(value, original) == 0 && RegSetKeyValueW(hive, avifHandler::backup, nullptr, REG_SZ, value, bytes) == ERROR_SUCCESS &&
            avifHandler::state(hive) == State::Conflict && avifHandler::setDisabled(hive, true) != ERROR_SUCCESS &&
            avifHandler::setDisabled(hive, false) != ERROR_SUCCESS;
        RegCloseKey(hive);
        if (!require(roundTrip, "AVIF handler disable, restore and conflict protection"))
        {
            return 1;
        }
    }
    {
        QSettings classes(root.filePath("project-association.ini"), QSettings::IniFormat);
        const auto first = root.filePath(QStringLiteral("旧版 安装/MosaicraftDesktop.exe"));
        const auto second = root.filePath(QStringLiteral("新版 安装/MosaicraftDesktop.exe"));
        const auto handler = QStringLiteral(".mscproj/Default");
        const auto command = QStringLiteral("Mosaicraft.Project/shell/open/command/Default");
        const auto icon = QStringLiteral("Mosaicraft.Project/DefaultIcon/Default");
        if (!require(setProjectFileAssociation(classes, first, true) && classes.value(handler).toString() == "Mosaicraft.Project" &&
                     classes.value(command).toString() == ('"' + QDir::toNativeSeparators(first) + "\" \"%1\"") &&
                     classes.value(icon).toString().endsWith("mosaicraft-project-icon.ico\",0"),
                     "project association quotes Unicode paths and uses the project icon") ||
            !require(setProjectFileAssociation(classes, second, true) && setProjectFileAssociation(classes, first, false) &&
                     classes.value(command).toString().contains(QDir::toNativeSeparators(second)),
                     "uninstalling an older copy preserves the current project handler") ||
            !require(setProjectFileAssociation(classes, second, false) && !classes.contains(handler) && !classes.contains(command),
                     "uninstalling removes the project's registered handler"))
        {
            return 1;
        }
    }
#endif
    const auto library = root.filePath(QStringLiteral("素材图库"));
    if (!require(ui->projectTabs->count() == 0 && !ui->parameterContent->isEnabled() &&
                 !ui->generatePreviewButton->isEnabled(), "empty editor") ||
        !require(capture("00-empty", this), "empty editor capture") ||
        !require(makeFixture(0, {960, 720}).save(target) && QDir().mkpath(library), "image fixture") ||
        !require(containedFile(library, "../" + QFileInfo(target).fileName()).isEmpty(), "portable project directory boundary") ||
        !require(openPath(target), "open target") ||
        !require(ui->projectTabs->count() == 1 && ui->canvasViews->currentIndex() == 1, "editor canvas"))
    {
        return 1;
    }

    if (!require(!QApplication::testAttribute(Qt::AA_DontUseNativeDialogs), "system file dialogs enabled"))
    {
        return 1;
    }

    documents[activeDocument].libraryRoot = library;
    ui->scoreMode->setCurrentText(QStringLiteral("FP64"));
    if (!require(captureOptions()["scoreMode"] == "FP64" &&
                 buildMosaicRequest(documents[activeDocument], {}, true).config.scoreMode == mosaicraft::ScoreMode::Compatible,
                 "FP64 selection reaches saved options and preview scoring"))
    {
        return 1;
    }
    ui->scoreMode->setCurrentText(QStringLiteral("FP32"));
    const auto showsGrid = [this](const QString &grid)
    {
        const auto text = ui->gridSummary->text();
        return text.contains(QStringLiteral("960 × 720 px")) && text.contains(grid) &&
               text.contains(ui->summaryCanvas->text());
    };
    if (!require(ui->targetWidth->value() == 960 && ui->targetHeight->value() == 720 &&
                 ui->targetLock->isChecked() && ui->targetWidth->text() == "960" && showsGrid(QStringLiteral("107 × 45")),
                 "source dimensions, aspect lock and rounded-up grid"))
    {
        return 1;
    }
    ui->targetWidth->setText("480");
    if (!require(ui->targetHeight->value() == 360 && showsGrid(QStringLiteral("54 × 23")),
                 "locked target dimensions update the grid without changing the source size"))
    {
        return 1;
    }
    ui->targetHeight->setValue(720);
    if (!require(ui->targetWidth->value() == 960, "height follows original aspect"))
    {
        return 1;
    }
    ui->adaptiveWeights->setChecked(true);
    if (!require(ui->neighborWindow->isEnabled() && ui->labWeight->isEnabled() && ui->reusePenalty->isEnabled(),
                 "adaptive matching keeps base weights and repetition penalties editable"))
    {
        return 1;
    }
    ui->adaptiveWeights->setChecked(false);
    ui->matchWidth->setValue(12);
    if (!require(showsGrid(QStringLiteral("80 × 45")), "match tile size updates the grid"))
    {
        return 1;
    }
    ui->tileWidth->setValue(24);
    ui->tileHeight->setValue(32);
    const auto expectedCanvas = tr("%1 × %2 px").arg(QLocale().toString(1920), QLocale().toString(1440));
    if (!require(showsGrid(QStringLiteral("80 × 45")) && ui->summaryCanvas->text() == expectedCanvas,
                 "output tile size updates the canvas dimensions"))
    {
        return 1;
    }
    avifOptions.gridPolicy = mosaicraft::AvifGridPolicy::Material;
    avifOptions.deduplicate = false;
    avifOptions.quality = 0;
    ui->seedEdit->setText("1024");
    documents[activeDocument].file = project;
    if (!require(saveDocument(activeDocument, false), "save project"))
    {
        return 1;
    }
    QFile projectFile(project);
    if (!require(projectFile.open(QIODevice::ReadOnly), "read saved project"))
    {
        return 1;
    }
    const auto contents = projectFile.readAll();
    projectFile.close();
    const auto saved = readDesktopProject(project);
    const auto body = saved.body;
    closeDocument(activeDocument);
    if (!require(contents.startsWith("PK\x03\x04") && body["schemaVersion"].toInt() == 2 &&
                 !saved.preview && !saved.damagedPreview && openPath(project) && !busy() &&
                 !documents[activeDocument].preview && ui->seedEdit->text() == "1024",
                 "a new v2 project without a preview reopens without starting work"))
    {
        return 1;
    }
    auto previousSchema = body;
    previousSchema["schemaVersion"] = 1;
    previousSchema.remove("libraryId");
    previousSchema.remove("libraryRoot");
    previousSchema.remove("libraryManaged");
    previousSchema["library"] = library;
    auto previousOptions = previousSchema["options"].toObject();
    previousOptions["brightnessJitter"] = 0.04;
    previousSchema["options"] = previousOptions;
    const auto previousContents = QJsonDocument(previousSchema).toJson();
    if (!require(projectFile.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
                 projectFile.write(previousContents) == previousContents.size(), "legacy project binding fixture"))
    {
        return 1;
    }
    projectFile.close();
    closeDocument(activeDocument);
    if (!require(body["type"] == "mosaicraft-desktop-project", "project format") ||
        !require(ui->projectTabs->count() == 0 && !ui->parameterContent->isEnabled(), "closing the last tab") ||
        !require(avifOptions.quality == -1 && avifOptions.deduplicate, "AVIF settings reset between documents") ||
        !require(openPath(project) && ui->matchWidth->value() == 12 && ui->seedEdit->text() == "1024" &&
                 avifOptions.quality == 0 && !avifOptions.deduplicate &&
                 avifOptions.gridPolicy == mosaicraft::AvifGridPolicy::Material &&
                 showsGrid(QStringLiteral("80 × 45")), "reopen project options and restore the grid summary") ||
        !require(ui->projectTabs->count() == 1 && ui->summaryLibrary->text() == QDir::toNativeSeparators(library),
                 "legacy project restores its original library path"))
    {
        return 1;
    }
    const auto legacyProject = root.filePath("legacy.mosaicdraft");
    if (!require(QFile::copy(project, legacyProject), "unsupported suffix fixture"))
    {
        return 1;
    }
    recentFiles.prepend(legacyProject);
    updateRecentMenu();
    bool localizedWarning = false;
    QTimer::singleShot(0, this, [&]
    {
        if (auto dialog = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
        {
            const auto button = dialog->button(QMessageBox::Ok);
            localizedWarning = button && button->text() == QStringLiteral("确定");
            dialog->reject();
        }
    });
    if (!require(!recentFiles.contains(legacyProject) && !openPath(legacyProject), "only the new project suffix is accepted") ||
        !require(localizedWarning, "Chinese warning confirmation button"))
    {
        return 1;
    }
    if (!require(capture("01-editor", this), "editor capture"))
    {
        return 1;
    }

    const auto jpeg = root.filePath("source.jpg");
    const QSize jpegSize(5120, 256);
    if (!require(makeFixture(2, jpegSize).save(jpeg) && openPath(jpeg) &&
                 ui->outputFormat->currentData() == "jpg" && !ui->outputQuality->isHidden() && ui->outputPng->isHidden(),
                 "source JPEG defaults with corresponding encoding controls"))
    {
        return 1;
    }
    const auto targetItems = canvasScene->items();
    if (!require(targetItems.size() == 1 && targetItems.front()->boundingRect().size() == QSizeF(jpegSize),
                 "target canvas keeps the original pixels past 4096"))
    {
        return 1;
    }
    documents[activeDocument].dirty = false;
    closeDocument(activeDocument);
    ui->actionExport->trigger();
    const auto create = buildMosaicRequest(documents[activeDocument], root.filePath("作品.png"));
    if (!require(ui->workspaces->currentWidget() == ui->exportPage &&
                 create.config.tileW == 12 && create.config.tileH == 16 && create.config.pngCompressionLevel == 6 &&
                 create.config.outputFormat == "png" && create.config.seed.has_value() &&
                 findChild<QWidget *>("brightnessJitter") == nullptr &&
                 !ui->exportPreview->hasImage() && ui->outputQuality->isHidden(), "single image export request") ||
        !require(ui->exportProgress->isVisible() && ui->exportProgress->value() == 0 && !ui->summaryState->wordWrap(),
                 "export shows an idle progress bar and a single task line") ||
        !require(capture("02-export", this), "export capture") ||
        !require(ui->avifOptionsCard->isHidden(), "AVIF section hidden for PNG"))
    {
        return 1;
    }
    ui->outputFormat->setCurrentIndex(ui->outputFormat->findData("avif"));
    if (!require(ui->avifOptionsCard->isVisible() && ui->avifOptionsBody->isHidden(),
                 "AVIF section defaults to collapsed"))
    {
        return 1;
    }
    ui->avifOptionsToggle->click();
    if (!require(ui->avifOptionsBody->isVisible() && ui->avifQuality->value() == avifOptions.quality,
                 "AVIF section expands and matches current document options"))
    {
        return 1;
    }
    ui->avifQuality->setValue(77);
    if (!require(avifOptions.quality == 77 && capture("02-export-avif", this),
                 "AVIF controls update canonical options"))
    {
        return 1;
    }
    ui->avifQuality->setValue(0);
    ui->avifOptionsToggle->click();
    ui->outputFormat->setCurrentIndex(ui->outputFormat->findData("png"));
    if (!require(ui->avifOptionsCard->isHidden(), "AVIF section hides when leaving AVIF"))
    {
        return 1;
    }
    ui->outputMode->setCurrentIndex(ui->outputMode->findData("html"));
    const auto html = buildMosaicRequest(documents[activeDocument], root.filePath("html"));
    if (!require(ui->encodingCard->isHidden() && ui->avifOptionsCard->isHidden() &&
                 !html.config.formatExplicit && !html.config.generatePreview &&
                 ui->packHtmlZip->isVisible() && ui->zipCompressionLevel->isHidden() && !htmlZipLevel(),
                 "HTML option filtering"))
    {
        return 1;
    }
    ui->packHtmlZip->setChecked(true);
    if (!require(ui->zipCompressionLevel->isVisible() && ui->zipCompressionLevel->count() == 10 &&
                 htmlZipLevel() == 0 && suggestedOutput().endsWith(".zip") && capture("02-export-zip", this),
                 "HTML ZIP defaults to store only"))
    {
        return 1;
    }
    ui->packHtmlZip->setChecked(false);

    const QList<QAction *> settingActions{ui->actionGeneralSettings, ui->actionPerformance, ui->actionLanguage,
                                          ui->actionDeveloperOptions};
    for (int index = 0; index < settingActions.size(); ++index)
    {
        bool correctPage = false;
        QTimer::singleShot(0, this, [&]
        {
            auto dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            auto pages = dialog ? dialog->findChild<QStackedWidget *>("settingsPages") : nullptr;
            correctPage = pages && pages->currentIndex() == index;
            if (dialog)
            {
                auto *schemes = dialog->findChild<QButtonGroup *>("colorScheme");
                auto *accent = dialog->findChild<QComboBox *>("accentColor");
                correctPage = correctPage && schemes && schemes->button(3) && schemes->checkedId() == 1 && accent &&
                              accent->currentData() == "default";
                if (index == 0 && correctPage)
                {
#ifdef Q_OS_WIN
                    const auto button = dialog->findChild<QPushButton *>("avifHandlerButton");
                    correctPage = correctPage && button && !button->autoDefault();
#endif
                    correctPage = correctPage && capture("03-general", dialog);
                    const QRgb backgrounds[] =
                    {
                        0x323232, 0x535353, 0xb8b8b8, 0xf0f0f0
                    };
                    for (int id = 0; correctPage && id < 4; ++id)
                    {
                        if (auto *swatch = schemes->button(id))
                        {
                            swatch->click();
                        }
                        correctPage = schemes->checkedId() == id &&
                                      ui->workspaceBar->palette().window().color() == QColor(backgrounds[id]) &&
                                      dialog->palette().window().color() == QColor(backgrounds[id]) &&
                                      capture(QStringLiteral("03-theme-%1").arg(id), dialog);
                    }
                    accent->setCurrentIndex(1);
                    correctPage = correctPage && QApplication::palette().highlight().color() == QColor(0x00786e);
                }
                if (index == 1)
                {
                    const auto device = dialog->findChild<QComboBox *>("defaultDevice");
                    const auto backend = dialog->findChild<QComboBox *>("defaultBackend");
                    const auto useGpu = dialog->findChild<QCheckBox *>("useGpu");
                    const auto detectedGpu = dialog->findChild<QLabel *>("detectedGpuValue");
                    const auto memory = dialog->findChild<QSpinBox *>("programMemoryPercent");
                    const auto slider = dialog->findChild<QSlider *>("programMemorySlider");
                    const auto budget = dialog->findChild<QLabel *>("memoryBudgetValue");
                    correctPage = correctPage && device && backend && useGpu && detectedGpu && !device->isEditable() &&
                                  !useGpu->isChecked() && !backend->isEnabled() &&
                                  memory && slider && budget && !budget->text().isEmpty() &&
                                  memory->value() == mosaicraft::defaultEditorMemoryPercent &&
                                  slider->value() == mosaicraft::defaultEditorMemoryPercent &&
                                  memory->minimum() == 0 && slider->minimum() == 0 &&
                                  memory->maximum() == 100 && slider->maximum() == 100;
                    if (correctPage)
                    {
                        QEventLoop wait;
                        QTimer poll;
                        connect(&poll, &QTimer::timeout, &wait, [&]
                        {
                            if (device->property("probeComplete").toBool())
                            {
                                wait.quit();
                            }
                        });
                        poll.start(20);
                        QTimer::singleShot(10000, &wait, &QEventLoop::quit);
                        if (!device->property("probeComplete").toBool())
                        {
                            wait.exec();
                        }
                        useGpu->setChecked(true);
                        correctPage = device->property("probeComplete").toBool() &&
                                      device->count() >= 1 && backend->isEnabled() &&
                                      !detectedGpu->text().isEmpty() && capture("04-performance", dialog);
                        const auto initialBudget = budget->text();
                        slider->setValue(31);
                        correctPage = correctPage && memory->value() == 31 &&
                                      (initialBudget == QStringLiteral("—") || budget->text() != initialBudget);
                        memory->setValue(37);
                        useGpu->setChecked(false);
                        correctPage = correctPage && slider->value() == 37 && !device->isEnabled() && !backend->isEnabled();
                        dialog->accept();
                        return;
                    }
                }
                if (index == 3)
                {
                    const auto option = dialog->findChild<QCheckBox *>("openLogWindow");
                    const auto memory = dialog->findChild<QSpinBox *>("programMemoryPercent");
                    correctPage = correctPage && option && !option->isChecked() && memory && memory->value() == 37;
                    if (correctPage)
                    {
                        option->setChecked(true);
                        schemes->button(3)->click();
                        accent->setCurrentIndex(1);
                    }
                    dialog->accept();
                    return;
                }
                dialog->reject();
            }
        });
        settingActions[index]->trigger();
        if (index == 0 && !require(QApplication::palette().window().color() == QColor(0x535353) &&
                                   QApplication::palette().highlight().color() == QColor(0x1473e6) &&
                                   !settings.contains("appearance/scheme"), "cancel restores the default theme"))
        {
            return 1;
        }
        if (!require(correctPage, "settings menu routing and performance controls"))
        {
            return 1;
        }
    }
    settings.sync();
    const QSettings savedSettings(settings.fileName(), settings.format());
    const auto memory = mosaicraft::desktopMemorySample();
    if (!require(savedSettings.value("appearance/scheme") == "light" &&
                 savedSettings.value("appearance/accent") == "teal", "saved theme and highlight") ||
        !require(programMemoryPercent(savedSettings) == 37 &&
                 memory.programLimit == mosaicraft::desktopMemoryLimit(memory.total, 37) &&
                 mosaicraft::hostMemoryReserve(memory.total) == 0 &&
                 savedSettings.value("preferences/backend").toString() == "cpu" &&
                 savedSettings.value("preferences/device").toString().isEmpty(),
                 "performance preferences survive reloading settings") ||
        !require(logWindow->isWindow() && logWindow->isVisible() && !logWindow->isModal() && logOutput->isReadOnly() &&
                 settings.value(openLogWindowSetting).toBool(), "developer option opens a separate modeless log window"))
    {
        return 1;
    }
    if (!captureDirectory.isEmpty())
    {
        const auto menuAnchor = ui->menuBar->actionGeometry(ui->settingsMenu->menuAction()).bottomLeft();
        ui->settingsMenu->popup(ui->menuBar->mapToGlobal(menuAnchor));
        const bool captured = capture("03-settings-menu", ui->settingsMenu);
        ui->settingsMenu->hide();
        if (!require(captured, "settings menu capture"))
        {
            return 1;
        }
    }
    ui->actionLibrarySettings->trigger();
    const auto *openedLibraryWindow = libraryWindow;
    if (!require(libraryWindow->isVisible() && libraryWindow->isWindow() && !libraryWindow->isModal() &&
                 libraryWindow->parentWidget() == this && ui->workspaces->currentWidget() == ui->exportPage,
                 "settings opens a modeless library window alongside the export workspace"))
    {
        return 1;
    }
    const bool closedFromSettings = libraryWindow->close() && libraryWindow->isHidden();
    switchWorkspace(Workspace::Edit);
    ui->libraryManagementButton->click();
    if (!require(closedFromSettings && libraryWindow == openedLibraryWindow && libraryWindow->isVisible() &&
                 ui->workspaces->currentWidget() == ui->editPage && ui->editWorkspaceButton->isChecked(),
                 "left toolbar reopens the same library window"))
    {
        return 1;
    }
    const bool closedFromToolbar = libraryWindow->close() && libraryWindow->isHidden();
    switchWorkspace(Workspace::Export);
    QApplication::setActiveWindow(this);
    QKeyEvent libraryShortcut(QEvent::KeyPress, Qt::Key_L, Qt::ControlModifier);
    QApplication::sendEvent(ui->exportPage, &libraryShortcut);
    if (!require(closedFromToolbar && libraryWindow == openedLibraryWindow && libraryWindow->isVisible() &&
                 ui->workspaces->currentWidget() == ui->exportPage && capture("05-library-window", libraryWindow),
                 "Ctrl+L opens the same library window from the export workspace"))
    {
        return 1;
    }
    libraryWindow->close();
    switchWorkspace(Workspace::Edit);
    return require(capture("01-editor-light", this), "light theme editor capture") ? 0 : 1;
}
