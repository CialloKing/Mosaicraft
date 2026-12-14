#pragma once

#include <QWidget>

class QLabel;
class QPushButton;

class WindowsAvifSettings final : public QWidget
{
    Q_OBJECT
public:
    explicit WindowsAvifSettings(QWidget *parent);

private:
    void refresh();
    void apply(bool disable);
    void finish(bool disable, unsigned long error);

    QLabel *status;
    QPushButton *action;
    bool disableOnClick = false;
};
