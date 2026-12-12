#include "LibraryMaterialsWidget.h"
#include "LibraryIcons.h"
#include "MainWindow.h"
#include "core/DatabaseService.h"
#include "core/LibraryVisuals.h"

#include <QAbstractListModel>
#include <QCache>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QLocale>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSortFilterProxyModel>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStandardItemModel>
#include <QStyledItemDelegate>
#include <QTableView>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

#include <limits>
#include <vector>

struct MaterialGridItem
{
    int id = 0;
    QString name;
    QString path;
    int tiles = 0;
    double distance = 0.0;
    bool hasDistance = false;
    bool isAnchor = false;
};

enum MaterialGridRole
{
    RoleId = Qt::UserRole,
    RolePath,
    RoleTiles,
    RoleDistance,
    RoleHasDistance,
    RoleIsAnchor
};

class MaterialGridModel final : public QAbstractListModel
{
public:
    explicit MaterialGridModel(QObject *parent = nullptr) : QAbstractListModel(parent) {}

    void setItems(std::vector<MaterialGridItem> items)
    {
        beginResetModel();
        m_items = std::move(items);
        endResetModel();
    }

    void clear()
    {
        beginResetModel();
        m_items.clear();
        endResetModel();
    }

    int rowCount(const QModelIndex &parent = {}) const override
    {
        return parent.isValid() ? 0 : static_cast<int>(m_items.size());
    }

    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override
    {
        if (!index.isValid() || index.row() < 0 || index.row() >= static_cast<int>(m_items.size()))
        {
            return {};
        }
        const auto &item = m_items[static_cast<size_t>(index.row())];
        switch (role)
        {
        case Qt::DisplayRole: return item.name;
        case Qt::ToolTipRole: return QStringLiteral("#%1 · %2").arg(item.id).arg(QDir::toNativeSeparators(item.path));
        case RoleId: return item.id;
        case RolePath: return item.path;
        case RoleTiles: return item.tiles;
        case RoleDistance: return item.distance;
        case RoleHasDistance: return item.hasDistance;
        case RoleIsAnchor: return item.isAnchor;
        default: return {};
        }
    }

    const MaterialGridItem *itemAt(int row) const
    {
        if (row < 0 || row >= static_cast<int>(m_items.size()))
        {
            return nullptr;
        }
        return &m_items[static_cast<size_t>(row)];
    }

private:
    std::vector<MaterialGridItem> m_items;
};

class MaterialTileDelegate final : public QStyledItemDelegate
{
public:
    explicit MaterialTileDelegate(QObject *parent = nullptr)
        : QStyledItemDelegate(parent), m_cache(320), m_searchIcon(library_icons::searchSimilar())
    {
    }

    void clearCache() { m_cache.clear(); }

    static QRect searchButtonRect(const QRect &itemRect)
    {
        return QRect(itemRect.right() - 28, itemRect.top() + 6, 22, 22);
    }

    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const override
    {
        return {132, 146};
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);
        painter->setRenderHint(QPainter::SmoothPixmapTransform, true);

        const QRect r = option.rect.adjusted(2, 2, -2, -2);
        const bool hovered = option.state.testFlag(QStyle::State_MouseOver);
        const bool selected = option.state.testFlag(QStyle::State_Selected);
        const bool anchor = index.data(RoleIsAnchor).toBool();

        QPainterPath cardPath;
        cardPath.addRoundedRect(QRectF(r), 7, 7);
        painter->fillPath(cardPath, QColor(QStringLiteral("#282828")));

        const QRect thumbRect(r.left() + 1, r.top() + 1, r.width() - 2, r.height() - 29);
        painter->save();
        QPainterPath thumbClip;
        const qreal rad = 6.0;
        thumbClip.moveTo(thumbRect.left(), thumbRect.bottom() + 1);
        thumbClip.lineTo(thumbRect.left(), thumbRect.top() + rad);
        thumbClip.quadTo(thumbRect.left(), thumbRect.top(), thumbRect.left() + rad, thumbRect.top());
        thumbClip.lineTo(thumbRect.right() + 1 - rad, thumbRect.top());
        thumbClip.quadTo(thumbRect.right() + 1, thumbRect.top(), thumbRect.right() + 1, thumbRect.top() + rad);
        thumbClip.lineTo(thumbRect.right() + 1, thumbRect.bottom() + 1);
        thumbClip.closeSubpath();
        painter->setClipPath(thumbClip);
        painter->fillRect(thumbRect, QColor(QStringLiteral("#202020")));

