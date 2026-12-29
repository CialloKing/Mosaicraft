#include "MaterialModels.h"

#include <QAbstractListModel>
#include <QDir>
#include <QModelIndex>
#include <QObject>
#include <QString>
#include <QStringLiteral>
#include <QVariant>

#include <utility>

MaterialGridModel::MaterialGridModel(QObject *parent) : QAbstractListModel(parent)
{}

void MaterialGridModel::setItems(std::vector<MaterialGridItem> items)
{
    beginResetModel();
    m_items = std::move(items);
    endResetModel();
}

void MaterialGridModel::clear()
{
    beginResetModel();
    m_items.clear();
    endResetModel();
}

int MaterialGridModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_items.size());
}

QVariant MaterialGridModel::data(const QModelIndex &index, int role) const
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

const MaterialGridItem *MaterialGridModel::itemAt(int row) const
{
    if (row < 0 || row >= static_cast<int>(m_items.size()))
    {
        return nullptr;
    }
    return &m_items[static_cast<size_t>(row)];
}

void MaterialUsageProxy::setUsageMode(int mode)
{
    m_usageMode = mode;
    invalidateFilter();
}

void MaterialUsageProxy::setQuery(const QString &query)
{
    m_query = query.trimmed();
    invalidateFilter();
}

bool MaterialUsageProxy::filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const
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
