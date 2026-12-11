#pragma once

#include <QColor>
#include <QIcon>

namespace library_icons
{
QIcon pin(bool active);
QIcon pinBadge(const QColor &color = QColor(QStringLiteral("#ffffff")));
QIcon sync(const QColor &color = QColor(QStringLiteral("#c8c8c8")));
QIcon append(const QColor &color = QColor(QStringLiteral("#c8c8c8")));
QIcon folder(const QColor &color = QColor(QStringLiteral("#c8c8c8")));
QIcon gear(const QColor &color = QColor(QStringLiteral("#c8c8c8")));
QIcon collapseSidebar(const QColor &color = QColor(QStringLiteral("#c8c8c8")));
QIcon expandSidebar(const QColor &color = QColor(QStringLiteral("#c8c8c8")));
QIcon popout(const QColor &color = QColor(QStringLiteral("#c8c8c8")));
QIcon searchSimilar(const QColor &color = QColor(QStringLiteral("#f0f0f0")));
} // namespace library_icons