        const int id = index.data(RoleId).toInt();
        const QString path = index.data(RolePath).toString();
        const bool exists = !path.isEmpty() && QFileInfo::exists(path);
        auto *cached = exists ? m_cache.object(id) : nullptr;
        if (!cached && exists)
        {
            const QPixmap px = loadPreviewImage(path, QSize(160, 160));
            if (!px.isNull())
            {
                m_cache.insert(id, new QPixmap(px));
                cached = m_cache.object(id);
            }
        }
        if (cached && !cached->isNull())
        {
            const QSizeF src = cached->size();
            const qreal scale = qMax(thumbRect.width() / src.width(), thumbRect.height() / src.height());
            const QSizeF drawSize = src * scale;
            const QRectF target(thumbRect.center().x() - drawSize.width() * 0.5,
                                thumbRect.center().y() - drawSize.height() * 0.5,
                                drawSize.width(), drawSize.height());
            painter->drawPixmap(target, *cached, QRectF(QPointF(0, 0), src));
        }
        else if (!exists)
        {
            const QString badge = LibraryMaterialsWidget::tr("缺失");
            QFont bf = option.font;
            bf.setPixelSize(11);
            painter->setFont(bf);
            const QRect fmRect = painter->fontMetrics().boundingRect(badge);
            const QRectF pill(thumbRect.center().x() - fmRect.width() * 0.5 - 7,
                              thumbRect.center().y() - fmRect.height() * 0.5 - 3,
                              fmRect.width() + 14, fmRect.height() + 6);
            painter->setPen(Qt::NoPen);
            painter->setBrush(QColor(0, 0, 0, 165));
            painter->drawRoundedRect(pill, 4, 4);
            painter->setPen(QColor(QStringLiteral("#f0f0f0")));
            painter->drawText(pill, Qt::AlignCenter, badge);
        }
        painter->restore();

        // Footer caption: #ID on left, usage or similarity distance on right
        const QRect footerRect(r.left() + 8, thumbRect.bottom() + 2, r.width() - 16, 25);
        QFont monoFont(QStringLiteral("Consolas"));
        monoFont.setPixelSize(12);
        painter->setFont(monoFont);
        painter->setPen(QColor(QStringLiteral("#e2e2e2")));
        painter->drawText(footerRect, Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("#%1").arg(id));

        QFont f = option.font;
        f.setPixelSize(11);
        painter->setFont(f);

        QString rightText;
        QColor rightColor(QStringLiteral("#9a9a9a"));
        if (index.data(RoleHasDistance).toBool())
        {
            const double dist = index.data(RoleDistance).toDouble();
            rightText = anchor ? LibraryMaterialsWidget::tr("参考") : QStringLiteral("%1").arg(dist, 0, 'f', 3);
            if (anchor)
            {
                rightColor = QColor(QStringLiteral("#0078D4"));
            }
        }
        else if (!exists)
        {
            rightText = LibraryMaterialsWidget::tr("缺失");
            rightColor = QColor(QStringLiteral("#f85149"));
        }
        else
        {
            const int tiles = index.data(RoleTiles).toInt();
            rightText = LibraryMaterialsWidget::tr("%L1 格").arg(tiles);
        }
        if (!rightText.isEmpty())
        {
            painter->setPen(rightColor);
            painter->drawText(footerRect, Qt::AlignRight | Qt::AlignVCenter, rightText);
        }

        // Hover top-right similarity search button
        if (hovered)
        {
            const QRect btn = searchButtonRect(option.rect);
            painter->setPen(Qt::NoPen);
            painter->setBrush(QColor(0, 0, 0, 175));
            painter->drawRoundedRect(QRectF(btn), 4, 4);
            m_searchIcon.paint(painter, btn.adjusted(3, 3, -3, -3));
        }

        const QColor border = anchor ? QColor(QStringLiteral("#0078D4"))
            : selected ? QColor(QStringLiteral("#3b96e8"))
            : hovered ? QColor(QStringLiteral("#626262"))
            : QColor(QStringLiteral("#383838"));
        painter->setPen(QPen(border, anchor ? 2.0 : 1.0));
        painter->setBrush(Qt::NoBrush);
        painter->drawRoundedRect(QRectF(r), 7, 7);
        painter->restore();
    }

