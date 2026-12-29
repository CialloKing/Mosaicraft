#pragma once

#include <QColor>
#include <QIcon>

namespace library_icons
{
QColor iconColor();
QIcon pin(bool active);
QIcon pinBadge(const QColor &color = QColor(QStringLiteral("#ffffff")));
QIcon sync(const QColor &color = iconColor());
QIcon append(const QColor &color = iconColor());
QIcon folder(const QColor &color = iconColor());
QIcon gear(const QColor &color = iconColor());
QIcon collapseSidebar(const QColor &color = iconColor());
QIcon expandSidebar(const QColor &color = iconColor());
QIcon popout(const QColor &color = iconColor());
QIcon searchSimilar(const QColor &color = QColor(QStringLiteral("#f0f0f0")));
} // namespace library_icons
