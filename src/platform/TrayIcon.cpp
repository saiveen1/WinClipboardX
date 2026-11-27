#include "platform/TrayIcon.h"
#include "platform/AppIcon.h"
#include "ui/UiLanguage.h"

#include <algorithm>
#include <iterator>
#include <shellapi.h>
#include <utility>

namespace winclipboardx {
namespace {

constexpr UINT kDefaultTrayIconId = 1U;

}

TrayIcon::TrayIcon(TrayIconCallbacks callbacks) : callbacks_(std::move(callbacks)) {}

bool TrayIcon::Create(HWND ownerWindow) {
    createRequest_.ownerWindow = ownerWindow;
    ownerWindow_ = ownerWindow;
    if (callbacks_.installIcon && !callbacks_.installIcon(createRequest_)) {
        ownerWindow_ = nullptr;
        isCreated_ = false;
        return false;
    }

    if (!callbacks_.installIcon && !EmitShellRequest(NIM_ADD)) {
        ownerWindow_ = nullptr;
        isCreated_ = false;
        return false;
    }

    isCreated_ = true;
    return true;
}

UINT TrayIcon::TaskbarCreatedMessage() noexcept {
    static const UINT message = ::RegisterWindowMessageW(L"TaskbarCreated");
    return message;
}

bool TrayIcon::Restore() {
    if (!isCreated_) return false;
    if (callbacks_.installIcon) return callbacks_.installIcon(createRequest_);
    // A duplicate broadcast can arrive while our icon is already installed.
    return EmitShellRequest(NIM_ADD) || EmitShellRequest(NIM_MODIFY);
}

void TrayIcon::Destroy() {
    if (isCreated_ && callbacks_.removeIcon) {
        callbacks_.removeIcon(createRequest_);
    }

    if (isCreated_ && !callbacks_.removeIcon) {
        EmitShellRequest(NIM_DELETE);
    }

    ownerWindow_ = nullptr;
    isCreated_ = false;
    createRequest_ = {};
}

bool TrayIcon::IsCreated() const noexcept {
    return isCreated_;
}

HWND TrayIcon::OwnerWindow() const noexcept {
    return ownerWindow_;
}

UINT TrayIcon::CallbackMessage() const noexcept {
    return createRequest_.callbackMessage;
}

const TrayIconMenuIds& TrayIcon::MenuIds() const noexcept {
    return createRequest_.menuIds;
}

const std::optional<TrayIconShellRequest>& TrayIcon::LastShellRequest() const noexcept {
    return lastShellRequest_;
}

std::optional<TrayCommand> TrayIcon::ResolveCommand(UINT commandId) const noexcept {
    if (commandId == createRequest_.menuIds.togglePopup) {
        return TrayCommand::TogglePopup;
    }

    if (commandId == createRequest_.menuIds.showHistory) {
        return TrayCommand::ShowHistory;
    }

    if (commandId == createRequest_.menuIds.showFavorites) {
        return TrayCommand::ShowFavorites;
    }

    if (commandId == createRequest_.menuIds.openSettings) {
        return TrayCommand::OpenSettings;
    }

    if (commandId == createRequest_.menuIds.exitApplication) {
        return TrayCommand::ExitApplication;
    }

    return std::nullopt;
}

bool TrayIcon::DispatchCommand(UINT commandId) {
    if (!isCreated_) {
        return false;
    }

    const auto command = ResolveCommand(commandId);
    if (!command.has_value()) {
        return false;
    }

    return EmitCommand(*command);
}

bool TrayIcon::HandleCallbackMessage(UINT message, LPARAM lParam) {
    if (!isCreated_ || message != createRequest_.callbackMessage) {
        return false;
    }

    switch (static_cast<UINT>(lParam)) {
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        case NIN_SELECT:
        case NIN_KEYSELECT:
            return EmitCommand(TrayCommand::TogglePopup);
        case WM_RBUTTONUP:
        case WM_CONTEXTMENU:
            return ShowContextMenu();
        default:
            return false;
    }
}

TrayIconShellRequest TrayIcon::BuildShellRequest(DWORD message) const {
    TrayIconShellRequest request;
    request.message = message;
    request.data.cbSize = sizeof(NOTIFYICONDATAW);
    request.data.hWnd = createRequest_.ownerWindow;
    request.data.uID = kDefaultTrayIconId;
    request.data.uFlags = NIF_MESSAGE | NIF_TIP | NIF_ICON;
    request.data.uCallbackMessage = createRequest_.callbackMessage;
    request.data.hIcon = LoadApplicationIcon(true);

    if (request.data.hIcon == nullptr) {
        request.data.uFlags &= ~NIF_ICON;
    }

    createRequest_.toolTip.copy(request.data.szTip, std::size(request.data.szTip) - 1U);
    request.data.szTip[std::min(createRequest_.toolTip.size(), std::size(request.data.szTip) - 1U)] = L'\0';

    return request;
}

bool TrayIcon::EmitShellRequest(DWORD message) {
    lastShellRequest_ = BuildShellRequest(message);
    if (callbacks_.shellNotifyIcon) {
        return callbacks_.shellNotifyIcon(*lastShellRequest_);
    }

    if (lastShellRequest_->data.hWnd != nullptr && ::IsWindow(lastShellRequest_->data.hWnd) != FALSE) {
        return ::Shell_NotifyIconW(message, &lastShellRequest_->data) != FALSE;
    }

    return true;
}

bool TrayIcon::EmitCommand(TrayCommand command) {
    if (callbacks_.onCommand) {
        callbacks_.onCommand(command);
    }

    return true;
}

bool TrayIcon::ShowContextMenu() {
    if (ownerWindow_ == nullptr || ::IsWindow(ownerWindow_) == FALSE) {
        return false;
    }

    const auto menu = ::CreatePopupMenu();
    if (menu == nullptr) {
        return false;
    }

    ::AppendMenuW(menu, MF_STRING, createRequest_.menuIds.togglePopup, UiText(L"Open", L"打开剪贴板"));
    ::AppendMenuW(menu, MF_STRING, createRequest_.menuIds.openSettings, UiText(L"Settings", L"设置"));
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(menu, MF_STRING, createRequest_.menuIds.exitApplication, UiText(L"Exit", L"退出"));

    POINT cursor{};
    ::GetCursorPos(&cursor);
    ::SetForegroundWindow(ownerWindow_);
    const auto command = ::TrackPopupMenu(
        menu,
        TPM_NONOTIFY | TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN,
        cursor.x,
        cursor.y,
        0,
        ownerWindow_,
        nullptr);
    ::DestroyMenu(menu);

    if (command == 0) {
        return true;
    }

    return DispatchCommand(static_cast<UINT>(command));
}

}  // namespace winclipboardx
