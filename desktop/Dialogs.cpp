#include "Dialogs.h"
#include "DesktopTasks.h"
#include "ui_SettingsDialog.h"

#include <QCoreApplication>
#include <QFileDialog>
#include <QSettings>

namespace
{
constexpr auto previewMemoryPercentKey = "preferences/previewMemoryPercent";

void connectButtons(QDialog &dialog, QDialogButtonBox *buttons)
{
    buttons->button(QDialogButtonBox::Save)->setText(QCoreApplication::translate("DesktopDialogs", "保存"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QCoreApplication::translate("DesktopDialogs", "取消"));
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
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

void populateGpuDevices(QComboBox *control, const std::vector<mosaicraft::compute::Device> &devices, const QString &backend, const QString &selection)
{
    control->clear();
    control->addItem(QCoreApplication::translate("SettingsDialog", "自动"), QString{});
    for (const auto &device : devices)
    {
        const auto kind = QString::fromStdString(mosaicraft::backendName(device.backend));
        const auto id = QString::fromStdString(device.id);
        if (!device.available || kind == "cpu" || id.isEmpty() || (backend != "auto" && kind != backend))
        {
            continue;
        }
        const auto name = QString::fromStdString(device.name);
        control->addItem(name.isEmpty() ? id : QStringLiteral("%1 (%2)").arg(name, id), id);
    }
    selectData(control, selection);
    control->setEnabled(control->count() > 1);
}


}

bool editSettings(QWidget *parent, QSettings &settings, SettingsPage page, const DeviceProbe &probe)
{
    QDialog dialog(parent);
    Ui::SettingsDialog form;
    form.setupUi(&dialog);
    form.defaultOutputFolder->setText(settings.value("general/outputFolder").toString());
    form.recentLimit->setValue(settings.value("general/recentLimit", 10).toInt());
    auto backend = settings.value("preferences/backend", "auto").toString();
    auto preferredGpu = settings.value("preferences/device").toString();
    if (preferredGpu == "cpu" && backend == "auto") backend = "cpu";
    if (preferredGpu == "auto" || preferredGpu == "cpu") preferredGpu.clear();
    chooseData(form.defaultBackend, {"auto", "cpu", "cuda", "vulkan", "metal"}, backend);
    form.defaultThreads->setValue(settings.value("preferences/threads", 0).toInt());
    form.previewMemoryPercent->setValue(previewMemoryPercent(settings));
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

    DesktopCapabilities capabilities;
    bool probed = false;
    const auto refreshGpu = [&]
    {
        populateGpuDevices(form.defaultDevice, capabilities.devices, form.defaultBackend->currentData().toString(), preferredGpu);
    };
    QObject::connect(form.defaultBackend, &QComboBox::currentIndexChanged, &dialog, refreshGpu);
    QObject::connect(form.defaultDevice, &QComboBox::activated, &dialog,
                     [&] { preferredGpu = form.defaultDevice->currentData().toString(); });
    refreshGpu();
    bool probing = false;
    const auto startProbe = [&](int pageIndex)
    {
        if (probing || pageIndex != static_cast<int>(SettingsPage::Preferences))
        {
            return;
        }
        probing = true;
        probe(dialog, [&](const DesktopCapabilities &result)
        {
            capabilities = result;
            probed = true;
            form.defaultDevice->setProperty("probeComplete", true);
            refreshGpu();
        });
    };
    QObject::connect(form.settingsNavigation, &QListWidget::currentRowChanged, &dialog, startProbe);
    startProbe(static_cast<int>(page));
    if (dialog.exec() != QDialog::Accepted)
    {
        return false;
    }

    backend = form.defaultBackend->currentData().toString();
    auto device = form.defaultDevice->currentData().toString();
    if (!probed && (backend == "auto" || preferredGpu.startsWith(backend + ':')))
    {
        device = preferredGpu;
    }
    settings.remove("general/cli");
    settings.setValue("general/outputFolder", form.defaultOutputFolder->text().trimmed());
    settings.setValue("general/recentLimit", form.recentLimit->value());
    settings.setValue("preferences/backend", backend);
    settings.setValue("preferences/device", device);
    settings.setValue("preferences/threads", form.defaultThreads->value());
    settings.setValue(previewMemoryPercentKey, form.previewMemoryPercent->value());
    settings.setValue("preferences/confirmOverwrite", form.confirmOverwrite->isChecked());
    settings.setValue("language/locale", form.interfaceLanguage->currentData().toString());
    settings.setValue(openLogWindowSetting, form.openLogWindow->isChecked());
    return true;
}

int previewMemoryPercent(const QSettings &settings)
{
    bool valid = false;
    const int percent = settings.value(previewMemoryPercentKey).toInt(&valid);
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
