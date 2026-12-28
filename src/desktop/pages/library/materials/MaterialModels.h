#pragma once

#include <QAbstractListModel>
#include <QCache>
#include <QIcon>
#include <QPixmap>
#include <QSortFilterProxyModel>
#include <QStyledItemDelegate>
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
    explicit MaterialGridModel(QObject *parent = nullptr);
    void setItems(std::vector<MaterialGridItem> items);
    void clear();
    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    const MaterialGridItem *itemAt(int row) const;

private:
    std::vector<MaterialGridItem> m_items;
};

class MaterialTileDelegate final : public QStyledItemDelegate
{
public:
    explicit MaterialTileDelegate(QObject *parent = nullptr);
    void clearCache();
    static QRect searchButtonRect(const QRect &itemRect);
    QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const override;
    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;

private:
    mutable QCache<int, QPixmap> m_cache;
    QIcon m_searchIcon;
};

class MaterialUsageProxy final : public QSortFilterProxyModel
{
public:
    using QSortFilterProxyModel::QSortFilterProxyModel;
    void setUsageMode(int mode);
    void setQuery(const QString &query);

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override;

private:
    int m_usageMode = 0; // 0 = all, 1 = used, 2 = unused
    QString m_query;
};
