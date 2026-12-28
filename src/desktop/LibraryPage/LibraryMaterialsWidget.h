#pragma once

#include "tasks/DesktopTasks.h"

#include <QWidget>

#include <memory>

class QComboBox;
class QLabel;
class QLineEdit;
class QListView;
class QPushButton;
class QSpinBox;
class QStackedWidget;
class QStandardItemModel;
class QTableView;
class QToolButton;
class MaterialGridModel;
class MaterialTileDelegate;
class MaterialUsageProxy;

class LibraryMaterialsWidget final : public QWidget
{
    Q_OBJECT

public:
    explicit LibraryMaterialsWidget(DesktopTasks &tasks, QWidget *parent = nullptr);
    ~LibraryMaterialsWidget() override;

    void setLibrary(const QString &database, bool active);
    void setActive(bool active);
    void setBusy(bool busy);
    void invalidate();

Q_SIGNALS:
    void exportUsageRequested(const QString &database, const QString &selectionMode);
    void purgeRequested();
    void feedbackMessage(const QString &message);

private:
    void setViewMode(int mode); // 0 = grid, 1 = table
    void ensureLoaded();
    void loadGrid();
    void loadUsage();
    void startSimilaritySearch(int anchorId);
    void clearAnchor();
    void updateSummaryLabel();
    void showGridContextMenu(const QPoint &pos);
    void showTableContextMenu(const QPoint &pos);

    DesktopTasks &m_tasks;
    QString m_database;
    bool m_active = false;
    bool m_busy = false;
    int m_viewMode = 0;
    QString m_sort = QStringLiteral("color");
    int m_anchorId = 0;
    bool m_gridLoaded = false;
    bool m_usageLoaded = false;
    int m_totalCount = 0;
    int m_usedCount = 0;
    quint64 m_gridTask = 0;
    quint64 m_usageTask = 0;

    QToolButton *m_gridModeButton = nullptr;
    QToolButton *m_tableModeButton = nullptr;
    QWidget *m_gridControls = nullptr;
    QComboBox *m_sortCombo = nullptr;
    QWidget *m_anchorPill = nullptr;
    QLabel *m_anchorLabel = nullptr;
    QToolButton *m_clearAnchorButton = nullptr;

    QWidget *m_tableControls = nullptr;
    QComboBox *m_usageFilter = nullptr;
    QSpinBox *m_usageLimit = nullptr;
    bool m_rankByTiles = true;
    QLineEdit *m_searchEdit = nullptr;

    QLabel *m_summaryLabel = nullptr;
    QPushButton *m_exportButton = nullptr;
    QPushButton *m_purgeButton = nullptr;

    QStackedWidget *m_views = nullptr;
    QListView *m_gridView = nullptr;
    MaterialGridModel *m_gridModel = nullptr;
    MaterialTileDelegate *m_gridDelegate = nullptr;

    QTableView *m_tableView = nullptr;
    QStandardItemModel *m_usageModel = nullptr;
    MaterialUsageProxy *m_usageProxy = nullptr;
};
