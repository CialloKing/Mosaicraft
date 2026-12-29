#include "Dialogs.h"
#include "app/DesktopTheme.h"
#include "tasks/DesktopTasks.h"
#include "core/runtime/DesktopPreviewMemory.h"
#include "core/runtime/TaskResources.h"
#include "ui_SettingsDialog.h"

#include <QButtonGroup>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QLayout>
#include <QLocale>
#include <QPushButton>
#include <QSettings>
#include <QTimer>
#include <QToolButton>

#ifdef Q_OS_WIN
#include "platform/windows/WindowsAvifSettings.h"
#endif

namespace
{
constexpr auto programMemoryPercentKey = "preferences/programMemoryPercent";
constexpr auto previewMemoryPercentKey = "preferences/previewMemoryPercent";
constexpr auto legacyPreviewMemoryPercentKey = "preferences/previewMemoryPercentLegacy";

void connectButtons(QDialog &dialog, QDialogButtonBox *buttons)
{
    auto *save = buttons->button(QDialogButtonBox::Save);
    save->setText(QCoreApplication::translate("DesktopDialogs", "保存"));
    auto *cancel = buttons->button(QDialogButtonBox::Cancel);
    cancel->setText(QCoreApplication::translate("DesktopDialogs", "取消"));
    styleDialogButtons(buttons, save);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
}

void setupAppearance(Ui::SettingsDialog &form)
{
    auto &theme = desktopTheme();
    auto *schemes = new QButtonGroup(form.appearanceGroup);
    schemes->setObjectName(QStringLiteral("colorScheme"));
    for (const auto &scheme : DesktopTheme::schemes)
    {
        auto *swatch = new QToolButton(form.appearanceGroup);
        const auto name = QCoreApplication::translate("SettingsDialog", scheme.label);
        swatch->setAccessibleName(name);
        swatch->setToolTip(name);
        swatch->setCheckable(true);
        swatch->setFocusPolicy(Qt::StrongFocus);
        QPixmap sample(32, 32);
        sample.fill(scheme.window);
        swatch->setIcon(QIcon(sample));
        swatch->setIconSize(sample.size());
        schemes->addButton(swatch, schemes->buttons().size());
        swatch->setChecked(&scheme == &theme.scheme());
        form.schemeSwatches->addWidget(swatch);
    }
    form.colorSchemeLabel->setBuddy(schemes->checkedButton());

    auto *accent = form.accentColor;
    for (const auto &color : DesktopTheme::accents)
    {
        QPixmap sample(12, 12);
        sample.fill(color.fill);
        accent->addItem(QIcon(sample), QCoreApplication::translate("SettingsDialog", color.label), color.key);
    }
    accent->setCurrentIndex(accent->findData(theme.accent().key));
    const auto preview = [schemes, accent]
    {
        desktopTheme().apply(schemes->checkedId(), accent->currentIndex());
    };
    QObject::connect(schemes, &QButtonGroup::idToggled, accent, [preview](int, bool checked)
    {
        if (checked)
        {
            preview();
        }
    });
    QObject::connect(accent, &QComboBox::currentIndexChanged, accent, preview);
}

void chooseData(QComboBox *control, const QStringList &values, const QString &value)
{
    for (int index = 0; index < values.size(); ++index)
    {
        control->setItemData(index, values[index]);
    }
    control->setCurrentIndex(qMax(0, values.indexOf(value)));
}

void selectData(QComboBox *control, const QString &value)
{
    control->setCurrentIndex(qMax(0, control->findData(value)));
}

bool availableGpu(const mosaicraft::compute::Device &device)
{
    return device.available && device.backend != mosaicraft::BackendPolicy::Cpu && !device.id.empty();
}

void populateGpuDevices(QComboBox *control, const std::vector<mosaicraft::compute::Device> &devices, const QString &backend, const QString &selection)
{
    control->clear();
    control->addItem(QCoreApplication::translate("SettingsDialog", "自动"), QString{});
    for (const auto &device : devices)
    {
        const auto kind = QString::fromStdString(mosaicraft::backendName(device.backend));
        const auto id = QString::fromStdString(device.id);
        if (!availableGpu(device) || (backend != "auto" && kind != backend))
        {
            continue;
        }
        const auto name = QString::fromStdString(device.name);
        control->addItem(name.isEmpty() ? id : QStringLiteral("%1 (%2)").arg(name, id), id);
    }
    selectData(control, selection);
}

void showDetectedGpus(QLabel *label, const std::vector<mosaicraft::compute::Device> &devices)
{
    QStringList names;
    for (const auto &device : devices)
    {
        if (availableGpu(device))
        {
            names.append(QString::fromStdString(device.name.empty() ? device.id : device.name));
        }
    }
    names.removeDuplicates();
    label->setToolTip(names.join(QLatin1Char('\n')));
    if (names.isEmpty())
    {
        label->setText(QCoreApplication::translate("SettingsDialog", "未检测到可用的 GPU"));
    }
    else if (names.size() == 1)
    {
        label->setText(names.front());
    }
    else
    {
        label->setText(QCoreApplication::translate("SettingsDialog", "%1 等 %2 个设备").arg(names.front()).arg(names.size()));
    }
}

QString memoryAmount(uint64_t bytes)
{
    return QStringLiteral("%1 MiB").arg(QLocale().toString(qulonglong(bytes / (1024 * 1024))));
}

}

