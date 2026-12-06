#include "Dialogs.h"
#include "ui_SettingsDialog.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSettings>
#include <QTimer>

namespace
{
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

void populateGpuDevices(QComboBox *control, const QJsonArray &devices, const QString &backend, const QString &selection)
{
    control->clear();
    control->addItem(QCoreApplication::translate("SettingsDialog", "自动"), QString{});
    for (const auto &entry : devices)
    {
        const auto device = entry.toObject();
        const auto kind = device["backend"].toString();
        const auto id = device["id"].toString();
        if (!device["available"].toBool() || kind == "cpu" || id.isEmpty() || (backend != "auto" && kind != backend))
            continue;
        const auto name = device["name"].toString();
        control->addItem(name.isEmpty() ? id : QStringLiteral("%1 (%2)").arg(name, id), id);
    }
    selectData(control, selection);
    control->setEnabled(control->count() > 1);
}


}

bool editSettings(QWidget *parent, QSettings &settings, SettingsPage page, const QString &cli)
{
    QDialog dialog(parent);
    Ui::SettingsDialog form;
    form.setupUi(&dialog);
    const auto configuredCli = settings.value("general/cli").toString().trimmed();
    form.cliExecutable->setText(configuredCli);
    form.defaultOutputFolder->setText(settings.value("general/outputFolder").toString());
    form.recentLimit->setValue(settings.value("general/recentLimit", 10).toInt());
    auto backend = settings.value("preferences/backend", "auto").toString();
    auto preferredGpu = settings.value("preferences/device").toString();
    if (preferredGpu == "cpu" && backend == "auto") backend = "cpu";
    if (preferredGpu == "auto" || preferredGpu == "cpu") preferredGpu.clear();
    chooseData(form.defaultBackend, {"auto", "cpu", "cuda", "vulkan", "metal"}, backend);
    form.defaultThreads->setValue(settings.value("preferences/threads", 0).toInt());
    form.confirmOverwrite->setChecked(settings.value("preferences/confirmOverwrite", true).toBool());
    chooseData(form.interfaceLanguage, {"system", "zh_CN", "en"}, settings.value("language/locale", "zh_CN").toString());
    form.openLogWindow->setChecked(settings.value(openLogWindowSetting).toBool());

    QObject::connect(form.settingsNavigation, &QListWidget::currentRowChanged, form.settingsPages, &QStackedWidget::setCurrentIndex);
    form.settingsNavigation->setCurrentRow(static_cast<int>(page));
    connectButtons(dialog, form.settingsButtons);
    QObject::connect(form.browseExecutable, &QPushButton::clicked, &dialog, [&] {
        const auto filename = QFileDialog::getOpenFileName(&dialog, QCoreApplication::translate("SettingsDialog", "选择本地 Mosaicraft CLI"),
                                                          form.cliExecutable->text());
        if (!filename.isEmpty())
        {
            form.cliExecutable->setText(filename);
        }
    });
    QObject::connect(form.browseDefaultOutput, &QPushButton::clicked, &dialog, [&] {
        const auto folder = QFileDialog::getExistingDirectory(&dialog, QCoreApplication::translate("SettingsDialog", "默认导出目录"),
                                                              form.defaultOutputFolder->text());
        if (!folder.isEmpty())
        {
            form.defaultOutputFolder->setText(folder);
        }
    });

    QJsonObject capabilities;
    const auto useConfiguredCli = [&] { return form.cliExecutable->text().trimmed() == configuredCli; };
    const auto refreshGpu = [&] {
        const auto devices = useConfiguredCli() ? capabilities["devices"].toArray() : QJsonArray{};
        populateGpuDevices(form.defaultDevice, devices, form.defaultBackend->currentData().toString(), preferredGpu);
    };
    QObject::connect(form.defaultBackend, &QComboBox::currentIndexChanged, &dialog, refreshGpu);
    QObject::connect(form.defaultDevice, &QComboBox::activated, &dialog, [&] { preferredGpu = form.defaultDevice->currentData().toString(); });
    QObject::connect(form.cliExecutable, &QLineEdit::textChanged, &dialog, refreshGpu);
    refreshGpu();

    QProcess probe(&dialog);
    if (!cli.isEmpty())
    {
        QObject::connect(&probe, &QProcess::finished, &dialog, [&](int code, QProcess::ExitStatus status) {
            if (status != QProcess::NormalExit || code != 0) return;
            const auto result = QJsonDocument::fromJson(probe.readAllStandardOutput()).object();
            if (!result["ok"].toBool()) return;
            capabilities = result["data"].toObject();
            refreshGpu();
        });
        probe.setStandardErrorFile(QProcess::nullDevice());
        probe.start(cli, {"devices", "--json"}, QIODevice::ReadOnly);
        QTimer::singleShot(10000, &probe, &QProcess::kill);
    }

    const auto accepted = dialog.exec() == QDialog::Accepted;
    probe.disconnect(&dialog);
    if (probe.state() != QProcess::NotRunning)
    {
        probe.kill();
        probe.waitForFinished(1000);
    }
    if (!accepted) return false;

    backend = form.defaultBackend->currentData().toString();
    auto device = form.defaultDevice->currentData().toString();
    if (useConfiguredCli() && capabilities.isEmpty() && (backend == "auto" || preferredGpu.startsWith(backend + ':')))
        device = preferredGpu;
    settings.setValue("general/cli", form.cliExecutable->text().trimmed());
    settings.setValue("general/outputFolder", form.defaultOutputFolder->text().trimmed());
    settings.setValue("general/recentLimit", form.recentLimit->value());
    settings.setValue("preferences/backend", backend);
    settings.setValue("preferences/device", device);
    settings.setValue("preferences/threads", form.defaultThreads->value());
    settings.setValue("preferences/confirmOverwrite", form.confirmOverwrite->isChecked());
    settings.setValue("language/locale", form.interfaceLanguage->currentData().toString());
    settings.setValue(openLogWindowSetting, form.openLogWindow->isChecked());
    return true;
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
