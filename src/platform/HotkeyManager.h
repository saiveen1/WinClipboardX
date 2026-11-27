#pragma once

#include <functional>
#include <optional>
#include <string>

#include <windows.h>

namespace winclipboardx {

struct HotkeyRegistration {
    HWND ownerWindow = nullptr;
    int id = 0;
    UINT modifiers = 0;
    UINT virtualKey = 0;
    std::wstring hotkeyText;
    std::wstring canonicalHotkeyText;
};

struct HotkeyManagerCallbacks {
    std::function<bool(const HotkeyRegistration&)> registerHotkeyRequest;
    std::function<void(const HotkeyRegistration&)> unregisterHotkeyRequest;
    std::function<bool(HWND, int, UINT, UINT)> registerHotkey;
    std::function<void(HWND, int)> unregisterHotkey;
};

class HotkeyManager {
public:
    explicit HotkeyManager(HotkeyManagerCallbacks callbacks = {});

    bool RegisterToggleHotkey(HWND ownerWindow, int id, const std::wstring& hotkeyText);
    void Unregister(HWND ownerWindow, int id);

    bool HasRegistration() const noexcept;
    bool HasRegistrationAttempt() const noexcept;
    bool HasUnregistrationRequest() const noexcept;
    const HotkeyRegistration& LastRegistration() const noexcept;
    const HotkeyRegistration& LastRegistrationAttempt() const noexcept;
    const HotkeyRegistration& LastUnregistrationRequest() const noexcept;

    static std::optional<HotkeyRegistration> ParseHotkeyForTest(HWND ownerWindow, int id,
                                                                const std::wstring& hotkeyText);

private:
    HotkeyManagerCallbacks callbacks_;
    bool hasRegistration_ = false;
    bool hasRegistrationAttempt_ = false;
    bool hasUnregistrationRequest_ = false;
    HotkeyRegistration lastRegistration_{};
    HotkeyRegistration lastRegistrationAttempt_{};
    HotkeyRegistration lastUnregistrationRequest_{};
};

}  // namespace winclipboardx