private:
    mutable QCache<int, QPixmap> m_cache;
    QIcon m_searchIcon;
};

class MaterialUsageProxy final : public QSortFilterProxyModel
{
public:
    using QSortFilterProxyModel::QSortFilterProxyModel;

    void setUsageMode(int mode)
    {
        m_usageMode = mode;
        invalidateFilter();
    }

    void setQuery(const QString &query)
    {
        m_query = query.trimmed();
        invalidateFilter();
    }

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override
    {
        const QModelIndex idIdx = sourceModel()->index(sourceRow, 0, sourceParent);
        const QModelIndex nameIdx = sourceModel()->index(sourceRow, 1, sourceParent);
        const bool used = idIdx.data(Qt::UserRole + 1).toBool();
        if (m_usageMode == 1 && !used)
        {
            return false;
        }
        if (m_usageMode == 2 && used)
        {
            return false;
        }
        if (!m_query.isEmpty())
        {
            const QString idStr = QString::number(idIdx.data(Qt::DisplayRole).toInt());
            const QString nameStr = nameIdx.data(Qt::DisplayRole).toString();
            const QString pathStr = nameIdx.data(Qt::ToolTipRole).toString();
            if (!idStr.contains(m_query, Qt::CaseInsensitive) &&
                !nameStr.contains(m_query, Qt::CaseInsensitive) &&
                !pathStr.contains(m_query, Qt::CaseInsensitive))
            {
                return false;
            }
        }
        return true;
    }

private:
    int m_usageMode = 0; // 0 = all, 1 = used, 2 = unused
    QString m_query;
};

