#include "LibraryWindowDialog.h"

#include <QCloseEvent>
#include <QGuiApplication>
#include <QShowEvent>
#include <QStyleHints>

#ifdef Q_OS_WIN
#include <qt_windows.h>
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

void LibraryWindowDialog::showEvent(QShowEvent *event)
{
#ifdef Q_OS_WIN
    if (m_customTitleBar && !m_frameConfigured)
    {
        ensureWindowsFrame();
    }
#endif
    QDialog::showEvent(event);
}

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
    m_frameConfigured = true;
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    QGuiApplication::styleHints()->setColorScheme(Qt::ColorScheme::Dark);
#endif
    const auto hwnd = reinterpret_cast<HWND>(winId());
    auto style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    style |= WS_SYSMENU | WS_THICKFRAME;
    style &= ~(WS_MINIMIZEBOX | WS_MAXIMIZEBOX);
    SetWindowLongPtrW(hwnd, GWL_STYLE, style);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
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
