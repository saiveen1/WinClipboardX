#include <doctest/doctest.h>

#include "app/Settings.h"
#include "ui/SettingsDialog.h"
#include "ui/UiLanguage.h"

TEST_CASE("settings dialog state reflects managed settings fields") {
    winclipboardx::Settings settings = winclipboardx::Settings::Defaults();
    settings.toggleHotkey = L"Ctrl+Shift+V";
    settings.ignoreDuplicates = false;
    settings.historyLimit = 42U;
    settings.autoFocusSearch = true;
    settings.hideAfterPaste = false;
    settings.pasteToTop = false;
    settings.compactListLayout = true;
    settings.showListDetails = false;
    settings.windowAnchorMode = L"top_left";
    settings.enableImagePreview = false;
    settings.systemWinVDisabledByApp = true;
    settings.autoHideOnFocusLoss = false;
    settings.uiLanguage = L"zh-CN";

    const auto state = winclipboardx::SettingsDialog::StateFromSettings(settings);

    CHECK(state.toggleHotkey == L"Ctrl+Shift+V");
    CHECK(state.historyLimitText == L"42");
    CHECK(state.ignoreDuplicates == false);
    CHECK(state.autoFocusSearch == true);
    CHECK(state.hideAfterPaste == false);
    CHECK(state.pasteToTop == false);
    CHECK(state.compactListLayout == true);
    CHECK(state.showListDetails == false);
    CHECK(state.takeOverWinV == false);
    CHECK(state.windowAnchorMode == L"top_left");
    CHECK(state.enableImagePreview == false);
    CHECK(state.systemWinVDisabledByApp == true);
    CHECK(state.autoHideOnFocusLoss == false);
    CHECK(state.uiLanguage == L"zh-CN");
    CHECK(state.requestDatabaseExport == false);
    CHECK(state.exportDirectoryPath.empty());
    CHECK(state.historyClearScope == winclipboardx::HistoryClearScope::None);
    CHECK(state.requestImageCleanup == false);
    CHECK(state.dataRootPath.empty());
}

TEST_CASE("settings dialog apply state updates managed fields and preserves window sizing") {
    winclipboardx::Settings baseSettings = winclipboardx::Settings::Defaults();
    baseSettings.windowWidth = 777;
    baseSettings.windowHeight = 888;
    baseSettings.systemWinVDisabledByApp = true;

    winclipboardx::SettingsDialogState state;
    state.toggleHotkey = L"Alt+V";
    state.historyLimitText = L"128";
    state.ignoreDuplicates = false;
    state.autoFocusSearch = true;
    state.hideAfterPaste = false;
    state.pasteToTop = false;
    state.compactListLayout = true;
    state.showListDetails = false;
    state.takeOverWinV = true;
    state.windowAnchorMode = L"bottom_left";
    state.enableImagePreview = false;
    state.systemWinVDisabledByApp = false;
    state.autoHideOnFocusLoss = false;
    state.uiLanguage = L"en";

    const auto updated = winclipboardx::SettingsDialog::ApplyState(state, baseSettings);

    CHECK(updated.toggleHotkey == L"Win+V");
    CHECK(updated.historyLimit == 128U);
    CHECK(updated.ignoreDuplicates == false);
    CHECK(updated.autoFocusSearch == true);
    CHECK(updated.hideAfterPaste == false);
    CHECK(updated.pasteToTop == false);
    CHECK(updated.compactListLayout == true);
    CHECK(updated.showListDetails == false);
    CHECK(updated.windowAnchorMode == L"bottom_left");
    CHECK(updated.enableImagePreview == false);
    CHECK(updated.systemWinVDisabledByApp == false);
    CHECK(updated.autoHideOnFocusLoss == false);
    CHECK(updated.uiLanguage == L"en");
    CHECK(updated.windowWidth == 777);
    CHECK(updated.windowHeight == 888);
}

TEST_CASE("settings dialog keeps the previous history limit when edit text is invalid") {
    winclipboardx::Settings baseSettings = winclipboardx::Settings::Defaults();
    baseSettings.historyLimit = 23U;

    winclipboardx::SettingsDialogState state = winclipboardx::SettingsDialog::StateFromSettings(baseSettings);
    state.historyLimitText = L"  invalid  ";

    const auto updated = winclipboardx::SettingsDialog::ApplyState(state, baseSettings);

    CHECK(updated.historyLimit == 23U);
}

