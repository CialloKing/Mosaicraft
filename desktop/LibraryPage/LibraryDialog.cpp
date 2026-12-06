#include "LibraryDialog.h"

#include "LibraryLocation.h"
#include "compute/TemplateFeatureSizes.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QProcess>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <map>
#include <numeric>

namespace
{
QString dialogText(const char *text)
{
    return QCoreApplication::translate("LibraryDialog", text);
}

void addSizePresets(QComboBox &presets)
{
    presets.addItem(dialogText("自定义"));

    // Use the kernel's template list so the dialog follows changes to CUDA support.
    std::map<std::pair<int, int>, QList<QSize>> groups;
    for (const auto &size : mosaicraft::cuda::templateFeatureSizes)
    {
        const auto divisor = std::gcd(size.width, size.height);
        groups[{size.width / divisor, size.height / divisor}].append({size.width, size.height});
    }
    auto *model = static_cast<QStandardItemModel *>(presets.model());
    for (auto &[ratio, sizes] : groups)
    {
        presets.insertSeparator(presets.count());
        presets.addItem(QStringLiteral("%1:%2").arg(ratio.first).arg(ratio.second));
        model->item(presets.count() - 1)->setFlags(Qt::NoItemFlags);
        std::sort(sizes.begin(), sizes.end(), [](const QSize &left, const QSize &right) {
            return left.width() < right.width();
        });
        for (const auto &size : sizes)
        {
            presets.addItem(QStringLiteral("%1 × %2").arg(size.width()).arg(size.height()), size);
        }
    }
}
}