LibraryMaterialsWidget::LibraryMaterialsWidget(DesktopTasks &tasks, QWidget *parent)
    : QWidget(parent), m_tasks(tasks)
{
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    // Top bar with bottom border matching HTML
    auto *toolbarFrame = new QFrame(this);
    toolbarFrame->setObjectName(QStringLiteral("materialsToolbar"));
    toolbarFrame->setStyleSheet(QStringLiteral("QFrame#materialsToolbar { background: transparent; border: 0; border-bottom: 1px solid #383838; }"));
    auto *toolbar = new QHBoxLayout(toolbarFrame);
    toolbar->setContentsMargins(16, 10, 16, 10);
    toolbar->setSpacing(10);

    auto *segFrame = new QFrame(this);
    segFrame->setProperty("segmentBar", true);
    auto *segLayout = new QHBoxLayout(segFrame);
    segLayout->setContentsMargins(2, 2, 2, 2);
    segLayout->setSpacing(2);
    m_gridModeButton = new QToolButton(segFrame);
    m_gridModeButton->setObjectName(QStringLiteral("materialsGridMode"));
    m_gridModeButton->setText(tr("网格"));
    m_gridModeButton->setCheckable(true);
    m_gridModeButton->setChecked(true);
    m_gridModeButton->setAutoExclusive(true);
    m_gridModeButton->setProperty("segmentButton", true);
    m_tableModeButton = new QToolButton(segFrame);
    m_tableModeButton->setObjectName(QStringLiteral("materialsTableMode"));
    m_tableModeButton->setText(tr("统计表"));
    m_tableModeButton->setCheckable(true);
    m_tableModeButton->setAutoExclusive(true);
    m_tableModeButton->setProperty("segmentButton", true);
    segLayout->addWidget(m_gridModeButton);
    segLayout->addWidget(m_tableModeButton);
    toolbar->addWidget(segFrame);

    // Grid controls
    m_gridControls = new QWidget(this);
    auto *gridCtrlLayout = new QHBoxLayout(m_gridControls);
    gridCtrlLayout->setContentsMargins(0, 0, 0, 0);
    gridCtrlLayout->setSpacing(8);
    m_sortCombo = new QComboBox(m_gridControls);
    m_sortCombo->setObjectName(QStringLiteral("materialsSortCombo"));
    m_sortCombo->addItem(tr("按颜色"), QStringLiteral("color"));
    m_sortCombo->addItem(tr("按使用格数"), QStringLiteral("usage"));
    m_sortCombo->addItem(tr("按相似度"), QStringLiteral("similarity"));
    gridCtrlLayout->addWidget(m_sortCombo);

    m_anchorPill = new QWidget(m_gridControls);
    m_anchorPill->setStyleSheet(QStringLiteral("QWidget { background: #323232; border: 1px solid #3e3e3e; border-radius: 5px; }"));
    auto *pillLayout = new QHBoxLayout(m_anchorPill);
    pillLayout->setContentsMargins(8, 2, 4, 2);
    pillLayout->setSpacing(4);
    m_anchorLabel = new QLabel(m_anchorPill);
    m_anchorLabel->setStyleSheet(QStringLiteral("border: 0; background: transparent; color: #e6e6e6; font-size: 12px;"));
    m_clearAnchorButton = new QToolButton(m_anchorPill);
    m_clearAnchorButton->setText(QStringLiteral("×"));
    m_clearAnchorButton->setStyleSheet(QStringLiteral("border: 0; background: transparent; padding: 0 3px; color: #b0b0b0;"));
    pillLayout->addWidget(m_anchorLabel);
    pillLayout->addWidget(m_clearAnchorButton);
    m_anchorPill->hide();
    gridCtrlLayout->addWidget(m_anchorPill);
    toolbar->addWidget(m_gridControls);

    // Table controls
    m_tableControls = new QWidget(this);
    auto *tableCtrlLayout = new QHBoxLayout(m_tableControls);
    tableCtrlLayout->setContentsMargins(0, 0, 0, 0);
    tableCtrlLayout->setSpacing(8);
    m_usageFilter = new QComboBox(m_tableControls);
    m_usageFilter->setObjectName(QStringLiteral("materialsUsageFilter"));
    m_usageFilter->setAccessibleName(tr("素材使用情况"));
    m_usageFilter->addItem(tr("全部"), QStringLiteral("all"));
    m_usageFilter->addItem(tr("已使用"), QStringLiteral("used"));
    m_usageFilter->addItem(tr("未使用"), QStringLiteral("unused"));
    m_usageLimit = new QSpinBox(m_tableControls);
    m_usageLimit->setObjectName(QStringLiteral("materialsUsageLimit"));
    m_usageLimit->setAccessibleName(tr("已使用素材排名上限"));
    m_usageLimit->setRange(0, std::numeric_limits<int>::max());
    m_usageLimit->setPrefix(tr("前 "));
    m_usageLimit->setSpecialValueText(tr("不限名次"));
    m_usageLimit->setKeyboardTracking(false);
    m_usageLimit->setToolTip(tr("按独立目标数或累计格数取前 N 名，仅限制已使用素材的显示，不影响导出。"));
    m_searchEdit = new QLineEdit(m_tableControls);
    m_searchEdit->setObjectName(QStringLiteral("materialsSearchEdit"));
    m_searchEdit->setPlaceholderText(tr("搜索文件名 / ID…"));
    m_searchEdit->setClearButtonEnabled(true);
    m_searchEdit->setMaximumWidth(200);
    tableCtrlLayout->addWidget(m_usageFilter);
    tableCtrlLayout->addWidget(m_usageLimit);
    tableCtrlLayout->addWidget(m_searchEdit);
    m_tableControls->hide();
    toolbar->addWidget(m_tableControls);

    m_summaryLabel = new QLabel(this);
    m_summaryLabel->setProperty("muted", true);
    toolbar->addWidget(m_summaryLabel);
    toolbar->addStretch(1);

    m_exportButton = new QPushButton(tr("导出筛选…"), this);
    m_exportButton->setObjectName(QStringLiteral("materialsExportButton"));
    m_exportButton->setAutoDefault(false);
    m_purgeButton = new QPushButton(tr("清理缺失…"), this);
    m_purgeButton->setObjectName(QStringLiteral("materialsPurgeButton"));
    m_purgeButton->setAutoDefault(false);
    toolbar->addWidget(m_exportButton);
    toolbar->addWidget(m_purgeButton);
    root->addWidget(toolbarFrame);

    // Views stack
    auto *viewsHost = new QWidget(this);
    auto *viewsLayout = new QVBoxLayout(viewsHost);
    viewsLayout->setContentsMargins(14, 12, 14, 12);
    viewsLayout->setSpacing(0);
    m_views = new QStackedWidget(viewsHost);

    // View 0: Grid
    m_gridView = new QListView(m_views);
    m_gridView->setObjectName(QStringLiteral("materialsGridView"));
    m_gridView->setFrameShape(QFrame::NoFrame);
    m_gridView->setViewMode(QListView::IconMode);
    m_gridView->setResizeMode(QListView::Adjust);
    m_gridView->setMovement(QListView::Static);
    m_gridView->setUniformItemSizes(true);
    m_gridView->setLayoutMode(QListView::Batched);
    m_gridView->setBatchSize(60);
    m_gridView->setSpacing(8);
    m_gridView->setMouseTracking(true);
    m_gridView->setContextMenuPolicy(Qt::CustomContextMenu);
    m_gridView->setStyleSheet(QStringLiteral("QListView { background: transparent; border: 0; padding: 0; outline: 0; }"));
    m_gridModel = new MaterialGridModel(m_gridView);
    m_gridDelegate = new MaterialTileDelegate(m_gridView);
    m_gridView->setModel(m_gridModel);
    m_gridView->setItemDelegate(m_gridDelegate);
    m_views->addWidget(m_gridView);

    // View 1: Usage Table
    m_tableView = new QTableView(m_views);
    m_tableView->setObjectName(QStringLiteral("materialsUsageTable"));
    m_tableView->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_tableView->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_tableView->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_tableView->setSortingEnabled(true);
    m_tableView->setAlternatingRowColors(true);
    m_tableView->setContextMenuPolicy(Qt::CustomContextMenu);
    m_tableView->verticalHeader()->setVisible(false);
    m_tableView->setStyleSheet(QStringLiteral(
        "QTableView { background: #282828; alternate-background-color: #252525; border: 1px solid #383838; border-radius: 8px; gridline-color: #333333; outline: 0; }"
        "QTableView::item:selected { background: #1e3f5c; color: #ffffff; }"
        "QHeaderView::section { background: #232323; color: #9a9a9a; border: 0; border-bottom: 1px solid #383838; padding: 6px 10px; font-weight: 500; }"));
    m_usageModel = new QStandardItemModel(m_tableView);
    m_usageModel->setHorizontalHeaderLabels({tr("ID"), tr("素材"), tr("独立目标数"), tr("累计格数")});
    m_usageProxy = new MaterialUsageProxy(m_tableView);
    m_usageProxy->setSourceModel(m_usageModel);
    m_tableView->setModel(m_usageProxy);
    m_tableView->sortByColumn(3, Qt::DescendingOrder);
    m_tableView->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_tableView->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_tableView->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    m_tableView->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    m_views->addWidget(m_tableView);

    viewsLayout->addWidget(m_views);
    root->addWidget(viewsHost, 1);

    // Connections
    connect(m_gridModeButton, &QToolButton::clicked, this, [this] { setViewMode(0); });
    connect(m_tableModeButton, &QToolButton::clicked, this, [this] { setViewMode(1); });
    connect(m_sortCombo, &QComboBox::currentIndexChanged, this, [this]
    {
        m_sort = m_sortCombo->currentData().toString();
        if (m_sort == QStringLiteral("similarity"))
        {
            if (m_anchorId <= 0 && m_gridModel->rowCount() > 0)
            {
                m_anchorId = m_gridModel->itemAt(0)->id;
            }
            if (m_anchorId <= 0)
            {
                m_sort = QStringLiteral("color");
                const QSignalBlocker b(m_sortCombo);
                m_sortCombo->setCurrentIndex(0);
            }
        }
        m_anchorPill->setVisible(m_sort == QStringLiteral("similarity") && m_anchorId > 0);
        if (m_anchorId > 0)
        {
            m_anchorLabel->setText(tr("参考 #%1").arg(m_anchorId));
        }
        m_gridLoaded = false;
        if (m_active && m_viewMode == 0)
        {
            loadGrid();
        }
    });
    connect(m_clearAnchorButton, &QToolButton::clicked, this, &LibraryMaterialsWidget::clearAnchor);
    connect(m_usageFilter, &QComboBox::currentIndexChanged, this, [this](int index)
    {
        m_usageLimit->setEnabled(index != 2);
        m_usageProxy->setUsageMode(index);
    });
    connect(m_usageLimit, &QSpinBox::valueChanged, this, &LibraryMaterialsWidget::loadUsage);
    connect(m_tableView->horizontalHeader(), &QHeaderView::sortIndicatorChanged, this, [this](int column)
    {
        // Sorting the limited rows locally would miss entries in the other ranking.
        if ((column == 2 || column == 3) && m_rankByTiles != (column == 3))
        {
            m_rankByTiles = column == 3;
            if (m_usageLimit->value() > 0)
            {
                loadUsage();
            }
        }
    });
    connect(m_searchEdit, &QLineEdit::textChanged, m_usageProxy, &MaterialUsageProxy::setQuery);

    connect(m_gridView, &QListView::clicked, this, [this](const QModelIndex &index)
    {
        const QPoint viewportPos = m_gridView->viewport()->mapFromGlobal(QCursor::pos());
        const QRect visual = m_gridView->visualRect(index);
        if (MaterialTileDelegate::searchButtonRect(visual).contains(viewportPos))
        {
            startSimilaritySearch(index.data(RoleId).toInt());
        }
    });
    connect(m_gridView, &QListView::doubleClicked, this, [](const QModelIndex &index)
    {
        const QString path = index.data(RolePath).toString();
        if (!path.isEmpty())
        {
            QDesktopServices::openUrl(QUrl::fromLocalFile(path));
        }
    });
    connect(m_gridView, &QListView::customContextMenuRequested, this, &LibraryMaterialsWidget::showGridContextMenu);

    connect(m_tableView, &QTableView::doubleClicked, this, [this](const QModelIndex &index)
    {
        const QString path = m_tableView->model()->index(index.row(), 1).data(Qt::ToolTipRole).toString();
        if (!path.isEmpty())
        {
            QDesktopServices::openUrl(QUrl::fromLocalFile(QDir::fromNativeSeparators(path)));
        }
    });
    connect(m_tableView, &QTableView::customContextMenuRequested, this, &LibraryMaterialsWidget::showTableContextMenu);

    connect(m_exportButton, &QPushButton::clicked, this, [this]
    {
        if (m_database.isEmpty())
        {
            return;
        }
        const QString mode = m_viewMode == 1 ? m_usageFilter->currentData().toString() : QStringLiteral("all");
        Q_EMIT exportUsageRequested(m_database, mode);
    });
    connect(m_purgeButton, &QPushButton::clicked, this, &LibraryMaterialsWidget::purgeRequested);
}

