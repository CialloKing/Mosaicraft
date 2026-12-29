#include "WindowsFirstFrame.h"

#include <QWidget>
#include <qt_windows.h>
#include <dwmapi.h>

#include <utility>

bool WindowsFirstFrame::prepare(WId windowId, std::function<void()> afterReveal)
{
    ++m_generation;
    m_pendingWindow = 0;
    m_afterReveal = {};
    const auto hwnd = reinterpret_cast<HWND>(windowId);
    const BOOL cloak = TRUE;
    // The native window can be mapped before Qt has submitted any pixels.
    if (!hwnd || FAILED(DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak))))
    {
        return false;
    }
    m_pendingWindow = windowId;
    m_afterReveal = std::move(afterReveal);
    return true;
}

void WindowsFirstFrame::requestPaint(QWidget &window)
{
    const auto hwnd = reinterpret_cast<HWND>(window.internalWinId());
    if (!hwnd || !window.isVisible())
    {
        return;
    }
    if (IsIconic(hwnd))
    {
        // A launch requested as minimized needs a taskbar entry, but has no client area to paint.
        painted(window);
        return;
    }
    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
}

void WindowsFirstFrame::painted(QWidget &window)
{
    const auto windowId = std::exchange(m_pendingWindow, 0);
    if (!windowId)
    {
        return;
    }
    const auto generation = m_generation;
    // Qt flushes the backing store after the widget and its children finish painting.
    QMetaObject::invokeMethod(&window, [this, &window, windowId, generation, afterReveal = std::move(m_afterReveal)]
    {
        if (!window.isVisible() || window.internalWinId() != windowId || generation != m_generation)
        {
            return;
        }
        GdiFlush();
        DwmFlush();
        const BOOL reveal = FALSE;
        DwmSetWindowAttribute(reinterpret_cast<HWND>(windowId), DWMWA_CLOAK, &reveal, sizeof(reveal));
        if (afterReveal)
        {
            afterReveal();
        }
    }, Qt::QueuedConnection);
}
