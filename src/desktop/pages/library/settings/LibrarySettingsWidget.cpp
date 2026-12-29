#include "LibrarySettingsWidget.h"
#include "tasks/DesktopTasks.h"
#include "libraries/LibraryLocation.h"
#include "compute/cuda/TemplateFeatureSizes.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QVBoxLayout>

#include <algorithm>
#include <map>
#include <numeric>

namespace
{
void populateSizePresets(QComboBox &presets, const QString &customLabel)
{
    presets.addItem(customLabel);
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
} // namespace

LibrarySettingsWidget::LibrarySettingsWidget(QWidget *parent)
    : QWidget(parent)
{
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    auto *scroll = new QScrollArea(this);
    scroll->setObjectName(QStringLiteral("settingsScroll"));
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *content = new QWidget(scroll);
    content->setObjectName(QStringLiteral("settingsScrollContent"));
    auto *layout = new QVBoxLayout(content);
    layout->setContentsMargins(16, 16, 16, 16);
    layout->setSpacing(14);

    // Card 1: Basic Info
    auto *basicCard = new QFrame(content);
    basicCard->setProperty("cardPanel", true);
    auto *basicLayout = new QVBoxLayout(basicCard);
    basicLayout->setContentsMargins(14, 12, 14, 14);
    basicLayout->setSpacing(10);

    auto *basicHeader = new QHBoxLayout;
    auto *basicTitle = new QLabel(tr("基本信息"), basicCard);
    basicTitle->setProperty("cardHeading", true);
    m_typeBadge = new QLabel(basicCard);
    m_typeBadge->setProperty("metaTag", true);
    basicHeader->addWidget(basicTitle);
    basicHeader->addStretch(1);
    basicHeader->addWidget(m_typeBadge);
    basicLayout->addLayout(basicHeader);

    m_basicForm = new QFormLayout;
    m_basicForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    m_basicForm->setHorizontalSpacing(14);
    m_basicForm->setVerticalSpacing(8);

    const auto makeFormLabel = [](const QString &text, QWidget *parentWidget)
    {
        auto *lbl = new QLabel(text, parentWidget);
        lbl->setProperty("muted", true);
        lbl->setMinimumWidth(84);
        return lbl;
    };

    m_name = new QLineEdit(basicCard);
    m_name->setObjectName(QStringLiteral("libraryName"));
    m_basicForm->addRow(makeFormLabel(tr("图库名称"), basicCard), m_name);

    auto *rootRow = new QWidget(basicCard);
    auto *rootRowLayout = new QHBoxLayout(rootRow);
    rootRowLayout->setContentsMargins(0, 0, 0, 0);
    rootRowLayout->setSpacing(6);
    m_root = new QLineEdit(rootRow);
    m_root->setObjectName(QStringLiteral("libraryDirectory"));
    m_root->setReadOnly(true);
    m_openRoot = new QPushButton(tr("打开"), rootRow);
    m_openRoot->setAutoDefault(false);
    rootRowLayout->addWidget(m_root, 1);
    rootRowLayout->addWidget(m_openRoot);
    m_basicForm->addRow(makeFormLabel(tr("图库目录"), basicCard), rootRow);

    m_sourceRow = new QWidget(basicCard);
    auto *sourceRowLayout = new QHBoxLayout(m_sourceRow);
    sourceRowLayout->setContentsMargins(0, 0, 0, 0);
    sourceRowLayout->setSpacing(6);
    m_source = new QLineEdit(m_sourceRow);
    m_source->setObjectName(QStringLiteral("librarySource"));
    m_browseSource = new QPushButton(tr("浏览…"), m_sourceRow);
    m_browseSource->setAutoDefault(false);
    sourceRowLayout->addWidget(m_source, 1);
    sourceRowLayout->addWidget(m_browseSource);
    m_basicForm->addRow(makeFormLabel(tr("来源目录"), basicCard), m_sourceRow);
    basicLayout->addLayout(m_basicForm);
    layout->addWidget(basicCard);

    // Card 2: Normalization & Crop
    auto *normCard = new QFrame(content);
    normCard->setProperty("cardPanel", true);
    auto *normLayout = new QVBoxLayout(normCard);
    normLayout->setContentsMargins(14, 12, 14, 14);
    normLayout->setSpacing(10);

    auto *normTitle = new QLabel(tr("归一化与裁剪"), normCard);
    normTitle->setProperty("cardHeading", true);
    normLayout->addWidget(normTitle);

    m_normForm = new QFormLayout;
    m_normForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    m_normForm->setHorizontalSpacing(14);
    m_normForm->setVerticalSpacing(8);

    m_dimensionsRow = new QWidget(normCard);
    auto *dimLayout = new QHBoxLayout(m_dimensionsRow);
    dimLayout->setContentsMargins(0, 0, 0, 0);
    dimLayout->setSpacing(6);
    m_presets = new QComboBox(m_dimensionsRow);
    m_presets->setObjectName(QStringLiteral("librarySizePreset"));
    m_presets->setAccessibleName(tr("CUDA 尺寸预设"));
    populateSizePresets(*m_presets, tr("自定义"));
    m_width = new QSpinBox(m_dimensionsRow);
    m_width->setObjectName(QStringLiteral("libraryNormalizedWidth"));
    m_width->setRange(1, 8192);
    m_width->setAccessibleName(tr("宽度"));
    m_height = new QSpinBox(m_dimensionsRow);
    m_height->setObjectName(QStringLiteral("libraryNormalizedHeight"));
    m_height->setRange(1, 8192);
    m_height->setAccessibleName(tr("高度"));
    dimLayout->addWidget(m_presets);
    dimLayout->addWidget(m_width);
    dimLayout->addWidget(new QLabel(QStringLiteral("×"), m_dimensionsRow));
    dimLayout->addWidget(m_height);
    dimLayout->addStretch(1);
    m_normForm->addRow(makeFormLabel(tr("归一化尺寸"), normCard), m_dimensionsRow);

    m_crop = new QComboBox(normCard);
    m_crop->setObjectName(QStringLiteral("libraryCropMode"));
    m_crop->addItem(tr("中心裁剪"), QStringLiteral("center"));
    m_normForm->addRow(makeFormLabel(tr("裁剪方式"), normCard), m_crop);

    m_device = new QComboBox(normCard);
    m_device->setObjectName(QStringLiteral("libraryCropDevice"));
    m_device->addItem(tr("自动"), QStringLiteral("auto"));
    m_device->addItem(QStringLiteral("CPU"), QStringLiteral("cpu"));
    m_normForm->addRow(makeFormLabel(tr("推理设备"), normCard), m_device);

    auto *checksRow = new QWidget(normCard);
    auto *checksLayout = new QHBoxLayout(checksRow);
    checksLayout->setContentsMargins(0, 0, 0, 0);
    checksLayout->setSpacing(20);
    m_recursive = new QCheckBox(tr("递归扫描子目录"), checksRow);
    m_startupCheck = new QCheckBox(tr("启动时检查完整性"), checksRow);
    m_startupCheck->setObjectName(QStringLiteral("libraryCheckOnStartup"));
    checksLayout->addWidget(m_recursive);
    checksLayout->addWidget(m_startupCheck);
    checksLayout->addStretch(1);
    m_normForm->addRow(makeFormLabel(tr("扫描选项"), normCard), checksRow);

    normLayout->addLayout(m_normForm);
    layout->addWidget(normCard);

    // Card 3: Encoding
    auto *encCard = new QFrame(content);
    encCard->setProperty("cardPanel", true);
    auto *encLayout = new QVBoxLayout(encCard);
    encLayout->setContentsMargins(14, 12, 14, 14);
    encLayout->setSpacing(10);

    auto *encTitle = new QLabel(tr("编码参数"), encCard);
    encTitle->setProperty("cardHeading", true);
    encLayout->addWidget(encTitle);

    auto *encRow = new QHBoxLayout;
    encRow->setSpacing(14);
    const auto makeSpinCol = [&](const QString &label, int low, int high)
    {
        auto *col = new QVBoxLayout;
        col->setSpacing(4);
        auto *lbl = new QLabel(label, encCard);
        lbl->setProperty("muted", true);
        auto *spin = new QSpinBox(encCard);
        spin->setRange(low, high);
        col->addWidget(lbl);
        col->addWidget(spin);
        encRow->addLayout(col, 1);
        return spin;
    };
    m_jpeg = makeSpinCol(tr("JPEG 质量"), 1, 100);
    m_png = makeSpinCol(tr("PNG 压缩等级"), 0, 9);
    m_webp = makeSpinCol(tr("WebP 质量（0 为无损）"), 0, 100);
    encLayout->addLayout(encRow);
    layout->addWidget(encCard);

    m_error = new QLabel(content);
    m_error->setTextFormat(Qt::PlainText);
    m_error->setWordWrap(true);
    m_error->setProperty("tone", "danger");
    m_error->hide();
    layout->addWidget(m_error);

    // Footer actions: isolated Remove on left, Reset + Save on right
    auto *footer = new QHBoxLayout;
    footer->setSpacing(8);
    m_removeButton = new QPushButton(tr("从列表移除…"), content);
    m_removeButton->setObjectName(QStringLiteral("libraryRemoveButton"));
    m_removeButton->setProperty("danger", true);
    m_removeButton->setAutoDefault(false);
    m_resetButton = new QPushButton(tr("还原"), content);
    m_resetButton->setObjectName(QStringLiteral("librarySettingsReset"));
    m_resetButton->setProperty("pill", true);
    m_resetButton->setAutoDefault(false);
    m_saveButton = new QPushButton(tr("保存"), content);
    m_saveButton->setObjectName(QStringLiteral("librarySettingsSave"));
    m_saveButton->setProperty("primary", true);
    m_saveButton->setAutoDefault(false);
    footer->addWidget(m_removeButton);
    footer->addStretch(1);
    footer->addWidget(m_resetButton);
    footer->addWidget(m_saveButton);
    layout->addLayout(footer);
    layout->addStretch(1);

    scroll->setWidget(content);
    outer->addWidget(scroll);

    // Signals
    connect(m_openRoot, &QPushButton::clicked, this, [this] { Q_EMIT openRootRequested(m_loaded.root); });
    connect(m_browseSource, &QPushButton::clicked, this, [this]
    {
        const auto selected = QFileDialog::getExistingDirectory(this, tr("原始素材目录"), m_source->text());
        if (!selected.isEmpty())
        {
            m_source->setText(QDir::toNativeSeparators(selected));
        }
    });
    connect(m_presets, &QComboBox::currentIndexChanged, this, [this]
    {
        const auto selected = m_presets->currentData().toSize();
        if (selected.isValid())
        {
            const QSignalBlocker bw(m_width), bh(m_height);
            m_width->setValue(selected.width());
            m_height->setValue(selected.height());
        }
        if (!m_loading)
        {
            markDirty(true);
        }
    });
    const auto manualDimChanged = [this]
    {
        if (m_loading)
        {
            return;
        }
        const QSignalBlocker bp(m_presets);
        m_presets->setCurrentIndex(0);
        markDirty(true);
    };
    connect(m_width, &QSpinBox::valueChanged, this, manualDimChanged);
    connect(m_height, &QSpinBox::valueChanged, this, manualDimChanged);

    const auto onFieldEdited = [this]
    {
        if (!m_loading)
        {
            updateVisibility();
            markDirty(true);
        }
    };
    connect(m_name, &QLineEdit::textChanged, this, onFieldEdited);
    connect(m_source, &QLineEdit::textChanged, this, onFieldEdited);
    connect(m_crop, &QComboBox::currentIndexChanged, this, onFieldEdited);
    connect(m_device, &QComboBox::currentIndexChanged, this, onFieldEdited);
    connect(m_recursive, &QCheckBox::toggled, this, onFieldEdited);
    connect(m_startupCheck, &QCheckBox::toggled, this, onFieldEdited);
    connect(m_jpeg, &QSpinBox::valueChanged, this, onFieldEdited);
    connect(m_png, &QSpinBox::valueChanged, this, onFieldEdited);
    connect(m_webp, &QSpinBox::valueChanged, this, onFieldEdited);

    connect(m_resetButton, &QPushButton::clicked, this, &LibrarySettingsWidget::resetToLoaded);
    connect(m_removeButton, &QPushButton::clicked, this, [this] { Q_EMIT removeRequested(m_loaded.id); });
    connect(m_saveButton, &QPushButton::clicked, this, [this]
    {
        LibraryEntry next;
        QString error;
        if (!validateAndBuild(next, error))
        {
            m_error->setText(error);
            m_error->show();
            return;
        }
        m_error->hide();
        Q_EMIT saveRequested(next);
    });
    markDirty(false);
}

QString LibrarySettingsWidget::deviceLabel(const QString &id)
{
    if (id == QStringLiteral("cuda")) return QStringLiteral("CUDA");
    if (id == QStringLiteral("vulkan")) return QStringLiteral("Vulkan");
    if (id == QStringLiteral("cuda+vulkan")) return QStringLiteral("CUDA + Vulkan");
    if (id == QStringLiteral("cpu")) return QStringLiteral("CPU");
    if (id == QStringLiteral("auto")) return tr("自动");
    return id;
}

void LibrarySettingsWidget::restoreChoice(QComboBox *box, const QString &value, const QString &label)
{
    if (box->findData(value) < 0)
    {
        box->addItem(label, value);
    }
    box->setCurrentIndex(box->findData(value));
}

void LibrarySettingsWidget::setEntry(const LibraryEntry &entry, const QSize &fallbackSummarySize)
{
    m_loaded = entry;
    if (m_loaded.managed && m_loaded.source.isEmpty() && fallbackSummarySize.isValid())
    {
        m_loaded.options.size = fallbackSummarySize;
    }
    resetToLoaded();
}

void LibrarySettingsWidget::resetToLoaded()
{
    m_loading = true;
    m_typeBadge->setText(m_loaded.managed ? tr("托管图库") : tr("独立图库"));
    m_name->setText(m_loaded.name);
    m_root->setText(QDir::toNativeSeparators(m_loaded.root));
    m_source->setText(QDir::toNativeSeparators(m_loaded.source));
    m_width->setValue(qBound(1, m_loaded.options.size.width(), 8192));
    m_height->setValue(qBound(1, m_loaded.options.size.height(), 8192));
    m_presets->setCurrentIndex(qMax(0, m_presets->findData(m_loaded.options.size)));

    if (m_loaded.options.cropMode == QStringLiteral("smart-real") ||
        m_loaded.options.cropMode == QStringLiteral("smart-anime"))
    {
        restoreChoice(m_crop, m_loaded.options.cropMode,
            m_loaded.options.cropMode == QStringLiteral("smart-real") ? tr("智能裁剪 · 真人") : tr("智能裁剪 · 动漫"));
    }
    else
    {
        m_crop->setCurrentIndex(qMax(0, m_crop->findData(QStringLiteral("center"))));
    }
    restoreChoice(m_device, m_loaded.options.cropDevice, deviceLabel(m_loaded.options.cropDevice));
    m_recursive->setChecked(m_loaded.options.recursive);
    m_startupCheck->setChecked(m_loaded.checkOnStartup);
    m_jpeg->setValue(m_loaded.options.jpegQuality);
    m_png->setValue(m_loaded.options.pngLevel);
    m_webp->setValue(m_loaded.options.webpQuality);
    m_error->hide();
    m_loading = false;

    updateVisibility();
    markDirty(false);
}

void LibrarySettingsWidget::applyCapabilities(const DesktopCapabilities &capabilities)
{
    const QSignalBlocker bc(m_crop), bd(m_device);
    if (capabilities.smartCropBuild)
    {
        for (const auto &option : {qMakePair(QStringLiteral("smart-real"), tr("智能裁剪 · 真人")),
                                   qMakePair(QStringLiteral("smart-anime"), tr("智能裁剪 · 动漫"))})
        {
            if (m_crop->findData(option.first) < 0)
            {
                m_crop->addItem(option.second, option.first);
            }
        }
        const auto addDevice = [&](const QString &id, bool available)
        {
            if (available && m_device->findData(id) < 0)
            {
                m_device->addItem(deviceLabel(id), id);
            }
        };
        addDevice(QStringLiteral("cuda"), capabilities.smartCropCuda);
        addDevice(QStringLiteral("vulkan"), capabilities.smartCropVulkan);
        addDevice(QStringLiteral("cuda+vulkan"), capabilities.smartCropCudaVulkan);
        if (const int idx = m_device->findData(QStringLiteral("cuda+vulkan")); idx >= 0)
        {
            m_device->setItemData(idx, tr("需要 NVIDIA CUDA 和独立的 AMD 或 Intel Vulkan 设备，至少 8 张图片和 4 个应用线程。"),
                                  Qt::ToolTipRole);
        }
    }
    updateVisibility();
}

void LibrarySettingsWidget::setBusy(bool busy)
{
    m_busy = busy;
    m_removeButton->setEnabled(!m_busy && !m_loaded.id.isEmpty());
    m_resetButton->setEnabled(!m_busy && m_dirty);
    m_saveButton->setEnabled(!m_busy && m_dirty);
    m_openRoot->setEnabled(!m_busy && QFileInfo(m_loaded.root).isDir());
}

void LibrarySettingsWidget::markDirty(bool dirty)
{
    m_dirty = dirty;
    m_resetButton->setEnabled(!m_busy && m_dirty);
    m_saveButton->setEnabled(!m_busy && m_dirty);
    if (!dirty)
    {
        m_error->hide();
    }
}

void LibrarySettingsWidget::updateVisibility()
{
    m_basicForm->setRowVisible(m_sourceRow, m_loaded.managed);
    m_normForm->setRowVisible(m_dimensionsRow, m_loaded.managed);
    m_normForm->setRowVisible(m_crop, m_crop->count() > 1);
    m_normForm->setRowVisible(m_device, m_crop->currentData().toString() != QStringLiteral("center"));
    m_openRoot->setEnabled(!m_busy && QFileInfo(m_loaded.root).isDir());
}

bool LibrarySettingsWidget::validateAndBuild(LibraryEntry &out, QString &error) const
{
    const auto title = m_name->text().trimmed();
    if (title.isEmpty())
    {
        error = tr("请输入图库名称。");
        return false;
    }
    const auto input = normalizedLibraryPath(m_source->text().trimmed());
    const bool newSource = m_loaded.managed && !input.isEmpty() && !sameLibraryPath(input, m_loaded.source);
    if (newSource && !QFileInfo(input).isDir())
    {
        error = tr("原始素材目录“%1”不存在或无法访问。").arg(QDir::toNativeSeparators(input));
        return false;
    }
    out = m_loaded;
    out.name = title;
    out.checkOnStartup = m_startupCheck->isChecked();
    if (out.managed)
    {
        out.source = input;
        out.options.size = {m_width->value(), m_height->value()};
    }
    out.options.cropMode = m_crop->currentData().toString();
    out.options.cropDevice = m_device->currentData().toString();
    out.options.recursive = m_recursive->isChecked();
    out.options.jpegQuality = m_jpeg->value();
    out.options.pngLevel = m_png->value();
    out.options.webpQuality = m_webp->value();
    return true;
}
