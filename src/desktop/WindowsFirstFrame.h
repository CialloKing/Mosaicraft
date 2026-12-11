#pragma once

#include <QtGui/qwindowdefs.h>

#include <functional>

class QWidget;

class WindowsFirstFrame
{
public:
    bool prepare(WId windowId, std::function<void()> afterReveal = {});
    void requestPaint(QWidget &window);
    void painted(QWidget &window);

private:
    WId m_pendingWindow = 0;
    quint64 m_generation = 0;
    std::function<void()> m_afterReveal;
};
