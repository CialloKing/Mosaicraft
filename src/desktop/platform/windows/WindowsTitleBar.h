#pragma once

#include <QtTypes>
#include <qt_windows.h>

inline bool handleWindowsTitleBarFrame(const MSG &message, qintptr *result)
{
    if (message.message == WM_NCACTIVATE && !IsIconic(message.hwnd))
    {
        // Qt paints the title bar. Preserve native activation without repainting the overlapping frame.
        *result = DefWindowProcW(message.hwnd, message.message, message.wParam, -1);
        return true;
    }
    if (message.message == WM_NCCALCSIZE)
    {
        auto *rect = message.wParam
            ? &reinterpret_cast<NCCALCSIZE_PARAMS *>(message.lParam)->rgrc[0]
            : reinterpret_cast<RECT *>(message.lParam);
        const LONG originalTop = rect->top;
        *result = DefWindowProcW(message.hwnd, message.message, message.wParam, message.lParam);
        if (*result == 0 && !IsZoomed(message.hwnd) && !IsIconic(message.hwnd))
        {
            // Leave the other native sizing borders in place while Qt paints the top edge.
            rect->top = originalTop;
        }
        return true;
    }
    return false;
}
