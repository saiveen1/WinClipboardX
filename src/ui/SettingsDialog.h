#pragma once

#include <functional>
#include <optional>
#include <string>

#include <windows.h>

#include "app/DataMaintenance.h"
#include "app/Settings.h"

namespace winclipboardx {

struct SettingsDialogState {
    std::wstring uiLanguage = L"system";
    std::wstring dataRootPath;
    std::wstring toggleHotkey;
    std::wstring historyLimitText;
    bool ignoreDuplicates = false;
    bool autoFocusSearch = false;
    bool hideAfterPaste = false;
    bool pasteToTop = false;
    bool compactListLayout = false;
    bool showListDetails = true;
    bool takeOverWinV = false;
    std::wstring windowAnchorMode;
    bool enableImagePreview = false;
    bool systemWinVDisabledByApp = false;
    bool autoHideOnFocusLoss = false;
    bool requestDatabaseExport = false;
    std::wstring exportDirectoryPath;
    HistoryClearScope historyClearScope = HistoryClearScope::None;
    bool requestImageCleanup = false;
};

struct SettingsDialogIntent {
    HWND ownerWindow = nullptr;
    SettingsDialogState initialState{};
};

struct SettingsDialogShowRequest {
    HWND ownerWindow = nullptr;
    std::wstring title = L"WinClipboardX Settings";
    SettingsDialogState initialState{};
};

struct SettingsDialogFolderPickerRequest {
    HWND ownerWindow = nullptr;
    std::wstring title = L"Choose WinClipboardX data directory";
    std::wstring initialPath;
};

struct SettingsDialogPlatformState {
    std::optional<SettingsDialogShowRequest> lastShowRequest;
    int showRequestCount = 0;
    int acceptedCount = 0;
    int cancelledCount = 0;
};

struct SettingsDialogPlatformHooks {
    std::function<bool(const SettingsDialogShowRequest&, SettingsDialogState&)> showDialog;
    std::function<std::optional<std::wstring>(const SettingsDialogFolderPickerRequest&)> pickFolder;
};

class SettingsDialog {
public:
    using ShowHandler = std::function<bool(const SettingsDialogIntent&, SettingsDialogState&)>;

    explicit SettingsDialog(ShowHandler showHandler = {},
                            SettingsDialogPlatformHooks platformHooks = {});

    bool ShowModal(HWND ownerWindow, Settings& settings);
    bool ShowModal(HWND ownerWindow, std::wstring dataRootPath, Settings& settings);

    bool HasIntent() const noexcept;
    const SettingsDialogIntent& LastIntent() const noexcept;
    bool HasAcceptedState() const noexcept;
    const SettingsDialogState& LastAcceptedState() const noexcept;
    const SettingsDialogPlatformState& PlatformState() const noexcept;

    static std::optional<std::wstring> BrowseForDataRoot(
        const SettingsDialogFolderPickerRequest& request,
        const SettingsDialogPlatformHooks& platformHooks = {});
    static SettingsDialogState StateFromSettings(const Settings& settings);
    static Settings ApplyState(const SettingsDialogState& state, const Settings& baseSettings);

private:
    ShowHandler showHandler_;
    SettingsDialogPlatformHooks platformHooks_;
    bool hasIntent_ = false;
    bool hasAcceptedState_ = false;
    SettingsDialogIntent lastIntent_{};
    SettingsDialogState lastAcceptedState_{};
    SettingsDialogPlatformState platformState_{};
};

}  // namespace winclipboardx