LibraryMaterialsWidget::~LibraryMaterialsWidget()
{
    m_tasks.cancel(m_gridTask);
    m_tasks.cancel(m_usageTask);
}

void LibraryMaterialsWidget::setLibrary(const QString &database, bool active)
{
    m_active = active;
    if (m_database != database)
    {
        invalidate();
        m_database = database;
    }
    m_exportButton->setEnabled(!m_busy && !m_database.isEmpty());
    m_purgeButton->setEnabled(!m_busy && !m_database.isEmpty());
    ensureLoaded();
}

void LibraryMaterialsWidget::setActive(bool active)
{
    m_active = active;
    ensureLoaded();
}

void LibraryMaterialsWidget::setBusy(bool busy)
{
    m_busy = busy;
    m_exportButton->setEnabled(!m_busy && !m_database.isEmpty());
    m_purgeButton->setEnabled(!m_busy && !m_database.isEmpty());
}

void LibraryMaterialsWidget::invalidate()
{
    m_tasks.cancel(m_gridTask);
    m_tasks.cancel(m_usageTask);
    m_gridTask = m_usageTask = 0;
    m_gridLoaded = false;
    m_usageLoaded = false;
    m_totalCount = 0;
    m_usedCount = 0;
    m_anchorId = 0;
    if (m_sort == QStringLiteral("similarity"))
    {
        m_sort = QStringLiteral("color");
        const QSignalBlocker b(m_sortCombo);
        m_sortCombo->setCurrentIndex(0);
    }
    m_anchorPill->hide();
    m_gridModel->clear();
    m_gridDelegate->clearCache();
    m_usageModel->removeRows(0, m_usageModel->rowCount());
    m_summaryLabel->clear();
}