bool editLibraryEntry(QWidget *parent, LibraryEntry &entry, bool creating, bool &makeDefault, const QString &cli)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(creating ? dialogText("新建图库") : dialogText("图库设置"));
    dialog.setMinimumWidth(520);
    auto *layout = new QVBoxLayout(&dialog);
    auto *form = new QFormLayout;
    layout->addLayout(form);
    auto *name = new QLineEdit(entry.name, &dialog);
    name->setObjectName("libraryName");
    form->addRow(dialogText("图库名称"), name);
    auto *kind = new QComboBox(&dialog);
    kind->setObjectName("libraryType");
    kind->addItem(dialogText("独立图库"), false);
    kind->addItem(dialogText("托管图库"), true);
    kind->setCurrentIndex(entry.managed ? 1 : 0);
    kind->setEnabled(creating);
    form->addRow(dialogText("图库类型"), kind);
    auto *description = new QLabel(&dialog);
    description->setWordWrap(true);
    form->addRow(description);
    const auto directoryRow = [&](const QString &label, const QString &path, const char *key, bool enabled,
                                   bool chooseParent) {
        auto *fieldWidget = new QWidget(&dialog);
        auto *row = new QHBoxLayout(fieldWidget);
        row->setContentsMargins(0, 0, 0, 0);
        auto *field = new QLineEdit(QDir::toNativeSeparators(path), fieldWidget);
        field->setObjectName(QString::fromLatin1(key));
        auto *browse = new QPushButton(dialogText("浏览…"), fieldWidget);
        row->addWidget(field, 1);
        row->addWidget(browse);
        field->setReadOnly(!enabled);
        browse->setEnabled(enabled);
        form->addRow(label, fieldWidget);
        static_cast<QLabel *>(form->labelForField(fieldWidget))->setBuddy(field);
        QObject::connect(browse, &QPushButton::clicked, &dialog, [&, field, label, chooseParent] {
            const auto selected = QFileDialog::getExistingDirectory(&dialog, label, field->text());
            if (!selected.isEmpty())
            {
                const auto folder = name->text().trimmed();
                const auto subdirectory = folder.isEmpty() || folder == "." || folder == ".." ||
                    folder.contains('/') || folder.contains('\\') || folder.contains(':') ? QString("library") : folder;
                field->setText(QDir::toNativeSeparators(chooseParent ? QDir(selected).filePath(subdirectory) : selected));
            }
        });
        return field;
    };
    auto *source = directoryRow(dialogText("原始素材目录"), entry.source, "librarySource", true, false);
    auto *root = directoryRow(creating ? dialogText("新图库目录") : dialogText("图库目录"),
                              entry.root, "libraryDirectory", creating, true);
    if (creating)
    {
        root->setPlaceholderText(dialogText("输入尚不存在的目录，或浏览选择父目录"));
    }

    auto *dimensions = new QWidget(&dialog);
    auto *size = new QHBoxLayout(dimensions);
    size->setContentsMargins(0, 0, 0, 0);
    auto *presets = new QComboBox(dimensions);
    presets->setObjectName("librarySizePreset");
    presets->setAccessibleName(dialogText("CUDA 尺寸预设"));
    addSizePresets(*presets);
    presets->setCurrentIndex(qMax(0, presets->findData(entry.options.size)));
    auto *width = new QSpinBox(dimensions);
    width->setObjectName("libraryNormalizedWidth");
    width->setRange(1, 8192);
    width->setValue(entry.options.size.width());
    auto *height = new QSpinBox(dimensions);
    height->setObjectName("libraryNormalizedHeight");
    height->setRange(1, 8192);
    height->setValue(entry.options.size.height());
    width->setAccessibleName(dialogText("宽度"));
    height->setAccessibleName(dialogText("高度"));
    size->addWidget(presets);
    size->addWidget(width);
    size->addWidget(new QLabel(QStringLiteral("×"), dimensions));
    size->addWidget(height);
    size->addStretch();
    form->addRow(dialogText("归一化尺寸"), dimensions);
    static_cast<QLabel *>(form->labelForField(dimensions))->setBuddy(presets);
    QObject::connect(presets, &QComboBox::currentIndexChanged, &dialog, [presets, width, height] {
        const auto selected = presets->currentData().toSize();
        if (selected.isValid())
        {
            // Filling a preset must not be treated as a manual edit of either dimension.
            const QSignalBlocker blockWidth(width), blockHeight(height);
            width->setValue(selected.width());
            height->setValue(selected.height());
        }
    });
    const auto selectCustom = [presets] { presets->setCurrentIndex(0); };
    QObject::connect(width, &QSpinBox::valueChanged, &dialog, selectCustom);
    QObject::connect(height, &QSpinBox::valueChanged, &dialog, selectCustom);

    auto *crop = new QComboBox(&dialog);
    crop->setObjectName("libraryCropMode");
    crop->addItem(dialogText("中心裁剪"), "center");
    auto *device = new QComboBox(&dialog);
    device->setObjectName("libraryCropDevice");
    device->addItem(dialogText("自动"), "auto");
    device->addItem(QStringLiteral("CPU"), "cpu");
    const auto restoreChoice = [](QComboBox *box, const QString &value, const QString &label) {
        if (box->findData(value) < 0)
        {
            box->addItem(label, value);
        }
        box->setCurrentIndex(box->findData(value));
    };
    const auto savedCrop = entry.options.cropMode;
    const auto savedDevice = entry.options.cropDevice;
    if (savedCrop == "smart-real" || savedCrop == "smart-anime")
    {
        restoreChoice(crop, savedCrop, savedCrop == "smart-real" ? dialogText("智能裁剪 · 真人")
                                                                 : dialogText("智能裁剪 · 动漫"));
    }
    restoreChoice(device, savedDevice, savedDevice);
    form->addRow(dialogText("裁剪方式"), crop);
    form->addRow(dialogText("推理设备"), device);
    auto *recursive = new QCheckBox(dialogText("递归扫描子目录"), &dialog);
    recursive->setChecked(entry.options.recursive);
    form->addRow(recursive);

    auto *encoding = new QGroupBox(dialogText("编码设置"), &dialog);
    auto *encodingForm = new QFormLayout(encoding);
    const auto spin = [&](const QString &label, int low, int high, int value) {
        auto *control = new QSpinBox(encoding);
        control->setRange(low, high);
        control->setValue(value);
        encodingForm->addRow(label, control);
        return control;
    };
    auto *jpeg = spin(dialogText("JPEG 质量"), 1, 100, entry.options.jpegQuality);
    auto *png = spin(dialogText("PNG 压缩等级"), 0, 9, entry.options.pngLevel);
    auto *webp = spin(dialogText("WebP 质量（0 为无损）"), 0, 100, entry.options.webpQuality);
    layout->addWidget(encoding);
    auto *startupCheck = new QCheckBox(dialogText("启动时在后台检查完整性"), &dialog);
    startupCheck->setObjectName("libraryCheckOnStartup");
    startupCheck->setChecked(entry.checkOnStartup);
    layout->addWidget(startupCheck);
    auto *setDefault = new QCheckBox(dialogText("建库完成后设为默认图库"), &dialog);
    layout->addWidget(setDefault);
    setDefault->setVisible(creating);

    const auto updateRows = [&] {
        const bool managed = kind->currentData().toBool();
        description->setText(managed ? dialogText("从原始素材目录建库，之后在图库页手动同步来源。")
                                     : dialogText("建库后可从其他目录增量追加素材。"));
        form->setRowVisible(source->parentWidget(), creating || managed);
        form->setRowVisible(dimensions, creating || managed);
        form->setRowVisible(crop, (creating || managed) && crop->count() > 1);
        form->setRowVisible(device, (creating || managed) && crop->currentData() != "center");
    };
    QObject::connect(kind, &QComboBox::currentIndexChanged, &dialog, updateRows);
    QObject::connect(crop, &QComboBox::currentIndexChanged, &dialog, updateRows);
    updateRows();

    QProcess probe(&dialog);
    if (!cli.isEmpty())
    {
        QObject::connect(&probe, &QProcess::finished, &dialog, [&](int code, QProcess::ExitStatus status) {
            if (status != QProcess::NormalExit || code != 0)
            {
                return;
            }
            const auto features = QJsonDocument::fromJson(probe.readAllStandardOutput()).object()
                                      ["data"].toObject()["features"].toArray();
            if (features.contains("smart-crop-build"))
            {
                for (const auto &option : {qMakePair(QString("smart-real"), dialogText("智能裁剪 · 真人")),
                                           qMakePair(QString("smart-anime"), dialogText("智能裁剪 · 动漫"))})
                {
                    if (crop->findData(option.first) < 0)
                    {
                        crop->addItem(option.second, option.first);
                    }
                }
                for (const auto &option : {qMakePair("smart-crop-cuda", "cuda"), qMakePair("smart-crop-vulkan", "vulkan"),
                                           qMakePair("smart-crop-cuda-vulkan", "cuda+vulkan")})
                {
                    if (features.contains(QString::fromLatin1(option.first)) && device->findData(option.second) < 0)
                    {
                        device->addItem(QString::fromLatin1(option.second).toUpper(), option.second);
                    }
                }
            }
            updateRows();
        });
        probe.setStandardErrorFile(QProcess::nullDevice());
        probe.start(cli, {"devices", "--json"}, QIODevice::ReadOnly);
        QTimer::singleShot(10000, &probe, &QProcess::kill);
    }

    auto *error = new QLabel(&dialog);
    error->setTextFormat(Qt::PlainText);
    error->setWordWrap(true);
    layout->addWidget(error);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, &dialog);
    if (creating)
    {
        buttons->button(QDialogButtonBox::Save)->setText(dialogText("开始建库"));
    }
    layout->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        const auto title = name->text().trimmed();
        const auto directory = normalizedLibraryPath(root->text().trimmed());
        const auto input = normalizedLibraryPath(source->text().trimmed());
        const bool managed = kind->currentData().toBool();
        if (title.isEmpty())
        {
            error->setText(dialogText("请输入图库名称。"));
            return;
        }
        const bool newSource = managed && !input.isEmpty() && !sameLibraryPath(input, entry.source);
        if ((creating || newSource) && !QFileInfo(input).isDir())
        {
            error->setText(input.isEmpty() ? dialogText("请选择原始素材目录。")
                : dialogText("原始素材目录“%1”不存在或无法访问。").arg(QDir::toNativeSeparators(input)));
            return;
        }
        if (creating && directory.isEmpty())
        {
            error->setText(dialogText("请选择新图库的存放路径。"));
            return;
        }
        if (creating && QFileInfo::exists(directory))
        {
            error->setText(dialogText("路径“%1”已被文件或目录占用。请选择一个新路径。").arg(QDir::toNativeSeparators(directory)));
            return;
        }
        if (creating)
        {
            entry = LibraryRegistry::draft(directory, managed);
        }
        entry.name = title;
        entry.checkOnStartup = startupCheck->isChecked();
        if (creating || managed)
        {
            entry.source = input;
            entry.options.size = {width->value(), height->value()};
            entry.options.cropMode = crop->currentData().toString();
            entry.options.cropDevice = device->currentData().toString();
        }
        entry.options.recursive = recursive->isChecked();
        entry.options.jpegQuality = jpeg->value();
        entry.options.pngLevel = png->value();
        entry.options.webpQuality = webp->value();
        makeDefault = setDefault->isChecked();
        dialog.accept();
    });
    const auto accepted = dialog.exec() == QDialog::Accepted;
    probe.disconnect(&dialog);
    if (probe.state() != QProcess::NotRunning)
    {
        probe.kill();
        probe.waitForFinished(1000);
    }
    return accepted;
}
