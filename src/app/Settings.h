#pragma once

#include <filesystem>
#include <string>

namespace winclipboardx {

struct Settings {
    std::wstring toggleHotkey;
    bool ignoreDuplicates;
    unsigned int historyLimit;
    bool autoFocusSearch;
    bool hideAfterPaste;
    bool pasteToTop;
    bool compactListLayout;
    bool showListDetails;
    int windowWidth;
    int windowHeight;
    std::wstring windowAnchorMode;
    bool enableImagePreview;
    bool systemWinVDisabledByApp;
    bool autoHideOnFocusLoss;
    std::wstring uiLanguage = L"system";

    static Settings Defaults();
    static Settings LoadFromFile(const std::filesystem::path& filePath);
    static Settings LoadFromFile(const std::filesystem::path& filePath, const Settings& baseSettings);
    static bool IsWinVHotkey(const std::wstring& hotkey);

    bool SaveToFile(const std::filesystem::path& filePath) const;
};

}  // namespace winclipboardx