void LibraryMaterialsWidget::setViewMode(int mode)
{
    m_viewMode = mode;
    m_views->setCurrentIndex(mode);
    m_gridControls->setVisible(mode == 0);
    m_tableControls->setVisible(mode == 1);
    m_gridModeButton->setChecked(mode == 0);
    m_tableModeButton->setChecked(mode == 1);
    ensureLoaded();
}

void LibraryMaterialsWidget::ensureLoaded()
{
    if (!m_active || m_database.isEmpty())
    {
        return;
    }
    if (m_viewMode == 0 && !m_gridLoaded && !m_gridTask)
    {
        loadGrid();
    }
    else if (m_viewMode == 1 && !m_usageLoaded && !m_usageTask)
    {
        loadUsage();
    }
}

void LibraryMaterialsWidget::startSimilaritySearch(int anchorId)
{
    if (anchorId <= 0)
    {
        return;
    }
    m_anchorId = anchorId;
    m_sort = QStringLiteral("similarity");
    {
        const QSignalBlocker b(m_sortCombo);
        m_sortCombo->setCurrentIndex(m_sortCombo->findData(QStringLiteral("similarity")));
    }
    m_anchorLabel->setText(tr("参考 #%1").arg(m_anchorId));
    m_anchorPill->show();
    if (m_viewMode != 0)
    {
        setViewMode(0);
    }
    m_gridLoaded = false;
    loadGrid();
}

