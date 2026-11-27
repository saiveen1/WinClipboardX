#include "platform/HotkeyManager.h"

#include <array>
#include <cwctype>
#include <optional>
#include <string>
#include <utility>

namespace winclipboardx {
namespace {

std::wstring TrimToken(const std::wstring& token) {
    std::size_t start = 0;
    while (start < token.size() && iswspace(token[start]) != 0) {
        ++start;
    }

    std::size_t end = token.size();
    while (end > start && iswspace(token[end - 1]) != 0) {
        --end;
    }

    return token.substr(start, end - start);
}

std::wstring Uppercase(std::wstring value) {
    for (auto& ch : value) {
        ch = static_cast<wchar_t>(towupper(ch));
    }

    return value;
}

bool TryApplyModifier(const std::wstring& token, UINT& modifiers) {
    struct ModifierAlias {
        const wchar_t* name;
        UINT value;
    };

    static constexpr std::array<ModifierAlias, 8> kModifierAliases{{
        {L"CTRL", MOD_CONTROL},
        {L"CONTROL", MOD_CONTROL},
        {L"ALT", MOD_ALT},
        {L"MENU", MOD_ALT},
        {L"SHIFT", MOD_SHIFT},
        {L"WIN", MOD_WIN},
        {L"WINDOWS", MOD_WIN},
        {L"CMD", MOD_WIN},
    }};

    for (const auto& alias : kModifierAliases) {
        if (token != alias.name) {
            continue;
        }

        if ((modifiers & alias.value) != 0U) {
            return false;
        }

        modifiers |= alias.value;
        return true;
    }

    return false;
}

bool TryParseNamedVirtualKey(const std::wstring& token, UINT& virtualKey) {
    struct NamedVirtualKey {
        const wchar_t* name;
        UINT value;
        const wchar_t* label;
    };

    static constexpr std::array<NamedVirtualKey, 17> kNamedKeys{{
        {L"TAB", VK_TAB, L"Tab"},
        {L"SPACE", VK_SPACE, L"Space"},
        {L"ENTER", VK_RETURN, L"Enter"},
        {L"RETURN", VK_RETURN, L"Enter"},
        {L"ESC", VK_ESCAPE, L"Escape"},
        {L"ESCAPE", VK_ESCAPE, L"Escape"},
        {L"INSERT", VK_INSERT, L"Insert"},
        {L"INS", VK_INSERT, L"Insert"},
        {L"DELETE", VK_DELETE, L"Delete"},
        {L"DEL", VK_DELETE, L"Delete"},
        {L"LEFT", VK_LEFT, L"Left"},
        {L"RIGHT", VK_RIGHT, L"Right"},
        {L"UP", VK_UP, L"Up"},
        {L"DOWN", VK_DOWN, L"Down"},
        {L"HOME", VK_HOME, L"Home"},
        {L"END", VK_END, L"End"},
        {L"PAGEUP", VK_PRIOR, L"PageUp"},
    }};

    for (const auto& namedKey : kNamedKeys) {
        if (token == namedKey.name) {
            virtualKey = namedKey.value;
            return true;
        }
    }

    if (token == L"PAGEDOWN" || token == L"PGDN") {
        virtualKey = VK_NEXT;
        return true;
    }

    if (token == L"PGUP") {
        virtualKey = VK_PRIOR;
        return true;
    }

    return false;
}

bool TryParseVirtualKey(const std::wstring& token, UINT& virtualKey) {
    if (token.size() == 1) {
        const auto upper = static_cast<wchar_t>(towupper(token[0]));
        if ((upper >= L'A' && upper <= L'Z') || (upper >= L'0' && upper <= L'9')) {
            virtualKey = static_cast<UINT>(upper);
            return true;
        }
    }

    if (token.size() >= 2 && token[0] == L'F') {
        int value = 0;
        for (std::size_t index = 1; index < token.size(); ++index) {
            const auto digit = token[index];
            if (digit < L'0' || digit > L'9') {
                return false;
            }

            value = (value * 10) + static_cast<int>(digit - L'0');
        }

        if (value >= 1 && value <= 24) {
            virtualKey = static_cast<UINT>(VK_F1 + (value - 1));
            return true;
        }
    }

    return false;
}

std::wstring FormatVirtualKeyLabel(UINT virtualKey) {
    if (virtualKey >= static_cast<UINT>(L'A') && virtualKey <= static_cast<UINT>(L'Z')) {
        return std::wstring(1, static_cast<wchar_t>(virtualKey));
    }

    if (virtualKey >= static_cast<UINT>(L'0') && virtualKey <= static_cast<UINT>(L'9')) {
        return std::wstring(1, static_cast<wchar_t>(virtualKey));
    }

    if (virtualKey >= VK_F1 && virtualKey <= VK_F24) {
        return L"F" + std::to_wstring((virtualKey - VK_F1) + 1U);
    }

    switch (virtualKey) {
        case VK_TAB:
            return L"Tab";
        case VK_SPACE:
            return L"Space";
        case VK_RETURN:
            return L"Enter";
        case VK_ESCAPE:
            return L"Escape";
        case VK_INSERT:
            return L"Insert";
        case VK_DELETE:
            return L"Delete";
        case VK_LEFT:
            return L"Left";
        case VK_RIGHT:
            return L"Right";
        case VK_UP:
            return L"Up";
        case VK_DOWN:
            return L"Down";
        case VK_HOME:
            return L"Home";
        case VK_END:
            return L"End";
        case VK_PRIOR:
            return L"PageUp";
        case VK_NEXT:
            return L"PageDown";
        default:
            return std::to_wstring(virtualKey);
    }
}

std::wstring BuildCanonicalHotkeyText(UINT modifiers, UINT virtualKey) {
    std::wstring canonical;

    const auto appendToken = [&canonical](const wchar_t* token) {
        if (!canonical.empty()) {
            canonical += L"+";
        }

        canonical += token;
    };

    if ((modifiers & MOD_CONTROL) != 0U) {
        appendToken(L"Ctrl");
    }

    if ((modifiers & MOD_ALT) != 0U) {
        appendToken(L"Alt");
    }

    if ((modifiers & MOD_SHIFT) != 0U) {
        appendToken(L"Shift");
    }

    if ((modifiers & MOD_WIN) != 0U) {
        appendToken(L"Win");
    }

    const auto virtualKeyLabel = FormatVirtualKeyLabel(virtualKey);
    if (!virtualKeyLabel.empty()) {
        if (!canonical.empty()) {
            canonical += L"+";
        }

        canonical += virtualKeyLabel;
    }

    return canonical;
}

}  // namespace

HotkeyManager::HotkeyManager(HotkeyManagerCallbacks callbacks) : callbacks_(std::move(callbacks)) {}

bool HotkeyManager::RegisterToggleHotkey(HWND ownerWindow, int id, const std::wstring& hotkeyText) {
    const auto parsed = ParseHotkeyForTest(ownerWindow, id, hotkeyText);
    hasRegistrationAttempt_ = parsed.has_value();
    lastRegistrationAttempt_ = parsed.value_or(HotkeyRegistration{});
    hasUnregistrationRequest_ = false;
    lastUnregistrationRequest_ = {};
    if (!parsed.has_value()) {
        hasRegistration_ = false;
        lastRegistration_ = {};
        return false;
    }

    if (callbacks_.registerHotkeyRequest) {
        if (!callbacks_.registerHotkeyRequest(*parsed)) {
            hasRegistration_ = false;
            lastRegistration_ = {};
            return false;
        }
    } else if (callbacks_.registerHotkey) {
        if (!callbacks_.registerHotkey(ownerWindow, id, parsed->modifiers, parsed->virtualKey)) {
            hasRegistration_ = false;
            lastRegistration_ = {};
            return false;
        }
    } else if (ownerWindow != nullptr && ::IsWindow(ownerWindow) != FALSE &&
               ::RegisterHotKey(ownerWindow, id, parsed->modifiers, parsed->virtualKey) == FALSE) {
        hasRegistration_ = false;
        lastRegistration_ = {};
        return false;
    }

    hasRegistration_ = true;
    lastRegistration_ = *parsed;
    return true;
}

void HotkeyManager::Unregister(HWND ownerWindow, int id) {
    if (!hasRegistration_) {
        return;
    }

    if (lastRegistration_.ownerWindow == ownerWindow && lastRegistration_.id == id) {
        hasUnregistrationRequest_ = true;
        lastUnregistrationRequest_ = lastRegistration_;
        if (callbacks_.unregisterHotkeyRequest) {
            callbacks_.unregisterHotkeyRequest(lastRegistration_);
        } else if (callbacks_.unregisterHotkey) {
            callbacks_.unregisterHotkey(ownerWindow, id);
        } else if (ownerWindow != nullptr && ::IsWindow(ownerWindow) != FALSE) {
            ::UnregisterHotKey(ownerWindow, id);
        }

        hasRegistration_ = false;
        lastRegistration_ = {};
    }
}

bool HotkeyManager::HasRegistration() const noexcept {
    return hasRegistration_;
}

bool HotkeyManager::HasRegistrationAttempt() const noexcept {
    return hasRegistrationAttempt_;
}

bool HotkeyManager::HasUnregistrationRequest() const noexcept {
    return hasUnregistrationRequest_;
}

const HotkeyRegistration& HotkeyManager::LastRegistration() const noexcept {
    return lastRegistration_;
}

const HotkeyRegistration& HotkeyManager::LastRegistrationAttempt() const noexcept {
    return lastRegistrationAttempt_;
}

const HotkeyRegistration& HotkeyManager::LastUnregistrationRequest() const noexcept {
    return lastUnregistrationRequest_;
}

std::optional<HotkeyRegistration> HotkeyManager::ParseHotkeyForTest(HWND ownerWindow, int id,
                                                                    const std::wstring& hotkeyText) {
    HotkeyRegistration registration;
    registration.ownerWindow = ownerWindow;
    registration.id = id;
    registration.hotkeyText = hotkeyText;

    std::size_t tokenStart = 0;
    bool hasVirtualKey = false;

    while (tokenStart <= hotkeyText.size()) {
        const auto separator = hotkeyText.find(L'+', tokenStart);
        const auto rawToken = hotkeyText.substr(
            tokenStart, separator == std::wstring::npos ? std::wstring::npos : separator - tokenStart);
        const auto token = Uppercase(TrimToken(rawToken));
        if (token.empty()) {
            return std::nullopt;
        }

        if (TryApplyModifier(token, registration.modifiers)) {
            // Modifier consumed.
        } else {
            if (hasVirtualKey) {
                return std::nullopt;
            }

            if (!TryParseNamedVirtualKey(token, registration.virtualKey) &&
                !TryParseVirtualKey(token, registration.virtualKey)) {
                return std::nullopt;
            }

            hasVirtualKey = true;
        }

        if (separator == std::wstring::npos) {
            break;
        }

        tokenStart = separator + 1;
    }

    if (!hasVirtualKey) {
        return std::nullopt;
    }

    registration.canonicalHotkeyText =
        BuildCanonicalHotkeyText(registration.modifiers, registration.virtualKey);
    return registration;
}

}  // namespace winclipboardx
