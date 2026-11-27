#include "app/Settings.h"
#include "ui/UiLanguage.h"

#include <codecvt>
#include <filesystem>
#include <fstream>
#include <limits>
#include <locale>
#include <string>
#include <algorithm>
#include <atomic>
#include <cwctype>
#include <windows.h>

#include <nlohmann/json.hpp>

namespace winclipboardx {
namespace {

using json = nlohmann::json;

std::wstring FromUtf8(const std::string& value) {
    std::wstring_convert<std::codecvt_utf8_utf16<wchar_t>> converter;
    return converter.from_bytes(value);
}

std::string ToUtf8(const std::wstring& value) {
    std::wstring_convert<std::codecvt_utf8_utf16<wchar_t>> converter;
    return converter.to_bytes(value);
}

void ApplyString(const json& data, const char* key, std::wstring& target) {
    const auto it = data.find(key);
    if (it == data.end() || !it->is_string()) {
        return;
    }

    try {
        target = FromUtf8(it->get<std::string>());
    } catch (...) {
    }
}

void ApplyStringCompat(const json& data, const char* primaryKey, const char* legacyKey, std::wstring& target) {
    if (const auto it = data.find(primaryKey); it != data.end()) {
        ApplyString(data, primaryKey, target);
        return;
    }

    ApplyString(data, legacyKey, target);
}

void ApplyBool(const json& data, const char* key, bool& target) {
    const auto it = data.find(key);
    if (it != data.end() && it->is_boolean()) {
        target = it->get<bool>();
    }
}

void ApplyBoolCompat(const json& data, const char* primaryKey, const char* legacyKey, bool& target) {
    if (const auto it = data.find(primaryKey); it != data.end()) {
        ApplyBool(data, primaryKey, target);
        return;
    }

    ApplyBool(data, legacyKey, target);
}

void ApplyUnsigned(const json& data, const char* key, unsigned int& target) {
    const auto it = data.find(key);
    if (it == data.end()) {
        return;
    }

    try {
        if (it->is_number_unsigned()) {
            const auto value = it->get<std::uint64_t>();
            if (value <= std::numeric_limits<unsigned int>::max()) {
                target = static_cast<unsigned int>(value);
            }
            return;
        }

        if (it->is_number_integer()) {
            const auto value = it->get<long long>();
            if (value >= 0 && static_cast<unsigned long long>(value) <=
                                  std::numeric_limits<unsigned int>::max()) {
                target = static_cast<unsigned int>(value);
            }
        }
    } catch (...) {
    }
}

void ApplyUnsignedCompat(const json& data, const char* primaryKey, const char* legacyKey, unsigned int& target) {
    if (const auto it = data.find(primaryKey); it != data.end()) {
        ApplyUnsigned(data, primaryKey, target);
        return;
    }

    ApplyUnsigned(data, legacyKey, target);
}

void ApplyInt(const json& data, const char* key, int& target) {
    const auto it = data.find(key);
    if (it == data.end() || !it->is_number_integer()) {
        return;
    }

    try {
        const auto value = it->get<long long>();
        if (value >= std::numeric_limits<int>::min() &&
            value <= std::numeric_limits<int>::max()) {
            target = static_cast<int>(value);
        }
    } catch (...) {
    }
}

void ApplyIntCompat(const json& data, const char* primaryKey, const char* legacyKey, int& target) {
    if (const auto it = data.find(primaryKey); it != data.end()) {
        ApplyInt(data, primaryKey, target);
        return;
    }

    ApplyInt(data, legacyKey, target);
}

std::wstring CanonicalizeHotkey(std::wstring hotkey) {
    hotkey.erase(
        std::remove_if(
            hotkey.begin(),
            hotkey.end(),
            [](const wchar_t ch) { return std::iswspace(ch) != 0; }),
        hotkey.end());
    std::transform(
        hotkey.begin(),
        hotkey.end(),
        hotkey.begin(),
        [](const wchar_t ch) { return static_cast<wchar_t>(std::towupper(ch)); });
    return hotkey;
}

Settings LoadFromJson(const json& data, const Settings& baseSettings) {
    Settings settings = baseSettings;
    if (!data.is_object()) {
        return settings;
    }

    ApplyStringCompat(data, "toggle_hotkey", "toggleHotkey", settings.toggleHotkey);
    ApplyBoolCompat(data, "ignore_duplicates", "ignoreDuplicates", settings.ignoreDuplicates);
    ApplyUnsignedCompat(data, "history_limit", "historyLimit", settings.historyLimit);
    ApplyBoolCompat(data, "auto_focus_search", "autoFocusSearch", settings.autoFocusSearch);
    ApplyBoolCompat(data, "hide_after_paste", "hideAfterPaste", settings.hideAfterPaste);
    ApplyBoolCompat(data, "paste_to_top", "pasteToTop", settings.pasteToTop);
    ApplyBoolCompat(data, "compact_list_layout", "compactListLayout", settings.compactListLayout);
    ApplyBoolCompat(data, "show_list_details", "showListDetails", settings.showListDetails);
    ApplyIntCompat(data, "window_width", "windowWidth", settings.windowWidth);
    ApplyIntCompat(data, "window_height", "windowHeight", settings.windowHeight);
    ApplyStringCompat(data, "window_anchor_mode", "windowAnchorMode", settings.windowAnchorMode);
    ApplyBoolCompat(data, "enable_image_preview", "enableImagePreview", settings.enableImagePreview);
    ApplyBoolCompat(
        data,
        "system_win_v_disabled_by_app",
        "systemWinVDisabledByApp",
        settings.systemWinVDisabledByApp);
    ApplyBoolCompat(data, "auto_hide_on_focus_loss", "autoHideOnFocusLoss", settings.autoHideOnFocusLoss);
    ApplyStringCompat(data, "ui_language", "uiLanguage", settings.uiLanguage);
    settings.uiLanguage = NormalizeUiLanguage(settings.uiLanguage);
    return settings;
}

json SaveToJson(const Settings& settings) {
    return json{
        {"toggle_hotkey", ToUtf8(settings.toggleHotkey)},
        {"ignore_duplicates", settings.ignoreDuplicates},
        {"history_limit", settings.historyLimit},
        {"auto_focus_search", settings.autoFocusSearch},
        {"hide_after_paste", settings.hideAfterPaste},
        {"paste_to_top", settings.pasteToTop},
        {"compact_list_layout", settings.compactListLayout},
        {"show_list_details", settings.showListDetails},
        {"window_width", settings.windowWidth},
        {"window_height", settings.windowHeight},
        {"window_anchor_mode", ToUtf8(settings.windowAnchorMode)},
        {"enable_image_preview", settings.enableImagePreview},
        {"system_win_v_disabled_by_app", settings.systemWinVDisabledByApp},
        {"auto_hide_on_focus_loss", settings.autoHideOnFocusLoss},
        {"ui_language", ToUtf8(NormalizeUiLanguage(settings.uiLanguage))},
    };
}

}  // namespace

Settings Settings::Defaults() {
    return Settings{
        L"Win+V",
        true,
        0U,
        false,
        true,
        true,
        false,
        true,
        420,
        640,
        L"bottom_right",
        true,
        false,
        true,
    };
}

Settings Settings::LoadFromFile(const std::filesystem::path& filePath) {
    return LoadFromFile(filePath, Defaults());
}

Settings Settings::LoadFromFile(const std::filesystem::path& filePath, const Settings& baseSettings) {
    std::ifstream input(filePath, std::ios::binary);
    if (!input.is_open()) {
        return baseSettings;
    }

    try {
        const auto data = json::parse(input, nullptr, true, true);
        return LoadFromJson(data, baseSettings);
    } catch (...) {
        return baseSettings;
    }
}

bool Settings::SaveToFile(const std::filesystem::path& filePath) const {
    std::filesystem::path temporaryPath;
    try {
        const auto serialized = SaveToJson(*this).dump(2);
        const auto parentPath = filePath.parent_path();
        if (!parentPath.empty()) {
            std::filesystem::create_directories(parentPath);
        }

        static std::atomic<unsigned long long> nextSaveId{0};
        temporaryPath = filePath;
        temporaryPath += L".tmp-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
            std::to_wstring(nextSaveId.fetch_add(1, std::memory_order_relaxed));
        std::ofstream output(temporaryPath, std::ios::binary | std::ios::trunc);
        if (!output.is_open()) {
            return false;
        }

        output << serialized;
        output.flush();
        output.close();
        const auto saved = output.good() && ::MoveFileExW(temporaryPath.c_str(), filePath.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
        std::error_code error;
        std::filesystem::remove(temporaryPath, error);
        return saved;
    } catch (...) {
        if (!temporaryPath.empty()) {
            std::error_code error;
            std::filesystem::remove(temporaryPath, error);
        }
        return false;
    }
}

bool Settings::IsWinVHotkey(const std::wstring& hotkey) {
    return CanonicalizeHotkey(hotkey) == L"WIN+V";
}

}  // namespace winclipboardx