void styleDialogButtons(QDialogButtonBox *buttons, QPushButton *primary)
{
    if (!buttons)
    {
        return;
    }
    if (auto *row = buttons->layout())
    {
        row->setSpacing(12);
    }
    for (QAbstractButton *button : buttons->buttons())
    {
        if (auto *push = qobject_cast<QPushButton *>(button))
        {
            push->setAutoDefault(false);
            push->setDefault(false);
        }
    }
    if (primary)
    {
        primary->setProperty("primary", true);
        primary->setDefault(true);
        primary->setAutoDefault(true);
    }
}

bool editSettings(QWidget *parent, QSettings &settings, SettingsPage page, const DeviceProbe &probe)
{
    QDialog dialog(parent);
    Ui::SettingsDialog form;
    form.setupUi(&dialog);
    desktopTheme().bindStyle(&dialog, QStringLiteral(":/styles/SettingsDialog.qss"));
    setupAppearance(form);
#ifdef Q_OS_WIN
    form.generalLayout->insertWidget(form.generalLayout->indexOf(form.fileExportGroup) + 1, new WindowsAvifSettings(form.generalPage));
#endif
    form.defaultOutputFolder->setText(settings.value("general/outputFolder").toString());
    form.recentLimit->setValue(settings.value("general/recentLimit", 10).toInt());
    auto backend = settings.value("preferences/backend", "auto").toString();
    auto preferredGpu = settings.value("preferences/device").toString();
    if (preferredGpu == "cpu" && backend == "auto")
    {
        backend = "cpu";
    }
    if (preferredGpu == "auto" || preferredGpu == "cpu")
    {
        preferredGpu.clear();
    }
    form.useGpu->setChecked(backend != "cpu");
    chooseData(form.defaultBackend, {"auto", "cuda", "vulkan", "metal"}, backend);
    const bool cudaSessions = mosaicraft::smartCropCudaSessionsAvailable();
    form.cropSessions->setEnabled(cudaSessions);
    form.cropSessions->setValue(settings.value("preferences/cropSessions", 0).toInt());
    form.cropRetune->setChecked(settings.value("preferences/cropRetune", false).toBool() && !form.cropSessions->value());
    form.cropRetune->setEnabled(cudaSessions && !form.cropSessions->value());
    QObject::connect(form.cropSessions, &QSpinBox::valueChanged, &dialog, [&, cudaSessions](int value)
    {
        form.cropRetune->setEnabled(cudaSessions && !value);
        if (value)
        {
            form.cropRetune->setChecked(false);
        }
    });
    form.monitorLibrary->setChecked(settings.value("preferences/monitorLibrary", false).toBool());
    form.benchmarkAppend->setChecked(settings.value("preferences/benchmarkAppend", false).toBool());
    form.defaultThreads->setValue(settings.value("preferences/threads", 0).toInt());
    form.programMemoryPercent->setValue(programMemoryPercent(settings));
    form.confirmOverwrite->setChecked(settings.value("preferences/confirmOverwrite", true).toBool());
    chooseData(form.interfaceLanguage, {"system", "zh_CN", "en"}, settings.value("language/locale", "zh_CN").toString());
    form.openLogWindow->setChecked(settings.value(openLogWindowSetting).toBool());

    QObject::connect(form.settingsNavigation, &QListWidget::currentRowChanged, form.settingsPages, &QStackedWidget::setCurrentIndex);
    form.settingsNavigation->setCurrentRow(static_cast<int>(page));
    connectButtons(dialog, form.settingsButtons);
    QObject::connect(form.browseDefaultOutput, &QPushButton::clicked, &dialog, [&] {
        const auto folder = QFileDialog::getExistingDirectory(&dialog, QCoreApplication::translate("SettingsDialog", "默认导出目录"),
                                                              form.defaultOutputFolder->text());
        if (!folder.isEmpty())
        {
            form.defaultOutputFolder->setText(folder);
        }
    });

    uint64_t totalMemory = 0;
    const auto updateBudget = [&]
    {
        const int percent = form.programMemoryPercent->value();
        form.memoryBudgetValue->setText(totalMemory && percent > 0
            ? memoryAmount(mosaicraft::desktopMemoryLimit(totalMemory, percent)) : QStringLiteral("—"));
    };
    const auto refreshMemory = [&]
    {
        const auto memory = mosaicraft::systemMemorySample();
        totalMemory = memory.total;
        const auto resident = mosaicraft::processResidentBytes();
        form.totalMemoryValue->setText(totalMemory ? memoryAmount(totalMemory) : QStringLiteral("—"));
        form.availableMemoryValue->setText(totalMemory ? memoryAmount(memory.available) : QStringLiteral("—"));
        form.programMemoryValue->setText(resident ? memoryAmount(resident) : QStringLiteral("—"));
        updateBudget();
    };
    form.programMemorySlider->setRange(form.programMemoryPercent->minimum(), form.programMemoryPercent->maximum());
    form.programMemorySlider->setValue(form.programMemoryPercent->value());
    QObject::connect(form.programMemorySlider, &QSlider::valueChanged, form.programMemoryPercent, &QSpinBox::setValue);
    QObject::connect(form.programMemoryPercent, &QSpinBox::valueChanged, form.programMemorySlider, &QSlider::setValue);
    QObject::connect(form.programMemoryPercent, &QSpinBox::valueChanged, &dialog, updateBudget);
    QTimer memoryTimer;
    memoryTimer.setInterval(1000);
    QObject::connect(&memoryTimer, &QTimer::timeout, &dialog, refreshMemory);

    DesktopCapabilities capabilities;
    bool probed = false;
    const auto refreshGpu = [&]
    {
        const bool enabled = form.useGpu->isChecked();
        form.defaultBackend->setEnabled(enabled);
        populateGpuDevices(form.defaultDevice, capabilities.devices, form.defaultBackend->currentData().toString(), preferredGpu);
        form.defaultDevice->setEnabled(enabled && form.defaultDevice->count() > 1);
    };
    QObject::connect(form.useGpu, &QCheckBox::toggled, &dialog, refreshGpu);
    QObject::connect(form.defaultBackend, &QComboBox::currentIndexChanged, &dialog, refreshGpu);
    QObject::connect(form.defaultDevice, &QComboBox::activated, &dialog,
                     [&] { preferredGpu = form.defaultDevice->currentData().toString(); });
    refreshGpu();
    bool probing = false;
    const auto updatePerformancePage = [&](int pageIndex)
    {
        if (pageIndex != static_cast<int>(SettingsPage::Performance))
        {
            memoryTimer.stop();
            return;
        }
        refreshMemory();
        memoryTimer.start();
        if (probing)
        {
            return;
        }
        probing = true;
        probe(dialog, [&](const DesktopCapabilities &result)
        {
            capabilities = result;
            probed = true;
            form.defaultDevice->setProperty("probeComplete", true);
            showDetectedGpus(form.detectedGpuValue, capabilities.devices);
            refreshGpu();
        });
    };
    QObject::connect(form.settingsNavigation, &QListWidget::currentRowChanged, &dialog, updatePerformancePage);
    updatePerformancePage(static_cast<int>(page));
    if (dialog.exec() != QDialog::Accepted)
    {
        // 预览只改变界面，取消、Esc 和关闭窗口都恢复原来的配色。
        desktopTheme().restore(settings);
        return false;
    }
    desktopTheme().save(settings);

    // The checkbox uses the same saved CPU backend as previous versions.
    backend = form.useGpu->isChecked() ? form.defaultBackend->currentData().toString() : QStringLiteral("cpu");
    auto device = form.useGpu->isChecked() ? form.defaultDevice->currentData().toString() : QString{};
    if (!probed && form.useGpu->isChecked() && (backend == "auto" || preferredGpu.startsWith(backend + ':')))
    {
        device = preferredGpu;
    }
    settings.remove("general/cli");
    settings.setValue("general/outputFolder", form.defaultOutputFolder->text().trimmed());
    settings.setValue("general/recentLimit", form.recentLimit->value());
    settings.setValue("preferences/backend", backend);
    settings.setValue("preferences/device", device);
    settings.setValue("preferences/cropSessions", form.cropSessions->value());
    settings.setValue("preferences/cropRetune", form.cropRetune->isChecked());
    settings.setValue("preferences/monitorLibrary", form.monitorLibrary->isChecked());
    settings.setValue("preferences/benchmarkAppend", form.benchmarkAppend->isChecked());
    settings.setValue("preferences/threads", form.defaultThreads->value());
    settings.setValue(programMemoryPercentKey, form.programMemoryPercent->value());
    settings.remove(previewMemoryPercentKey);
    settings.remove(legacyPreviewMemoryPercentKey);
    settings.setValue("preferences/confirmOverwrite", form.confirmOverwrite->isChecked());
    settings.setValue("language/locale", form.interfaceLanguage->currentData().toString());
    settings.setValue(openLogWindowSetting, form.openLogWindow->isChecked());
    return true;
}

