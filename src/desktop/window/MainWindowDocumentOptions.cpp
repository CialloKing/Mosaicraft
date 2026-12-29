#include "window/MainWindow.h"
#include "core/api/ApiJson.h"
#include "core/api/ApiRequestParser.h"
#include "pages/edit/DimensionEdit.h"
#include "canvas/PreviewImage.h"
#include "ui_MainWindow.h"

#include <QAbstractButton>
#include <QByteArray>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStringLiteral>

#include <algorithm>
#include <utility>

void MainWindow::setupDocumentOptions()
{
    defaultOptions = captureOptions();
    for (auto field : fields)
    {
        if (const auto dimension = qobject_cast<DimensionEdit *>(field))
        {
            connect(dimension, &DimensionEdit::valueChanged, this, &MainWindow::formChanged);
        }
        else if (const auto edit = qobject_cast<QLineEdit *>(field))
        {
            connect(edit, &QLineEdit::textChanged, this, &MainWindow::formChanged);
        }
        else if (const auto spin = qobject_cast<QSpinBox *>(field))
        {
            connect(spin, &QSpinBox::valueChanged, this, &MainWindow::formChanged);
        }
        else if (const auto decimal = qobject_cast<QDoubleSpinBox *>(field))
        {
            connect(decimal, &QDoubleSpinBox::valueChanged, this, &MainWindow::formChanged);
        }
        else if (const auto combo = qobject_cast<QComboBox *>(field))
        {
            connect(combo, &QComboBox::currentIndexChanged, this, &MainWindow::formChanged);
        }
        else if (const auto button = qobject_cast<QAbstractButton *>(field))
        {
            connect(button, &QAbstractButton::toggled, this, &MainWindow::formChanged);
        }
    }
}

QJsonObject MainWindow::captureOptions() const
{
    QJsonObject options;
    auto avif = nlohmann::json::object();
    mosaicraft::writeAvifOptions(avif, avifOptions);
    if (!avif.empty())
    {
        options["avif"] = QJsonDocument::fromJson(QByteArray::fromStdString(avif.dump())).object();
    }
    for (auto field : fields)
    {
        const auto key = field->objectName();
        if (const auto dimension = qobject_cast<DimensionEdit *>(field)) options[key] = dimension->value();
        else if (const auto edit = qobject_cast<QLineEdit *>(field)) options[key] = edit->text();
        else if (const auto spin = qobject_cast<QSpinBox *>(field)) options[key] = spin->value();
        else if (const auto decimal = qobject_cast<QDoubleSpinBox *>(field)) options[key] = decimal->value();
        else if (const auto combo = qobject_cast<QComboBox *>(field)) options[key] = combo->currentData().toString();
        else if (const auto button = qobject_cast<QAbstractButton *>(field)) options[key] = button->isChecked();
    }
    // 不把随格式变化的默认值保存为手动设置，否则切换格式或恢复文档后会固定旧质量。
    if (!outputQualityExplicit)
    {
        options.remove("outputQuality");
    }
    return options;
}

void MainWindow::applyOptions(const QJsonObject &options)
{
    outputQualityExplicit = options.contains("outputQuality");
    // AVIF options are stored canonically in avifOptions and synchronized with the inline collapsible controls.
    avifOptions = {};
    const auto avif = options.value("avif").toObject();
    if (!avif.isEmpty())
    {
        mosaicraft::AvifEncodingOptions restored;
        mosaicraft::RequestError error;
        const auto values = nlohmann::json::parse(QJsonDocument(avif).toJson(QJsonDocument::Compact).constData());
        if (mosaicraft::readAvifOptions(values, restored, error))
        {
            avifOptions = restored;
        }
    }
    syncAvifControls();
    for (auto field : fields)
    {
        const QSignalBlocker blocked(field);
        const auto key = field->objectName();
        const auto value = options.value(key);
        const auto fallback = defaultOptions.value(key);
        if (const auto dimension = qobject_cast<DimensionEdit *>(field)) dimension->setValue(value.toInt(fallback.toInt()));
        else if (const auto edit = qobject_cast<QLineEdit *>(field)) edit->setText(value.toString(fallback.toString()));
        else if (const auto spin = qobject_cast<QSpinBox *>(field)) spin->setValue(value.toInt(fallback.toInt()));
        else if (const auto decimal = qobject_cast<QDoubleSpinBox *>(field)) decimal->setValue(value.toDouble(fallback.toDouble()));
        else if (const auto combo = qobject_cast<QComboBox *>(field))
        {
            auto choice = value.toString(fallback.toString());
            // Keep saved projects on FP64 instead of falling back to the first item.
            if (combo == ui->scoreMode && choice == QStringLiteral("compatible"))
            {
                choice = QStringLiteral("FP64");
            }
            const int index = combo->findData(choice);
            combo->setCurrentIndex(qMax(0, index));
        }
        else if (const auto button = qobject_cast<QAbstractButton *>(field)) button->setChecked(value.toBool(fallback.toBool()));
    }
    updateEditorAspectRatios();
}

void MainWindow::formChanged()
{
    if (activeDocument < 0)
    {
        return;
    }
    auto &document = documents[activeDocument];
    if (sender() == ui->outputQuality)
    {
        outputQualityExplicit = true;
    }
    const auto savedBlend = document.options.value("targetBlend");
    document.options = captureOptions();
    if (!document.manifest.isEmpty() && sender() != ui->targetBlend && savedBlend.isDouble())
    {
        document.options.insert("targetBlend", savedBlend);
    }
    document.dirty = true;
    document.previewOptionsCurrent = matchesSnapshotOptions(document);
    if (!previewCurrent() && document.selectedTile >= 0)
    {
        document.selectedTile = -1;
        ui->candidateList->clear();
        refreshCanvas(true);
    }
    updateTab();
    updateEditorControls();
    updateOutputControls();
    updateSummaries();
}
