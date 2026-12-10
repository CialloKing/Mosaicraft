#pragma once

#include <QStringList>
class QWidget;
class QPushButton;
class QFrame;
class QIcon;
class QTextEdit;

QWidget *makeBrandPanel();
QWidget *makeWelcomeText(const QString &product, const QString &version,
                         const QString &heading, const QStringList &instructions);
QPushButton *makeSetupButton(const QString &text = {}, bool primary = false);
QFrame *makeSetupDivider();
QFrame *makeSetupHeader(const QIcon &icon, const QString &title, const QString &hint);
QTextEdit *makeLicenseView(const QString &license);
