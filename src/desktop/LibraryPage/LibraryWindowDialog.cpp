#include "LibraryWindowDialog.h"

#include <QCloseEvent>
#include <QGuiApplication>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <dwmapi.h>
#include <windowsx.h>
#endif

namespace
{
Qt::WindowFlags initialLibraryWindowFlags()
{
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() == QStringLiteral("windows"))
    {
        return Qt::Window | Qt::CustomizeWindowHint;
    }
#endif
    return Qt::Window;
}
} // namespace

LibraryWindowDialog::LibraryWindowDialog(QWidget *parent)
    : QDialog(parent, initialLibraryWindowFlags())
{
    setAttribute(Qt::WA_QuitOnClose, false);
    setAttribute(Qt::WA_DontCreateNativeAncestors, true);
}

void LibraryWindowDialog::installTitleBar(QWidget *titleBar, QWidget *closeButton)
{
    m_titleBar = titleBar;
    m_closeButton = closeButton;
#ifdef Q_OS_WIN
    if (QGuiApplication::platformName() == QStringLiteral("windows"))
    {
        m_customTitleBar = true;
        if (m_titleBar)
        {
            m_titleBar->show();
        }
        return;
    }
#endif
    if (m_titleBar)
    {
        m_titleBar->hide();
    }
}

void LibraryWindowDialog::setCloseGuard(std::function<bool()> guard)
{
    m_closeGuard = std::move(guard);
}

#ifdef Q_OS_WIN
void LibraryWindowDialog::setVisible(bool visible)
{
    if (!visible || isVisible() || !m_customTitleBar)
    {
        QDialog::setVisible(visible);
        return;
    }
    const auto windowId = internalWinId();
    if (!windowId || windowId != m_frameWindow)
    {
        ensureWindowsFrame();
    }

    const auto hwnd = reinterpret_cast<HWND>(internalWinId());
    // Windows can compose a blank surface as soon as the native window is shown.
    const BOOL cloak = TRUE;
    ++m_opening;
    m_waitingForFirstPaint = hwnd && SUCCEEDED(DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak)));
    QDialog::setVisible(true);
    if (hwnd && isVisible())
    {
        RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
    }
}

void LibraryWindowDialog::paintEvent(QPaintEvent *event)
{
    QDialog::paintEvent(event);
    if (!m_waitingForFirstPaint)
    {
        return;
    }
    m_waitingForFirstPaint = false;
    const auto opening = m_opening;
    // The backing store flushes after the widget and its children finish painting.
    QMetaObject::invokeMethod(this, [this, opening]
    {
        const auto hwnd = reinterpret_cast<HWND>(internalWinId());
        if (!hwnd || !isVisible() || opening != m_opening)
        {
            return;
        }
        GdiFlush();
        DwmFlush();
        const BOOL reveal = FALSE;
        DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &reveal, sizeof(reveal));
    }, Qt::QueuedConnection);
}
#endif

void LibraryWindowDialog::reject()
{
    if (m_closeGuard && !m_closeGuard())
    {
        return;
    }
    QDialog::reject();
}

void LibraryWindowDialog::closeEvent(QCloseEvent *event)
{
    if (m_closeGuard && !m_closeGuard())
    {
        event->ignore();
        return;
    }
    QDialog::closeEvent(event);
}

#ifdef Q_OS_WIN
void LibraryWindowDialog::ensureWindowsFrame()
{
    // Qt can destroy the native window on close even when the dialog object is reused.
    m_frameWindow = winId();
    const auto hwnd = reinterpret_cast<HWND>(m_frameWindow);
    if (!hwnd)
    {
        return;
    }
    auto style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    style |= WS_SYSMENU | WS_THICKFRAME;
    style &= ~(WS_MINIMIZEBOX | WS_MAXIMIZEBOX);
    SetWindowLongPtrW(hwnd, GWL_STYLE, style);
    // Recalculate the custom frame while the HWND is hidden, without requesting an extra paint.
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
}

bool LibraryWindowDialog::nativeEvent(const QByteArray &eventType, void *message, qintptr *result)
{
    if (!m_customTitleBar || eventType != "windows_generic_MSG")
    {
        return QDialog::nativeEvent(eventType, message, result);
    }
    const auto msg = static_cast<const MSG *>(message);
    if (msg->message == WM_NCCALCSIZE)
    {
        auto *rect = msg->wParam
            ? &reinterpret_cast<NCCALCSIZE_PARAMS *>(msg->lParam)->rgrc[0]
            : reinterpret_cast<RECT *>(msg->lParam);
        const LONG originalTop = rect->top;
        const LRESULT defResult = DefWindowProcW(msg->hwnd, msg->message, msg->wParam, msg->lParam);
        if (defResult == 0 && !IsZoomed(msg->hwnd) && !IsIconic(msg->hwnd))
        {
            // Reclaim the visible top sizing border while keeping native left/right/bottom resize gutters.
            rect->top = originalTop;
        }
        *result = defResult;
        return true;
    }
    if (msg->message == WM_NCHITTEST && m_titleBar && m_titleBar->isVisible())
    {
        POINT client{GET_X_LPARAM(msg->lParam), GET_Y_LPARAM(msg->lParam)};
        if (ScreenToClient(msg->hwnd, &client))
        {
            RECT clientRect{};
            if (!IsZoomed(msg->hwnd) && GetClientRect(msg->hwnd, &clientRect))
            {
                const UINT dpi = GetDpiForWindow(msg->hwnd);
                const UINT effectiveDpi = dpi ? dpi : USER_DEFAULT_SCREEN_DPI;
                const int topBorder = GetSystemMetricsForDpi(SM_CYSIZEFRAME, effectiveDpi);
                const int cornerWidth = GetSystemMetricsForDpi(SM_CXSIZEFRAME, effectiveDpi)
                                      + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, effectiveDpi);
                if (client.y >= 0 && client.y < topBorder &&
                    client.x >= -cornerWidth && client.x < clientRect.right + cornerWidth)
                {
                    if (client.x < cornerWidth)
                    {
                        *result = HTTOPLEFT;
                        return true;
                    }
                    if (client.x >= clientRect.right - cornerWidth)
                    {
                        *result = HTTOPRIGHT;
                        return true;
                    }
                    *result = HTTOP;
                    return true;
                }
            }
            const QPoint local = (QPointF(client.x, client.y) / devicePixelRatioF()).toPoint();
            const QPoint barPos = m_titleBar->mapFrom(this, local);
            if (m_titleBar->rect().contains(barPos))
            {
                const bool onClose = m_closeButton && m_closeButton->isVisible() &&
                    m_closeButton->rect().contains(m_closeButton->mapFrom(this, local));
                if (!onClose)
                {
                    *result = HTCAPTION;
                    return true;
                }
            }
        }
    }
    return QDialog::nativeEvent(eventType, message, result);
}
#endif
