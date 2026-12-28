#pragma once

#include <QDialog>
#include <functional>

#ifdef Q_OS_WIN
#include "platform/windows/WindowsFirstFrame.h"
#endif

class QCloseEvent;
class QPaintEvent;
class QWidget;

class LibraryWindowDialog final : public QDialog
{
    Q_OBJECT

public:
    explicit LibraryWindowDialog(QWidget *parent = nullptr);
    void installTitleBar(QWidget *titleBar, QWidget *closeButton);
    void setCloseGuard(std::function<bool()> guard);
#ifdef Q_OS_WIN
    void setVisible(bool visible) override;
#endif

public Q_SLOTS:
    void reject() override;

protected:
    void closeEvent(QCloseEvent *event) override;
#ifdef Q_OS_WIN
    void paintEvent(QPaintEvent *event) override;
    bool nativeEvent(const QByteArray &eventType, void *message, qintptr *result) override;
#endif

private:
#ifdef Q_OS_WIN
    void ensureWindowsFrame();
    WId m_frameWindow = 0;
    WindowsFirstFrame m_firstFrame;
#endif

    QWidget *m_titleBar = nullptr;
    QWidget *m_closeButton = nullptr;
    std::function<bool()> m_closeGuard;
    bool m_customTitleBar = false;
};
