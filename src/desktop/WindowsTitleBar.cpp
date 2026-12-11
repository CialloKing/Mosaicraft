#include "MainWindow.h"

#include <QGuiApplication>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QMenuBar>
#include <QStyleHints>
#include <QToolButton>
#include <QWindow>
#include <qt_windows.h>
#include <windowsx.h>

void MainWindow::setupWindowsTitleBar()
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    QGuiApplication::styleHints()->setColorScheme(Qt::ColorScheme::Dark);
#endif
    // Keep the native sizing frame. The menu and its controls occupy a single client row.
    setWindowFlags(Qt::Window | Qt::CustomizeWindowHint);
    const auto hwnd = reinterpret_cast<HWND>(winId());
    const auto style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    SetWindowLongPtrW(hwnd, GWL_STYLE, style | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);

    auto icon = new QLabel(menuBar());
    icon->setFixedWidth(30);
    icon->setAlignment(Qt::AlignCenter);
    icon->setAttribute(Qt::WA_TransparentForMouseEvents);
    icon->setPixmap(windowIcon().pixmap(QSize(20, 20), icon->devicePixelRatioF()));
    menuBar()->setCornerWidget(icon, Qt::TopLeftCorner);

    auto controls = new QWidget(menuBar());
    controls->setObjectName(QStringLiteral("captionControls"));
    auto layout = new QHBoxLayout(controls);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    const auto addButton = [&](const QString &label, QChar glyph) {
        auto button = new QToolButton(controls);
        button->setText(glyph);
        button->setAccessibleName(label);
        button->setToolTip(label);
        button->setFocusPolicy(Qt::NoFocus);
        button->setFixedSize(46, 26);
        layout->addWidget(button);
        return button;
    };
    auto minimize = addButton(tr("最小化"), QChar(0xe921));
    auto maximize = addButton(tr("最大化"), QChar(0xe922));
    auto closeButton = addButton(tr("关闭"), QChar(0xe8bb));
    closeButton->setObjectName(QStringLiteral("captionClose"));
    menuBar()->setCornerWidget(controls);
    connect(minimize, &QToolButton::clicked, this, &QWidget::showMinimized);
    connect(maximize, &QToolButton::clicked, this, [this] {
        if (isMaximized()) showNormal();
        else showMaximized();
    });
    connect(closeButton, &QToolButton::clicked, this, &QWidget::close);
    connect(windowHandle(), &QWindow::windowStateChanged, this, [this, maximize](Qt::WindowState state) {
        const bool maximized = state == Qt::WindowMaximized;
        const auto label = maximized ? tr("还原") : tr("最大化");
        maximize->setText(QChar(maximized ? 0xe923 : 0xe922));
        maximize->setAccessibleName(label);
        maximize->setToolTip(label);
    });
}

bool MainWindow::nativeEvent(const QByteArray &eventType, void *message, qintptr *result)
{
    if (eventType != "windows_generic_MSG") {
        return QMainWindow::nativeEvent(eventType, message, result);
    }
    const auto msg = static_cast<const MSG *>(message);
    if (msg->message == WM_NCCALCSIZE) {
        auto *rect = msg->wParam
            ? &reinterpret_cast<NCCALCSIZE_PARAMS *>(msg->lParam)->rgrc[0]
            : reinterpret_cast<RECT *>(msg->lParam);
        const LONG originalTop = rect->top;
        const LRESULT defResult = DefWindowProcW(msg->hwnd, msg->message, msg->wParam, msg->lParam);
        if (defResult == 0 && !IsZoomed(msg->hwnd) && !IsIconic(msg->hwnd)) {
            // Reclaim the visible top sizing border while keeping native left/right/bottom resize gutters.
            rect->top = originalTop;
        }
        *result = defResult;
        return true;
    }
    if (msg->message == WM_NCHITTEST && menuWidget()) {
        POINT client{GET_X_LPARAM(msg->lParam), GET_Y_LPARAM(msg->lParam)};
        if (ScreenToClient(msg->hwnd, &client)) {
            RECT clientRect{};
            if (!IsZoomed(msg->hwnd) && GetClientRect(msg->hwnd, &clientRect)) {
                const UINT dpi = GetDpiForWindow(msg->hwnd);
                const UINT effectiveDpi = dpi ? dpi : USER_DEFAULT_SCREEN_DPI;
                const int topBorder = GetSystemMetricsForDpi(SM_CYSIZEFRAME, effectiveDpi);
                const int cornerWidth = GetSystemMetricsForDpi(SM_CXSIZEFRAME, effectiveDpi)
                                      + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, effectiveDpi);
                if (client.y >= 0 && client.y < topBorder &&
                    client.x >= -cornerWidth && client.x < clientRect.right + cornerWidth) {
                    if (client.x < cornerWidth) {
                        *result = HTTOPLEFT;
                        return true;
                    }
                    if (client.x >= clientRect.right - cornerWidth) {
                        *result = HTTOPRIGHT;
                        return true;
                    }
                    *result = HTTOP;
                    return true;
                }
            }
            const QPoint local = (QPointF(client.x, client.y) / devicePixelRatioF()).toPoint();
            const auto bar = menuBar();
            const auto pos = bar->mapFrom(this, local);
            if (bar->rect().contains(pos) && !bar->actionAt(pos) && !bar->childAt(pos)) {
                *result = HTCAPTION;
                return true;
            }
        }
    }
    return QMainWindow::nativeEvent(eventType, message, result);
}