int programMemoryPercent(const QSettings &settings)
{
    bool valid = false;
    const bool migrating = !settings.contains(programMemoryPercentKey);
    const int percent = settings.value(migrating ? previewMemoryPercentKey : programMemoryPercentKey).toInt(&valid);
    if (migrating && percent == 65 && settings.value(legacyPreviewMemoryPercentKey, true).toBool())
    {
        // 旧版打开设置后也会保存默认值，无法与手动输入的 65% 区分。
        return mosaicraft::defaultEditorMemoryPercent;
    }
    return valid && percent >= 1 && percent <= 100 ? percent : mosaicraft::defaultEditorMemoryPercent;
}

LibraryBuildOptions libraryBuildOptions(const QSettings &settings)
{
    return {{qBound(1, settings.value("library/width", 180).toInt(), 8192),
             qBound(1, settings.value("library/height", 320).toInt(), 8192)},
            settings.value("library/recursive", true).toBool(),
            qBound(1, settings.value("library/jpegQuality", 100).toInt(), 100),
            qBound(0, settings.value("library/pngLevel", 9).toInt(), 9),
            qBound(0, settings.value("library/webpQuality", 0).toInt(), 100),
            settings.value("library/cropMode", "center").toString(),
            settings.value("library/cropDevice", "auto").toString()};
}
