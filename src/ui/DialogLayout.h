#pragma once

#include <algorithm>
#include <windows.h>

namespace winclipboardx {

inline HFONT DialogFont() {
    static const struct Font {
        HFONT handle = ::CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        ~Font() { if (handle != nullptr) ::DeleteObject(handle); }
    } font;
    return font.handle != nullptr ? font.handle : static_cast<HFONT>(::GetStockObject(DEFAULT_GUI_FONT));
}

inline void StyleDialogControls(HWND window) {
    const auto font = DialogFont();
    ::SendMessageW(window, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
    for (auto child = ::GetWindow(window, GW_CHILD); child != nullptr; child = ::GetWindow(child, GW_HWNDNEXT)) {
        ::SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
    }
}

inline LRESULT DialogControlBackground(WPARAM wParam) {
    const auto dc = reinterpret_cast<HDC>(wParam);
    ::SetTextColor(dc, ::GetSysColor(COLOR_WINDOWTEXT));
    ::SetBkColor(dc, ::GetSysColor(COLOR_WINDOW));
    return reinterpret_cast<LRESULT>(::GetSysColorBrush(COLOR_WINDOW));
}

inline void FitDialogToChildren(HWND window, HWND owner, int margin) {
    RECT content{};
    for (auto child = ::GetWindow(window, GW_CHILD); child != nullptr; child = ::GetWindow(child, GW_HWNDNEXT)) {
        RECT bounds{};
        if (::GetWindowRect(child, &bounds) == FALSE) continue;
        ::MapWindowPoints(nullptr, window, reinterpret_cast<POINT*>(&bounds), 2);
        content.right = std::max(content.right, bounds.right);
        content.bottom = std::max(content.bottom, bounds.bottom);
    }
    content.right += margin;
    content.bottom += margin;
    if (::AdjustWindowRectEx(&content, static_cast<DWORD>(::GetWindowLongPtrW(window, GWL_STYLE)), FALSE,
                             static_cast<DWORD>(::GetWindowLongPtrW(window, GWL_EXSTYLE))) == FALSE) return;

    MONITORINFO monitor{sizeof(monitor)};
    if (::GetMonitorInfoW(::MonitorFromWindow(owner != nullptr ? owner : window, MONITOR_DEFAULTTONEAREST), &monitor) == FALSE)
        return;
    RECT anchor = monitor.rcWork;
    if (owner != nullptr && ::IsWindow(owner) != FALSE) ::GetWindowRect(owner, &anchor);
    const auto width = content.right - content.left;
    const auto height = content.bottom - content.top;
    const auto x = std::clamp(anchor.left + (anchor.right - anchor.left - width) / 2,
                              monitor.rcWork.left, std::max(monitor.rcWork.left, monitor.rcWork.right - width));
    const auto y = std::clamp(anchor.top + (anchor.bottom - anchor.top - height) / 2,
                              monitor.rcWork.top, std::max(monitor.rcWork.top, monitor.rcWork.bottom - height));
    ::SetWindowPos(window, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
}

}  // namespace winclipboardx
