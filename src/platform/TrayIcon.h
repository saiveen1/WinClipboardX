#pragma once

#include <functional>
#include <optional>
#include <string>

#include <windows.h>
#include <shellapi.h>

namespace winclipboardx {

enum class TrayCommand {
    TogglePopup,
    ShowHistory,
    ShowFavorites,
    OpenSettings,
    ExitApplication,
};

struct TrayIconMenuIds {
    UINT togglePopup = 0x4100;
    UINT showHistory = 0x4101;
    UINT showFavorites = 0x4102;
    UINT openSettings = 0x4103;
    UINT exitApplication = 0x4104;
};

struct TrayIconCreateRequest {
    HWND ownerWindow = nullptr;
    UINT callbackMessage = WM_APP + 1;
    std::wstring toolTip = L"WinClipboardX";
    TrayIconMenuIds menuIds{};
};

struct TrayIconShellRequest {
    DWORD message = 0;
    NOTIFYICONDATAW data{};
};

struct TrayIconCallbacks {
    std::function<bool(const TrayIconCreateRequest&)> installIcon;
    std::function<void(const TrayIconCreateRequest&)> removeIcon;
    std::function<bool(const TrayIconShellRequest&)> shellNotifyIcon;
    std::function<void(TrayCommand)> onCommand;
};

class TrayIcon {
public:
    explicit TrayIcon(TrayIconCallbacks callbacks = {});

    bool Create(HWND ownerWindow);
    bool Restore();
    void Destroy();
    static UINT TaskbarCreatedMessage() noexcept;

    bool IsCreated() const noexcept;
    HWND OwnerWindow() const noexcept;
    UINT CallbackMessage() const noexcept;
    const TrayIconMenuIds& MenuIds() const noexcept;
    const std::optional<TrayIconShellRequest>& LastShellRequest() const noexcept;

    std::optional<TrayCommand> ResolveCommand(UINT commandId) const noexcept;
    bool DispatchCommand(UINT commandId);
    bool HandleCallbackMessage(UINT message, LPARAM lParam);

private:
    TrayIconShellRequest BuildShellRequest(DWORD message) const;
    bool EmitShellRequest(DWORD message);
    bool EmitCommand(TrayCommand command);
    bool ShowContextMenu();

    TrayIconCallbacks callbacks_;
    TrayIconCreateRequest createRequest_{};
    std::optional<TrayIconShellRequest> lastShellRequest_;
    bool isCreated_ = false;
    HWND ownerWindow_ = nullptr;
};

}  // namespace winclipboardx
