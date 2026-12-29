#pragma once

#include <QWidget>

class QLabel;
class QPushButton;

namespace avifHandler
{
enum class State;
}

class WindowsAvifSettings final : public QWidget
{
    Q_OBJECT
public:
    explicit WindowsAvifSettings(QWidget *parent);

private:
    void showEvent(QShowEvent *event) override;
    void refresh();
    void showState(avifHandler::State state);
    void apply();
    void finish(bool disable, unsigned long error);

    QLabel *status;
    QPushButton *action;
    QLabel *feedback;
    avifHandler::State displayedState;
};