TEST_CASE("settings dialog keeps the previous hotkey when the edit text is blank") {
    winclipboardx::Settings baseSettings = winclipboardx::Settings::Defaults();
    baseSettings.toggleHotkey = L"Ctrl+Alt+V";

    winclipboardx::SettingsDialogState state = winclipboardx::SettingsDialog::StateFromSettings(baseSettings);
    state.toggleHotkey = L"   ";

    const auto updated = winclipboardx::SettingsDialog::ApplyState(state, baseSettings);

    CHECK(updated.toggleHotkey == L"Ctrl+Alt+V");
}

TEST_CASE("settings dialog records the modal intent without launching a native window") {
    winclipboardx::Settings settings = winclipboardx::Settings::Defaults();
    settings.toggleHotkey = L"Win+Shift+V";
    settings.historyLimit = 9U;

    winclipboardx::SettingsDialog dialog;
    const auto ownerWindow = reinterpret_cast<HWND>(0x4444);

    CHECK(dialog.ShowModal(ownerWindow, settings) == false);
    CHECK(dialog.HasIntent() == true);
    CHECK(dialog.LastIntent().ownerWindow == ownerWindow);
    CHECK(dialog.LastIntent().initialState.toggleHotkey == L"Win+Shift+V");
    CHECK(dialog.LastIntent().initialState.historyLimitText == L"9");
    REQUIRE(dialog.PlatformState().lastShowRequest.has_value());
    CHECK(dialog.PlatformState().lastShowRequest->ownerWindow == ownerWindow);
    CHECK(dialog.PlatformState().lastShowRequest->title == winclipboardx::UiText(L"WinClipboardX Settings", L"WinClipboardX 设置"));
    CHECK(dialog.PlatformState().showRequestCount == 1);
    CHECK(dialog.PlatformState().acceptedCount == 0);
    CHECK(dialog.PlatformState().cancelledCount == 1);
    CHECK(settings.toggleHotkey == L"Win+Shift+V");
    CHECK(settings.historyLimit == 9U);
}

TEST_CASE("settings dialog applies accepted presenter state without touching unrelated fields") {
    winclipboardx::Settings settings = winclipboardx::Settings::Defaults();
    settings.windowWidth = 501;
    settings.windowHeight = 777;

    bool presenterCalled = false;
    const auto ownerWindow = reinterpret_cast<HWND>(0x5151);
    winclipboardx::SettingsDialog dialog(
        [&presenterCalled, ownerWindow](const winclipboardx::SettingsDialogIntent& intent,
                                        winclipboardx::SettingsDialogState& state) {
            presenterCalled = true;
            CHECK(intent.ownerWindow == ownerWindow);
            CHECK(intent.initialState.toggleHotkey == L"Win+V");
            state.toggleHotkey = L"Alt+V";
            state.historyLimitText = L"64";
            state.ignoreDuplicates = false;
            state.autoFocusSearch = true;
            state.hideAfterPaste = false;
            state.pasteToTop = false;
            state.compactListLayout = true;
            state.showListDetails = false;
            state.takeOverWinV = true;
            state.windowAnchorMode = L"bottom_left";
            state.enableImagePreview = false;
            state.systemWinVDisabledByApp = true;
            state.autoHideOnFocusLoss = false;
            return true;
        });

    CHECK(dialog.ShowModal(ownerWindow, L"D:\\WinClipboardXData", settings) == true);
    CHECK(presenterCalled == true);
    CHECK(settings.toggleHotkey == L"Win+V");
    CHECK(settings.historyLimit == 64U);
    CHECK(settings.ignoreDuplicates == false);
    CHECK(settings.autoFocusSearch == true);
    CHECK(settings.hideAfterPaste == false);
    CHECK(settings.pasteToTop == false);
    CHECK(settings.compactListLayout == true);
    CHECK(settings.showListDetails == false);
    CHECK(settings.windowAnchorMode == L"bottom_left");
    CHECK(settings.enableImagePreview == false);
    CHECK(settings.systemWinVDisabledByApp == true);
    CHECK(settings.autoHideOnFocusLoss == false);
    CHECK(settings.windowWidth == 501);
    CHECK(settings.windowHeight == 777);
    CHECK(dialog.LastIntent().initialState.dataRootPath == L"D:\\WinClipboardXData");
    CHECK(dialog.LastIntent().initialState.exportDirectoryPath == L"D:\\WinClipboardXData");
    CHECK(dialog.LastAcceptedState().dataRootPath == L"D:\\WinClipboardXData");
}