void LibraryMaterialsWidget::clearAnchor()
{
    m_anchorId = 0;
    m_sort = QStringLiteral("color");
    {
        const QSignalBlocker b(m_sortCombo);
        m_sortCombo->setCurrentIndex(0);
    }
    m_anchorPill->hide();
    m_gridLoaded = false;
    loadGrid();
}

void LibraryMaterialsWidget::loadGrid()
{
    if (m_database.isEmpty())
    {
        return;
    }
    m_tasks.cancel(m_gridTask);
    m_summaryLabel->setText(tr("正在读取素材…"));
    const auto db = m_database.toStdString();
    const auto sort = m_sort.toStdString();
    const int anchor = m_anchorId;
    auto browser = std::make_shared<mosaicraft::LibraryBrowser>();
    const QPointer<LibraryMaterialsWidget> self(this);
    m_gridTask = m_tasks.submit([db, sort, anchor, browser](auto &, auto &)
    {
        return mosaicraft::browseLibrary(db, sort, anchor, *browser);
    }, [self, browser, sort, anchor](quint64 id, DesktopTaskResult result)
    {
        if (!self || self->m_gridTask != id)
        {
            return;
        }
        self->m_gridTask = 0;
        const auto &status = std::get<mosaicraft::ServiceResult>(result);
        if (!status.ok)
        {
            self->m_summaryLabel->setText(QString::fromStdString(status.message));
            return;
        }
        std::vector<MaterialGridItem> items;
        items.reserve(browser->ordered.size());
        const bool isSim = sort == "similarity";
        for (const auto &entry : browser->ordered)
        {
            MaterialGridItem item;
            item.id = entry.id;
            item.name = QString::fromStdString(entry.name);
            item.path = QString::fromStdString(entry.path);
            if (const auto it = browser->tiles.find(entry.id); it != browser->tiles.end())
            {
                item.tiles = it->second;
            }
            if (isSim)
            {
                item.hasDistance = true;
                item.isAnchor = entry.id == anchor;
                if (const auto it = browser->distances.find(entry.id); it != browser->distances.end())
                {
                    item.distance = it->second;
                }
            }
            items.push_back(std::move(item));
        }
        self->m_gridLoaded = true;
        if (!isSim)
        {
            self->m_totalCount = static_cast<int>(items.size());
        }
        self->m_gridModel->setItems(std::move(items));
        self->updateSummaryLabel();
    }, {}, {}, true);
}

