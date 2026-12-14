#pragma once

#include <QGroupBox>

class QLabel;
class QPushButton;

class WindowsAvifSettings final : public QGroupBox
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