TEST_CASE("settings dialog emits a request-shaped native show contract before applying accepted state") {
    std::vector<winclipboardx::SettingsDialogShowRequest> showRequests;
    winclipboardx::Settings settings = winclipboardx::Settings::Defaults();
    const auto ownerWindow = reinterpret_cast<HWND>(0x5252);

    winclipboardx::SettingsDialogPlatformHooks hooks;
    hooks.showDialog = [&showRequests](const winclipboardx::SettingsDialogShowRequest& request,
                                       winclipboardx::SettingsDialogState& state) {
        showRequests.push_back(request);
        state.toggleHotkey = L"Alt+V";
        state.historyLimitText = L"64";
        state.takeOverWinV = true;
        state.compactListLayout = true;
        state.showListDetails = false;
        state.windowAnchorMode = L"bottom_left";
        state.enableImagePreview = false;
        state.systemWinVDisabledByApp = true;
        state.autoHideOnFocusLoss = false;
        return true;
    };

    winclipboardx::SettingsDialog dialog({}, hooks);

    CHECK(dialog.ShowModal(ownerWindow, L"D:\\WinClipboardXData", settings) == true);
    REQUIRE(showRequests.size() == 1);
    CHECK(showRequests.front().ownerWindow == ownerWindow);
    CHECK(showRequests.front().title == winclipboardx::UiText(L"WinClipboardX Settings", L"WinClipboardX 设置"));
    CHECK(showRequests.front().initialState.dataRootPath == L"D:\\WinClipboardXData");
    CHECK(showRequests.front().initialState.toggleHotkey == L"Win+V");
    CHECK(showRequests.front().initialState.historyLimitText ==
          std::to_wstring(winclipboardx::Settings::Defaults().historyLimit));
    CHECK(dialog.PlatformState().showRequestCount == 1);
    CHECK(dialog.PlatformState().acceptedCount == 1);
    CHECK(dialog.PlatformState().cancelledCount == 0);
    CHECK(settings.toggleHotkey == L"Win+V");
    CHECK(settings.historyLimit == 64U);
    CHECK(settings.compactListLayout == true);
    CHECK(settings.showListDetails == false);
    CHECK(settings.windowAnchorMode == L"bottom_left");
    CHECK(settings.enableImagePreview == false);
    CHECK(settings.systemWinVDisabledByApp == true);
    CHECK(settings.autoHideOnFocusLoss == false);
}

TEST_CASE("settings dialog can select a data root path through the folder picker hook") {
    const auto ownerWindow = reinterpret_cast<HWND>(0x5353);
    bool pickerCalled = false;

    winclipboardx::SettingsDialogPlatformHooks hooks;
    hooks.pickFolder = [&pickerCalled, ownerWindow](
                           const winclipboardx::SettingsDialogFolderPickerRequest& request) {
        pickerCalled = true;
        CHECK(request.ownerWindow == ownerWindow);
        CHECK(request.title == L"Choose WinClipboardX data directory");
        CHECK(request.initialPath == L"D:\\WinClipboardXData");
        return std::optional<std::wstring>(L"E:\\WinClipboardXData");
    };

    const auto selected = winclipboardx::SettingsDialog::BrowseForDataRoot(
        {
            ownerWindow,
            L"Choose WinClipboardX data directory",
            L"D:\\WinClipboardXData",
        },
        hooks);

    REQUIRE(selected.has_value());
    CHECK(*selected == L"E:\\WinClipboardXData");
    CHECK(pickerCalled == true);
}

TEST_CASE("settings dialog browse returns empty when the folder picker is cancelled") {
    winclipboardx::SettingsDialogPlatformHooks hooks;
    hooks.pickFolder = [](const winclipboardx::SettingsDialogFolderPickerRequest&) {
        return std::optional<std::wstring>{};
    };

    const auto selected = winclipboardx::SettingsDialog::BrowseForDataRoot(
        {
            nullptr,
            L"Choose WinClipboardX data directory",
            L"",
        },
        hooks);

    CHECK(selected.has_value() == false);
}