void LibraryMaterialsWidget::loadUsage()
{
    if (m_database.isEmpty())
    {
        return;
    }
    m_tasks.cancel(m_usageTask);
    m_summaryLabel->setText(tr("正在读取统计…"));
    const auto db = m_database.toStdString();
    const QPointer<LibraryMaterialsWidget> self(this);
    const mosaicraft::DatabaseUsageRequest request{db, m_usageLimit->value(), true, m_rankByTiles, true};
    m_usageTask = m_tasks.submit([request](auto &, auto &runtime)
    {
        auto result = mosaicraft::DatabaseService().usage(request, &runtime);
        QJsonArray rows;
        for (const auto &item : result.usage.unusedPreview)
        {
            rows.append(QJsonObject{{"id", item.id}, {"path", QString::fromStdString(item.filePath)}, {"used", false}});
        }
        for (const auto &item : result.usage.top)
        {
            rows.append(QJsonObject{{"id", item.id}, {"path", QString::fromStdString(item.filePath)},
                                    {"targets", item.runs}, {"tiles", item.tiles}, {"used", true}});
        }
        return DesktopToolResult{std::move(result.status), {{"rows", rows}, {"total", result.usage.total},
            {"used", result.usage.total - result.usage.unusedCount}}};
    }, [self](quint64 id, DesktopTaskResult result)
    {
        if (!self || self->m_usageTask != id)
        {
            return;
        }
        self->m_usageTask = 0;
        const auto &tool = std::get<DesktopToolResult>(result);
        if (!tool.status.ok)
        {
            self->m_summaryLabel->setText(QString::fromStdString(tool.status.message));
            return;
        }
        self->m_usageModel->removeRows(0, self->m_usageModel->rowCount());
        for (const auto &val : tool.data["rows"].toArray())
        {
            const auto row = val.toObject();
            const QString path = row["path"].toString();
            auto *idItem = new QStandardItem;
            idItem->setData(row["id"].toInt(), Qt::DisplayRole);
            idItem->setData(row["used"].toBool(), Qt::UserRole + 1);
            idItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            auto *nameItem = new QStandardItem(QFileInfo(path).fileName());
            nameItem->setToolTip(QDir::toNativeSeparators(path));
            auto *targetsItem = new QStandardItem;
            targetsItem->setData(row["targets"].toInt(), Qt::DisplayRole);
            targetsItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            auto *tilesItem = new QStandardItem;
            tilesItem->setData(row["tiles"].toInt(), Qt::DisplayRole);
            tilesItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            self->m_usageModel->appendRow({idItem, nameItem, targetsItem, tilesItem});
        }
        self->m_totalCount = tool.data["total"].toInt();
        self->m_usedCount = tool.data["used"].toInt();
        self->m_usageLoaded = true;
        self->updateSummaryLabel();
    }, {}, {}, true);
}

void LibraryMaterialsWidget::updateSummaryLabel()
{
    if (m_viewMode == 0 && m_sort == QStringLiteral("similarity"))
    {
        m_summaryLabel->setText(tr("相似结果 %L1 张").arg(m_gridModel->rowCount()));
        return;
    }
    if (m_usageLoaded && m_totalCount > 0)
    {
        const double pct = 100.0 * m_usedCount / m_totalCount;
        m_summaryLabel->setText(tr("%L1 张 · 已用 %2%").arg(m_totalCount).arg(QLocale().toString(pct, 'f', 1)));
    }
    else if (m_totalCount > 0)
    {
        m_summaryLabel->setText(tr("%L1 张").arg(m_totalCount));
    }
    else
    {
        m_summaryLabel->clear();
    }
}

void LibraryMaterialsWidget::showGridContextMenu(const QPoint &pos)
{
    const QModelIndex idx = m_gridView->indexAt(pos);
    if (!idx.isValid())
    {
        return;
    }
    const int id = idx.data(RoleId).toInt();
    const QString path = idx.data(RolePath).toString();
    QMenu menu(this);
    auto *sim = menu.addAction(tr("查找相似素材"));
    auto *openFile = menu.addAction(tr("打开文件"));
    auto *openDir = menu.addAction(tr("打开所在文件夹"));
    connect(sim, &QAction::triggered, this, [this, id] { startSimilaritySearch(id); });
    connect(openFile, &QAction::triggered, this, [path] { QDesktopServices::openUrl(QUrl::fromLocalFile(path)); });
    connect(openDir, &QAction::triggered, this, [path]
    {
        QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
    });
    menu.exec(m_gridView->viewport()->mapToGlobal(pos));
}

void LibraryMaterialsWidget::showTableContextMenu(const QPoint &pos)
{
    const QModelIndex idx = m_tableView->indexAt(pos);
    if (!idx.isValid())
    {
        return;
    }
    const int id = m_tableView->model()->index(idx.row(), 0).data(Qt::DisplayRole).toInt();
    const QString path = QDir::fromNativeSeparators(m_tableView->model()->index(idx.row(), 1).data(Qt::ToolTipRole).toString());
    QMenu menu(this);
    auto *sim = menu.addAction(tr("在网格中查找相似素材"));
    auto *openFile = menu.addAction(tr("打开文件"));
    auto *openDir = menu.addAction(tr("打开所在文件夹"));
    connect(sim, &QAction::triggered, this, [this, id] { startSimilaritySearch(id); });
    connect(openFile, &QAction::triggered, this, [path] { QDesktopServices::openUrl(QUrl::fromLocalFile(path)); });
    connect(openDir, &QAction::triggered, this, [path]
    {
        QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
    });
    menu.exec(m_tableView->viewport()->mapToGlobal(pos));
}
