#include <vector>
#include <chrono>
#include <filesystem>

#include <doctest/doctest.h>

#include <windows.h>
#include <commctrl.h>

#include "app/Application.h"
#include "app/ClipboardController.h"
#include "app/Settings.h"
#include "core/PasteService.h"
#include "platform/ClipboardWatcher.h"
#include "platform/HotkeyManager.h"
#include "storage/Database.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryRepository.h"
#include "ui/SettingsDialog.h"
#include "platform/TrayIcon.h"
#include "ui/FavoriteEditDialog.h"
#include "ui/MainWindow.h"
#include "ui/MainWindowContentModel.h"
#include "ui/PreviewWindow.h"

namespace {

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::wstring& prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path()
            / (prefix + L"-" + std::to_wstring(::GetCurrentProcessId()) + L"-" + std::to_wstring(stamp));
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    const std::filesystem::path& Path() const noexcept {
        return path_;
    }

private:
    std::filesystem::path path_;
};

struct ApplicationControlRoutingFixture {
    static winclipboardx::Settings WithEnglishUi(winclipboardx::Settings settings) {
        settings.uiLanguage = L"en";
        return settings;
    }

    explicit ApplicationControlRoutingFixture(winclipboardx::Settings settings = winclipboardx::Settings::Defaults())
        : database(winclipboardx::Database::OpenInMemory()),
          history(*database),
          favorites(*database),
          pasteService(
              history,
              watcher,
              [this](const winclipboardx::HistoryItem& item) {
                  writtenTexts.push_back(item.textContent);
                  return true;
              },
              [this]() {
                  ++pasteInvocations;
                  return true;
              }),
          controller(history, favorites, pasteService),
          contentModel(controller),
          application(nullptr, WithEnglishUi(std::move(settings)), BuildHooks()) {
        application.SetSettingsPath((settingsRoot.Path() / L"settings.json").wstring());
    }

    winclipboardx::ApplicationHooks BuildHooks() {
        winclipboardx::ApplicationHooks hooks;
        hooks.acquireSingleInstance = []() {
            return true;
        };
        hooks.createTrayIcon = [](HWND) {
            return true;
        };
        hooks.trayIconCallbacks.shellNotifyIcon = [this](const winclipboardx::TrayIconShellRequest& request) {
            shellRequests.push_back(request);
            return acceptShellRequests;
        };
        hooks.hotkeyManagerCallbacks.registerHotkeyRequest =
            [this](const winclipboardx::HotkeyRegistration& registration) {
                hotkeyRegistrations.push_back(registration);
                return registration.canonicalHotkeyText != rejectedHotkey;
            };
        hooks.hotkeyManagerCallbacks.unregisterHotkeyRequest =
            [this](const winclipboardx::HotkeyRegistration& registration) {
                hotkeyUnregistrations.push_back(registration);
            };
        hooks.settingsDialogShowHandler =
            [this](const winclipboardx::SettingsDialogIntent& intent,
                   winclipboardx::SettingsDialogState& state) {
                settingsDialogPresenterCalled = true;
                settingsDialogIntents.push_back(intent);
                if (settingsDialogToggleHotkey.has_value()) {
                    state.toggleHotkey = *settingsDialogToggleHotkey;
                }

                if (settingsDialogHistoryLimitText.has_value()) {
                    state.historyLimitText = *settingsDialogHistoryLimitText;
                }
                if (settingsDialogTakeOverWinV.has_value()) {
                    state.takeOverWinV = *settingsDialogTakeOverWinV;
                }
                if (settingsDialogEnablePreview.has_value()) {
                    state.enableImagePreview = *settingsDialogEnablePreview;
                }
                if (settingsDialogAutoHideOnFocusLoss.has_value()) {
                    state.autoHideOnFocusLoss = *settingsDialogAutoHideOnFocusLoss;
                }
                if (settingsDialogCompactListLayout.has_value()) {
                    state.compactListLayout = *settingsDialogCompactListLayout;
                }
                if (settingsDialogShowListDetails.has_value()) {
                    state.showListDetails = *settingsDialogShowListDetails;
                }
                if (settingsDialogDataRootPath.has_value()) {
                    state.dataRootPath = *settingsDialogDataRootPath;
                }
                if (settingsDialogExportDirectoryPath.has_value()) {
                    state.exportDirectoryPath = *settingsDialogExportDirectoryPath;
                }
                if (settingsDialogRequestDatabaseExport.has_value()) {
                    state.requestDatabaseExport = *settingsDialogRequestDatabaseExport;
                }
                if (settingsDialogHistoryClearScope.has_value()) {
                    state.historyClearScope = *settingsDialogHistoryClearScope;
                }
                if (settingsDialogRequestImageCleanup.has_value()) {
                    state.requestImageCleanup = *settingsDialogRequestImageCleanup;
                }

                return settingsDialogShouldAccept;
            };
        hooks.mainWindowPlatformHooks.setControlText = [this](const winclipboardx::MainWindowTextControlUpdate& request) {
            textUpdates.push_back(request);
            controlSearchText = request.text;
            return true;
        };
        hooks.mainWindowCallbacks.onShow = [this](const winclipboardx::MainWindowShowRequest& request) {
            showRequests.push_back(request);
        };
        hooks.mainWindowCallbacks.onHide = [this]() {
            ++hideRequests;
        };
        hooks.mainWindowPlatformHooks.createWindow = [this](HINSTANCE) {
            return windowHandle;
        };
        hooks.mainWindowPlatformHooks.createChildControl =
            [this](const winclipboardx::MainWindowChildControlRequest& request) {
                childRequests.push_back(request);
                return childRequests.size() == 1 ? searchHandle : listHandle;
            };
        hooks.mainWindowPlatformHooks.syncListContent =
            [this](const winclipboardx::MainWindowListControlUpdate& request) {
                listUpdates.push_back(request);
            };
        hooks.mainWindowPlatformHooks.readControlText = [this](HWND) {
            return controlSearchText;
        };
        hooks.mainWindowPlatformHooks.readListSelection = [this](HWND) {
            return controlListSelection;
        };
        hooks.isShiftPressed = [this]() {
            return shiftPressed;
        };
        hooks.isControlPressed = [this]() {
            return controlPressed;
        };
        hooks.confirmWinVTakeover = [this](const winclipboardx::WinVTakeoverRequest& request) {
            ++confirmWinVTakeoverRequests;
            CHECK(request.hotkeyText == L"Win+V");
            CHECK(request.systemWinVDisabled == systemWinVDisabled);
            CHECK(request.systemWinVDisabledByApp == false);
            return confirmWinVTakeoverResult;
        };
        hooks.isSystemWinVDisabled = [this]() {
            ++systemWinVDisabledChecks;
            return systemWinVDisabled;
        };
        hooks.disableSystemWinV = [this]() {
            ++disableSystemWinVCalls;
            systemWinVDisabled = disableSystemWinVResult;
            return disableSystemWinVResult;
        };
        hooks.restoreSystemWinV = [this]() {
            ++restoreSystemWinVCalls;
            systemWinVDisabled = !restoreSystemWinVResult;
            return restoreSystemWinVResult;
        };
        hooks.mainWindowCallbacks.presentFavoriteEditDialog =
            [this](const winclipboardx::FavoriteEditDialogIntent& intent,
                   winclipboardx::FavoriteEditDialogState& state) {
                favoriteEditPresenterCalled = true;
                favoriteEditIntents.push_back(intent);
                state.title = favoriteEditTitle;
                state.note = favoriteEditNote;
                state.textContent = favoriteEditContent;
                return favoriteEditShouldAccept;
            };
        hooks.previewWindowCallbacks.onShow = [this](const winclipboardx::PreviewWindowShowRequest& request) {
            previewShowRequests.push_back(request);
        };
        hooks.previewWindowCallbacks.onHide = [this]() {
            ++previewHideRequests;
        };
        hooks.showMessage = [this](const std::wstring& message, const std::wstring& title) {
            infoMessages.emplace_back(title, message);
        };
        return hooks;
    }

    void Initialize() {
        REQUIRE(application.Initialize() == true);
        application.AttachContentModel(&contentModel);
    }

    ScopedTempDir settingsRoot{L"winclipboardx-shell"};
    std::unique_ptr<winclipboardx::Database> database;
    winclipboardx::HistoryRepository history;
    winclipboardx::FavoritesRepository favorites;
    winclipboardx::ClipboardWatcher watcher;
    winclipboardx::PasteService pasteService;
    winclipboardx::ClipboardController controller;
    winclipboardx::MainWindowContentModel contentModel;
    std::vector<std::wstring> writtenTexts;
    int pasteInvocations = 0;
    std::wstring controlSearchText;
    int controlListSelection = 0;
    bool shiftPressed = false;
    bool controlPressed = false;
    bool systemWinVDisabled = false;
    bool confirmWinVTakeoverResult = true;
    bool disableSystemWinVResult = true;
    bool restoreSystemWinVResult = true;
    int systemWinVDisabledChecks = 0;
    int confirmWinVTakeoverRequests = 0;
    int disableSystemWinVCalls = 0;
    int restoreSystemWinVCalls = 0;
    std::wstring rejectedHotkey;
    bool settingsDialogPresenterCalled = false;
    bool settingsDialogShouldAccept = true;
    std::optional<std::wstring> settingsDialogToggleHotkey;
    std::optional<std::wstring> settingsDialogHistoryLimitText;
    std::optional<bool> settingsDialogTakeOverWinV;
    std::optional<bool> settingsDialogEnablePreview;
    std::optional<bool> settingsDialogAutoHideOnFocusLoss;
    std::optional<bool> settingsDialogCompactListLayout;
    std::optional<bool> settingsDialogShowListDetails;
    std::optional<std::wstring> settingsDialogDataRootPath;
    std::optional<std::wstring> settingsDialogExportDirectoryPath;
    std::optional<bool> settingsDialogRequestDatabaseExport;
    std::optional<winclipboardx::HistoryClearScope> settingsDialogHistoryClearScope;
    std::optional<bool> settingsDialogRequestImageCleanup;
    bool favoriteEditPresenterCalled = false;
    bool favoriteEditShouldAccept = true;
    std::wstring favoriteEditTitle = L"";
    std::wstring favoriteEditNote = L"";
    std::wstring favoriteEditContent = L"";
    std::vector<winclipboardx::MainWindowChildControlRequest> childRequests;
    std::vector<winclipboardx::MainWindowTextControlUpdate> textUpdates;
    std::vector<winclipboardx::MainWindowListControlUpdate> listUpdates;
    std::vector<winclipboardx::MainWindowShowRequest> showRequests;
    int hideRequests = 0;
    std::vector<winclipboardx::FavoriteEditDialogIntent> favoriteEditIntents;
    std::vector<winclipboardx::SettingsDialogIntent> settingsDialogIntents;
    std::vector<winclipboardx::HotkeyRegistration> hotkeyRegistrations;
    std::vector<winclipboardx::HotkeyRegistration> hotkeyUnregistrations;
    std::vector<winclipboardx::TrayIconShellRequest> shellRequests;
    bool acceptShellRequests = true;
    std::vector<winclipboardx::PreviewWindowShowRequest> previewShowRequests;
    std::vector<std::pair<std::wstring, std::wstring>> infoMessages;
    int previewHideRequests = 0;
    const HWND windowHandle = reinterpret_cast<HWND>(0x1004);
    const HWND searchHandle = reinterpret_cast<HWND>(0x1005);
    const HWND listHandle = reinterpret_cast<HWND>(0x1006);
    winclipboardx::Application application;
};

}  // namespace

TEST_CASE("hotkey manager canonicalizes parsed hotkeys and rejects duplicate modifiers") {
    const auto hwnd = reinterpret_cast<HWND>(0x1001);

    const auto parsed =
        winclipboardx::HotkeyManager::ParseHotkeyForTest(hwnd, 9, L" shift + ctrl + delete ");

    REQUIRE(parsed.has_value());
    CHECK(parsed->ownerWindow == hwnd);
    CHECK(parsed->id == 9);
    CHECK(parsed->modifiers == static_cast<UINT>(MOD_CONTROL | MOD_SHIFT));
    CHECK(parsed->virtualKey == static_cast<UINT>(VK_DELETE));
    CHECK(parsed->hotkeyText == L" shift + ctrl + delete ");
    CHECK(parsed->canonicalHotkeyText == L"Ctrl+Shift+Delete");

    CHECK_FALSE(
        winclipboardx::HotkeyManager::ParseHotkeyForTest(hwnd, 9, L"Ctrl+Ctrl+V").has_value());
}

TEST_CASE("tray icon maps callback messages and menu ids into command intents") {
    std::vector<winclipboardx::TrayCommand> commands;

    winclipboardx::TrayIconCallbacks callbacks;
    callbacks.onCommand = [&commands](winclipboardx::TrayCommand command) {
        commands.push_back(command);
    };

    winclipboardx::TrayIcon tray(callbacks);
    const auto hwnd = reinterpret_cast<HWND>(0x1002);

    CHECK(tray.Create(hwnd) == true);
    CHECK(tray.HandleCallbackMessage(tray.CallbackMessage(), WM_LBUTTONUP) == true);
    CHECK(tray.DispatchCommand(tray.MenuIds().showFavorites) == true);
    CHECK(tray.DispatchCommand(tray.MenuIds().openSettings) == true);
    CHECK(tray.DispatchCommand(tray.MenuIds().exitApplication) == true);
    CHECK(tray.DispatchCommand(0xFFFF) == false);

    REQUIRE(commands.size() == 4);
    CHECK(commands[0] == winclipboardx::TrayCommand::TogglePopup);
    CHECK(commands[1] == winclipboardx::TrayCommand::ShowFavorites);
    CHECK(commands[2] == winclipboardx::TrayCommand::OpenSettings);
    CHECK(commands[3] == winclipboardx::TrayCommand::ExitApplication);
}

TEST_CASE("main window routes shell commands into show and hide requests") {
    std::vector<winclipboardx::MainWindowShowRequest> showRequests;
    int hideRequests = 0;

    winclipboardx::MainWindowCallbacks callbacks;
    callbacks.onShow = [&showRequests](const winclipboardx::MainWindowShowRequest& request) {
        showRequests.push_back(request);
    };
    callbacks.onHide = [&hideRequests]() {
        ++hideRequests;
    };

    winclipboardx::MainWindow window(callbacks);

    REQUIRE(window.Create(nullptr) == true);

    window.SetSearch(L"persisted");
    window.SetRowCount(6);
    window.SetSelectedIndex(5);

    CHECK(window.RouteCommand(winclipboardx::MainWindowCommand::ShowFavorites) == true);
    REQUIRE(showRequests.size() == 1);
    CHECK(showRequests.back().activeTab == winclipboardx::PopupTab::Favorites);
    CHECK(showRequests.back().focusTarget == winclipboardx::PopupFocusTarget::List);
    CHECK(showRequests.back().search == L"persisted");
    CHECK(showRequests.back().selectedIndex == 0);

    CHECK(window.RouteCommand(winclipboardx::MainWindowCommand::FocusSearch) == true);
    REQUIRE(showRequests.size() == 2);
    CHECK(showRequests.back().activeTab == winclipboardx::PopupTab::Favorites);
    CHECK(showRequests.back().focusTarget == winclipboardx::PopupFocusTarget::Search);
    CHECK(showRequests.back().search == L"persisted");
    CHECK(showRequests.back().selectedIndex == 0);

    CHECK(window.RouteCommand(winclipboardx::MainWindowCommand::ToggleVisibility) == true);
    CHECK(hideRequests == 1);
    CHECK(window.State().IsVisible() == false);
}

TEST_CASE("application composes headless shell components and routes runtime messages") {
    std::vector<winclipboardx::MainWindowShowRequest> showRequests;
    int hideRequests = 0;
    bool exitRequested = false;
    bool trayInstalled = false;
    winclipboardx::TrayIconCreateRequest trayRequest;
    HWND hotkeyOwner = nullptr;
    int hotkeyId = 0;
    UINT hotkeyModifiers = 0;
    UINT hotkeyVirtualKey = 0;
    const auto hwnd = reinterpret_cast<HWND>(0x1003);

    winclipboardx::ApplicationHooks hooks;
    hooks.acquireSingleInstance = []() {
        return true;
    };
    hooks.mainWindowCallbacks.onShow = [&showRequests](const winclipboardx::MainWindowShowRequest& request) {
        showRequests.push_back(request);
    };
    hooks.mainWindowCallbacks.onHide = [&hideRequests]() {
        ++hideRequests;
    };
    hooks.mainWindowPlatformHooks.createWindow = [hwnd](HINSTANCE) {
        return hwnd;
    };
    hooks.trayIconCallbacks.installIcon = [&trayInstalled, &trayRequest](
                                              const winclipboardx::TrayIconCreateRequest& request) {
        trayInstalled = true;
        trayRequest = request;
        return true;
    };
    hooks.hotkeyManagerCallbacks.registerHotkey = [&hotkeyOwner, &hotkeyId, &hotkeyModifiers,
                                                   &hotkeyVirtualKey](HWND ownerWindow, int id,
                                                                      UINT modifiers, UINT virtualKey) {
        hotkeyOwner = ownerWindow;
        hotkeyId = id;
        hotkeyModifiers = modifiers;
        hotkeyVirtualKey = virtualKey;
        return true;
    };
    hooks.requestExit = [&exitRequested]() {
        exitRequested = true;
    };

    winclipboardx::Application app(nullptr, winclipboardx::Settings::Defaults(), hooks);

    REQUIRE(app.Initialize() == true);
    CHECK(trayInstalled == true);
    CHECK(trayRequest.ownerWindow == hwnd);
    CHECK(hotkeyOwner == hwnd);
    CHECK(hotkeyId == winclipboardx::Application::kToggleHotkeyId);
    CHECK(hotkeyModifiers == static_cast<UINT>(MOD_WIN));
    CHECK(hotkeyVirtualKey == static_cast<UINT>('V'));

    CHECK(app.ProcessWindowMessage(trayRequest.callbackMessage, 0, WM_LBUTTONUP) == true);
    REQUIRE(showRequests.size() == 1);
    CHECK(showRequests.back().activeTab == winclipboardx::PopupTab::History);
    CHECK(showRequests.back().focusTarget == winclipboardx::PopupFocusTarget::List);

    CHECK(app.ProcessWindowMessage(WM_COMMAND, trayRequest.menuIds.showFavorites, 0) == true);
    REQUIRE(showRequests.size() == 2);
    CHECK(showRequests.back().activeTab == winclipboardx::PopupTab::Favorites);

    CHECK(app.ProcessWindowMessage(WM_HOTKEY, winclipboardx::Application::kToggleHotkeyId, 0) == true);
    CHECK(hideRequests == 1);

    CHECK(app.ProcessWindowMessage(WM_COMMAND, trayRequest.menuIds.exitApplication, 0) == true);
    CHECK(app.ExitRequested() == true);
    CHECK(exitRequested == true);
}

TEST_CASE("application routes WM_NOTIFY child notifications into main window controls instead of tray menu commands") {
    ApplicationControlRoutingFixture fixture;
    fixture.history.InsertImage(L"images\\original\\cat.png", L"images\\thumbs\\cat.png", L"image:cat", false, 200);
    fixture.history.InsertText(L"alpha", L"alpha", false, 300);

    fixture.Initialize();

    REQUIRE(fixture.childRequests.size() == 2);
    CHECK(fixture.application.HandleTrayCommand(winclipboardx::TrayCommand::TogglePopup) == true);
    CHECK(fixture.previewShowRequests.empty());

    fixture.controlListSelection = 1;
    NMLISTVIEW notification{};
    notification.hdr.hwndFrom = fixture.listHandle;
    notification.hdr.code = LVN_ITEMCHANGED;
    notification.iItem = 1;
    notification.uChanged = LVIF_STATE;
    notification.uNewState = LVIS_SELECTED;

    CHECK(fixture.application.ProcessWindowMessage(
              WM_NOTIFY,
              0,
              reinterpret_cast<LPARAM>(&notification)) == true);
    CHECK(fixture.application.ExitRequested() == false);
    REQUIRE(fixture.previewShowRequests.size() == 1);
    CHECK(fixture.previewShowRequests.back().kind == winclipboardx::PreviewContentKind::Image);
    CHECK(fixture.previewShowRequests.back().imagePath == L"images\\original\\cat.png");
    CHECK(fixture.previewShowRequests.back().metrics.width == 320);
    CHECK(fixture.previewShowRequests.back().metrics.height == 240);
}

TEST_CASE("application routes tray settings through the shell dialog seam and reapplies hotkeys") {
    ApplicationControlRoutingFixture fixture;
    fixture.history.InsertImage(L"images\\original\\cat.png", L"images\\thumbs\\cat.png", L"image:cat", false, 200);
    fixture.settingsDialogToggleHotkey = L"Alt+V";
    fixture.settingsDialogHistoryLimitText = L"64";
    fixture.settingsDialogTakeOverWinV = false;
    fixture.settingsDialogEnablePreview = false;
    fixture.settingsDialogAutoHideOnFocusLoss = false;

    fixture.Initialize();

    REQUIRE(fixture.hotkeyRegistrations.size() == 1);
    CHECK(fixture.hotkeyRegistrations.front().canonicalHotkeyText == L"Win+V");
    CHECK(fixture.systemWinVDisabledChecks == 1);
    CHECK(fixture.confirmWinVTakeoverRequests == 1);
    CHECK(fixture.disableSystemWinVCalls == 1);

    CHECK(fixture.application.HandleTrayCommand(winclipboardx::TrayCommand::TogglePopup) == true);
    REQUIRE(fixture.previewShowRequests.size() == 1);
    CHECK(fixture.previewShowRequests.back().kind == winclipboardx::PreviewContentKind::Image);

    const auto settingsMenuId = winclipboardx::TrayIcon().MenuIds().openSettings;
    CHECK(fixture.application.ProcessWindowMessage(WM_COMMAND, settingsMenuId, 0) == true);
    CHECK(fixture.settingsDialogPresenterCalled == true);
    REQUIRE(fixture.settingsDialogIntents.size() == 1);
    CHECK(fixture.settingsDialogIntents.front().ownerWindow == fixture.windowHandle);
    CHECK(fixture.settingsDialogIntents.front().initialState.toggleHotkey == L"Win+V");
    CHECK(fixture.settingsDialogIntents.front().initialState.enableImagePreview == true);
    CHECK(fixture.settingsDialogIntents.front().initialState.autoHideOnFocusLoss == true);
    REQUIRE(fixture.hotkeyUnregistrations.size() == 1);
    CHECK(fixture.hotkeyUnregistrations.front().canonicalHotkeyText == L"Win+V");
    REQUIRE(fixture.hotkeyRegistrations.size() == 2);
    CHECK(fixture.hotkeyRegistrations.back().canonicalHotkeyText == L"Alt+V");
    CHECK(fixture.restoreSystemWinVCalls == 1);
    CHECK(fixture.previewHideRequests == 1);
}

TEST_CASE("conflicting settings hotkey preserves the old registration policy and persisted settings") {
    ScopedTempDir temp(L"winclipboardx-hotkey-conflict");
    ApplicationControlRoutingFixture fixture;
    const auto settingsPath = (temp.Path() / L"settings.json").wstring();
    fixture.application.SetSettingsPath(settingsPath);
    fixture.Initialize();
    fixture.rejectedHotkey = L"Alt+V";
    fixture.settingsDialogToggleHotkey = L"Alt+V";
    fixture.settingsDialogTakeOverWinV = false;
    fixture.settingsDialogHistoryLimitText = L"64";

    CHECK(fixture.application.HandleTrayCommand(winclipboardx::TrayCommand::OpenSettings));
    REQUIRE(fixture.hotkeyRegistrations.size() == 3);
    CHECK(fixture.hotkeyRegistrations.back().canonicalHotkeyText == L"Win+V");
    CHECK(fixture.systemWinVDisabled);
    CHECK(fixture.restoreSystemWinVCalls == 0);
    const auto saved = winclipboardx::Settings::LoadFromFile(settingsPath);
    CHECK(saved.toggleHotkey == L"Win+V");
    CHECK(saved.systemWinVDisabledByApp);
    CHECK(saved.historyLimit == winclipboardx::Settings::Defaults().historyLimit);
    REQUIRE_FALSE(fixture.infoMessages.empty());
    CHECK(fixture.infoMessages.back().second.find(L"hotkey") != std::wstring::npos);
}

TEST_CASE("failed Win+V registration rolls back the newly acquired system policy") {
    ScopedTempDir temp(L"winclipboardx-winv-conflict");
    auto settings = winclipboardx::Settings::Defaults();
    settings.toggleHotkey = L"Alt+V";
    ApplicationControlRoutingFixture fixture(settings);
    const auto settingsPath = (temp.Path() / L"settings.json").wstring();
    fixture.application.SetSettingsPath(settingsPath);
    REQUIRE(settings.SaveToFile(settingsPath));
    fixture.Initialize();
    fixture.rejectedHotkey = L"Win+V";
    fixture.settingsDialogToggleHotkey = L"Win+V";
    fixture.settingsDialogTakeOverWinV = true;

    CHECK(fixture.application.HandleTrayCommand(winclipboardx::TrayCommand::OpenSettings));
    REQUIRE(fixture.hotkeyRegistrations.size() == 3);
    CHECK(fixture.hotkeyRegistrations.back().canonicalHotkeyText == L"Alt+V");
    CHECK(fixture.disableSystemWinVCalls == 1);
    CHECK(fixture.restoreSystemWinVCalls == 1);
    CHECK_FALSE(fixture.systemWinVDisabled);
    const auto saved = winclipboardx::Settings::LoadFromFile(settingsPath);
    CHECK(saved.toggleHotkey == L"Alt+V");
    CHECK_FALSE(saved.systemWinVDisabledByApp);
}

TEST_CASE("invalid settings hotkey leaves the existing registration untouched") {
    ApplicationControlRoutingFixture fixture;
    fixture.Initialize();
    fixture.settingsDialogToggleHotkey = L"Ctrl+Ctrl+V";
    fixture.settingsDialogTakeOverWinV = false;
    CHECK(fixture.application.HandleTrayCommand(winclipboardx::TrayCommand::OpenSettings));
    CHECK(fixture.hotkeyRegistrations.size() == 1);
    CHECK(fixture.hotkeyUnregistrations.empty());
    REQUIRE_FALSE(fixture.infoMessages.empty());
}

TEST_CASE("failed system hotkey restoration rolls back a successful new registration") {
    ApplicationControlRoutingFixture fixture;
    fixture.Initialize();
    fixture.settingsDialogToggleHotkey = L"Alt+V";
    fixture.settingsDialogTakeOverWinV = false;
    fixture.restoreSystemWinVResult = false;
    CHECK(fixture.application.HandleTrayCommand(winclipboardx::TrayCommand::OpenSettings));
    REQUIRE(fixture.hotkeyRegistrations.size() == 3);
    CHECK(fixture.hotkeyRegistrations.back().canonicalHotkeyText == L"Win+V");
    REQUIRE(fixture.hotkeyUnregistrations.size() == 2);
    CHECK(fixture.hotkeyUnregistrations.back().canonicalHotkeyText == L"Alt+V");
    CHECK(fixture.systemWinVDisabled);
    CHECK(winclipboardx::Settings::LoadFromFile(fixture.settingsRoot.Path() / L"settings.json").toggleHotkey == L"Win+V");
}

TEST_CASE("application restores its tray after Explorer recreates the notification area") {
    ApplicationControlRoutingFixture fixture;
    fixture.Initialize();
    const auto taskbarCreated = ::RegisterWindowMessageW(L"TaskbarCreated");
    REQUIRE(taskbarCreated != 0);
    REQUIRE(fixture.shellRequests.size() == 1);
    CHECK(fixture.application.ShouldHandleWindowMessage(taskbarCreated));
    CHECK(fixture.application.ProcessWindowMessage(taskbarCreated, 0, 0));
    REQUIRE(fixture.shellRequests.size() == 2);
    CHECK(fixture.shellRequests.back().message == NIM_ADD);
    CHECK(fixture.shellRequests.back().data.hWnd == fixture.windowHandle);
    CHECK(fixture.shellRequests.back().data.uID == fixture.shellRequests.front().data.uID);
    CHECK(fixture.application.ProcessWindowMessage(WM_COMMAND, 0x4100, 0));
    CHECK(fixture.showRequests.size() == 1);
    fixture.application.Shutdown();
    CHECK(fixture.shellRequests.back().message == NIM_DELETE);
    CHECK_FALSE(fixture.application.ProcessWindowMessage(taskbarCreated, 0, 0));
}

TEST_CASE("application retries tray recovery without losing commands or retrying forever") {
    ApplicationControlRoutingFixture fixture;
    fixture.Initialize();
    fixture.acceptShellRequests = false;
    const auto taskbarCreated = ::RegisterWindowMessageW(L"TaskbarCreated");
    CHECK(fixture.application.ProcessWindowMessage(taskbarCreated, 0, 0));
    CHECK(fixture.application.ShouldHandleWindowMessage(WM_TIMER));
    fixture.acceptShellRequests = true;
    CHECK(fixture.application.ProcessWindowMessage(WM_TIMER, winclipboardx::Application::kTrayRecoveryTimerId, 0));
    CHECK(fixture.shellRequests.back().message == NIM_ADD);
    CHECK(fixture.application.ProcessWindowMessage(WM_COMMAND, 0x4100, 0));
    CHECK(fixture.showRequests.size() == 1);

    fixture.acceptShellRequests = false;
    CHECK(fixture.application.ProcessWindowMessage(taskbarCreated, 0, 0));
    for (int attempt = 0; attempt < 10; ++attempt)
        CHECK(fixture.application.ProcessWindowMessage(WM_TIMER, winclipboardx::Application::kTrayRecoveryTimerId, 0));
    const auto requestsAfterLimit = fixture.shellRequests.size();
    fixture.acceptShellRequests = true;
    CHECK(fixture.application.ProcessWindowMessage(WM_TIMER, winclipboardx::Application::kTrayRecoveryTimerId, 0));
    CHECK(fixture.shellRequests.size() == requestsAfterLimit);
    CHECK(fixture.application.ProcessWindowMessage(taskbarCreated, 0, 0));
    CHECK(fixture.shellRequests.size() == requestsAfterLimit + 1);
}

TEST_CASE("application shutdown keeps Win+V takeover in place while the setting remains enabled") {
    ApplicationControlRoutingFixture fixture;

    fixture.Initialize();

    CHECK(fixture.disableSystemWinVCalls == 1);
    CHECK(fixture.restoreSystemWinVCalls == 0);

    fixture.application.Shutdown();

    CHECK(fixture.restoreSystemWinVCalls == 0);
}

TEST_CASE("application re-applies Win+V takeover when persisted ownership is stale") {
    auto settings = winclipboardx::Settings::Defaults();
    settings.systemWinVDisabledByApp = true;

    ApplicationControlRoutingFixture fixture(std::move(settings));

    fixture.Initialize();

    CHECK(fixture.systemWinVDisabledChecks == 1);
    CHECK(fixture.confirmWinVTakeoverRequests == 0);
    CHECK(fixture.disableSystemWinVCalls == 1);
    CHECK(fixture.restoreSystemWinVCalls == 0);
}

TEST_CASE("application routes WM_KEYDOWN popup shortcuts into headless main window behavior") {
    ApplicationControlRoutingFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);
    fixture.favorites.InsertText(L"fav-1", L"OTP", L"Bank", L"123456", L"All", 300);

    fixture.Initialize();

    CHECK(fixture.application.HandleTrayCommand(winclipboardx::TrayCommand::TogglePopup) == true);
    REQUIRE(fixture.showRequests.size() == 1);

    CHECK(fixture.application.ProcessWindowMessage(WM_KEYDOWN, VK_DOWN, 0) == true);
    REQUIRE(fixture.listUpdates.empty() == false);
    CHECK(fixture.listUpdates.back().content.selectedIndex == 1);

    CHECK(fixture.application.ProcessWindowMessage(WM_KEYDOWN, VK_UP, 0) == true);
    REQUIRE(fixture.listUpdates.empty() == false);
    CHECK(fixture.listUpdates.back().content.selectedIndex == 0);

    CHECK(fixture.application.ProcessWindowMessage(WM_KEYDOWN, VK_TAB, 0) == true);
    REQUIRE(fixture.listUpdates.empty() == false);
    CHECK(fixture.listUpdates.back().content.rowTexts == std::vector<std::wstring>{L"OTP"});

    fixture.shiftPressed = true;
    CHECK(fixture.application.ProcessWindowMessage(WM_KEYDOWN, VK_TAB, 0) == true);
    REQUIRE(fixture.showRequests.size() == 2);
    CHECK(fixture.showRequests.back().focusTarget == winclipboardx::PopupFocusTarget::Search);

    fixture.shiftPressed = false;
    CHECK(fixture.application.ProcessWindowMessage(WM_KEYDOWN, VK_ESCAPE, 0) == true);
    CHECK(fixture.hideRequests == 1);
}

TEST_CASE("application uses auto focus search settings when opening the popup") {
    auto settings = winclipboardx::Settings::Defaults();
    settings.autoFocusSearch = true;

    ApplicationControlRoutingFixture fixture(std::move(settings));
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.Initialize();

    CHECK(fixture.application.HandleTrayCommand(winclipboardx::TrayCommand::TogglePopup) == true);
    REQUIRE(fixture.showRequests.size() == 1);
    CHECK(fixture.showRequests.back().focusTarget == winclipboardx::PopupFocusTarget::Search);
}

TEST_CASE("application respects hide after paste and paste to top settings") {
    auto settings = winclipboardx::Settings::Defaults();
    settings.hideAfterPaste = false;
    settings.pasteToTop = false;

    ApplicationControlRoutingFixture fixture(std::move(settings));
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);
    fixture.Initialize();

    CHECK(fixture.application.HandleTrayCommand(winclipboardx::TrayCommand::TogglePopup) == true);
    REQUIRE(fixture.showRequests.size() == 1);

    CHECK(fixture.application.ProcessWindowMessage(WM_KEYDOWN, VK_DOWN, 0) == true);
    CHECK(fixture.application.ProcessWindowMessage(WM_KEYDOWN, VK_RETURN, 0) == true);
    CHECK(fixture.pasteInvocations == 1);
    REQUIRE(fixture.writtenTexts == std::vector<std::wstring>{L"alpha"});
    CHECK(fixture.hideRequests == 0);

    const auto page = fixture.history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 2);
    CHECK(page[0].textContent == L"beta");
    CHECK(page[1].textContent == L"alpha");

    CHECK(fixture.application.ProcessWindowMessage(WM_KEYDOWN, VK_ESCAPE, 0) == true);
    CHECK(fixture.hideRequests == 1);
}

TEST_CASE("application enter paste keeps the selected history item at the top instead of sinking it") {
    ApplicationControlRoutingFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);

    fixture.Initialize();

    CHECK(fixture.application.HandleTrayCommand(winclipboardx::TrayCommand::TogglePopup) == true);
    REQUIRE(fixture.showRequests.size() == 1);

    CHECK(fixture.application.ProcessWindowMessage(WM_KEYDOWN, VK_RETURN, 0) == true);
    CHECK(fixture.pasteInvocations == 1);
    CHECK(fixture.writtenTexts == std::vector<std::wstring>{L"beta"});

    const auto page = fixture.history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 2);
    CHECK(page[0].textContent == L"beta");
    CHECK(page[0].orderRank > 200);
}

TEST_CASE("application list double click paste keeps the activated history item at the top") {
    ApplicationControlRoutingFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);

    fixture.Initialize();

    CHECK(fixture.application.HandleTrayCommand(winclipboardx::TrayCommand::TogglePopup) == true);
    REQUIRE(fixture.childRequests.size() == 2);
    fixture.controlListSelection = 0;

    NMHDR notification{};
    notification.hwndFrom = fixture.listHandle;
    notification.code = NM_DBLCLK;

    CHECK(fixture.application.ProcessWindowMessage(
              WM_NOTIFY,
              0,
              reinterpret_cast<LPARAM>(&notification)) == true);
    CHECK(fixture.pasteInvocations == 1);
    CHECK(fixture.writtenTexts == std::vector<std::wstring>{L"beta"});

    const auto page = fixture.history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 2);
    CHECK(page[0].textContent == L"beta");
    CHECK(page[0].orderRank > 200);
}

TEST_CASE("px1593 WM_NOTIFY double click pastes the second row without promoting it when pasteToTop is off") {
    auto settings = winclipboardx::Settings::Defaults();
    settings.pasteToTop = false;
    ApplicationControlRoutingFixture fixture(std::move(settings));
    fixture.history.InsertText(L"older", L"older", false, 100);
    fixture.history.InsertText(L"newer", L"newer", false, 200);
    fixture.Initialize();
    REQUIRE(fixture.application.HandleTrayCommand(winclipboardx::TrayCommand::TogglePopup));

    fixture.controlListSelection = 1;
    NMITEMACTIVATE click{};
    click.hdr.hwndFrom = fixture.listHandle;
    click.hdr.code = NM_DBLCLK;
    click.iItem = 1;
    REQUIRE(fixture.application.ProcessWindowMessage(WM_NOTIFY, 0, reinterpret_cast<LPARAM>(&click)));
    CHECK(fixture.pasteInvocations == 1);
    CHECK(fixture.writtenTexts == std::vector<std::wstring>{L"older"});
    const auto rows = fixture.history.ListPage(0, 2, L"");
    REQUIRE(rows.size() == 2);
    CHECK(rows[0].textContent == L"newer");
    CHECK(rows[1].textContent == L"older");
}

TEST_CASE("application uses the clicked list row from NM_CLICK even when the native selected index is still stale") {
    ApplicationControlRoutingFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);
    fixture.history.InsertText(L"gamma", L"gamma", false, 300);

    fixture.Initialize();
    CHECK(fixture.application.HandleTrayCommand(winclipboardx::TrayCommand::TogglePopup) == true);

    fixture.controlListSelection = 2;
    NMLISTVIEW selectLower{};
    selectLower.hdr.hwndFrom = fixture.listHandle;
    selectLower.hdr.code = LVN_ITEMCHANGED;
    selectLower.iItem = 2;
    selectLower.uChanged = LVIF_STATE;
    selectLower.uNewState = LVIS_SELECTED;
    REQUIRE(fixture.application.ProcessWindowMessage(
                WM_NOTIFY,
                0,
                reinterpret_cast<LPARAM>(&selectLower)) == true);

    fixture.controlListSelection = 2;
    NMITEMACTIVATE click{};
    click.hdr.hwndFrom = fixture.listHandle;
    click.hdr.code = NM_CLICK;
    click.iItem = 0;
    CHECK(fixture.application.ProcessWindowMessage(
              WM_NOTIFY,
              0,
              reinterpret_cast<LPARAM>(&click)) == true);

    CHECK(fixture.application.ProcessWindowMessage(WM_KEYDOWN, VK_RETURN, 0) == true);
    REQUIRE(fixture.writtenTexts == std::vector<std::wstring>{L"gamma"});
}

TEST_CASE("application routes modifier-backed popup shortcuts through injectable key-state seams") {
    ApplicationControlRoutingFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.favorites.InsertText(L"fav-1", L"Before", L"Keep me", L"123456", L"All", 200);
    fixture.favoriteEditTitle = L"After";
    fixture.favoriteEditNote = L"Edited";
    fixture.favoriteEditContent = L"654321";

    fixture.Initialize();

    fixture.controlPressed = true;
    CHECK(fixture.application.ProcessWindowMessage(WM_KEYDOWN, 'F', 0) == true);
    REQUIRE(fixture.showRequests.size() == 1);
    CHECK(fixture.showRequests.back().focusTarget == winclipboardx::PopupFocusTarget::Search);
    CHECK(fixture.showRequests.back().activeTab == winclipboardx::PopupTab::History);

    CHECK(fixture.application.ProcessWindowMessage(WM_KEYDOWN, 'D', 0) == true);
    const auto addedFavorites = fixture.favorites.SearchPage(0, 10, L"alpha");
    REQUIRE(addedFavorites.size() == 1);
    CHECK(addedFavorites.front().title == L"alpha");

    fixture.controlPressed = false;
    CHECK(fixture.application.HandleTrayCommand(winclipboardx::TrayCommand::ShowFavorites) == true);
    REQUIRE(fixture.showRequests.size() == 2);
    CHECK(fixture.showRequests.back().activeTab == winclipboardx::PopupTab::Favorites);

    fixture.controlListSelection = 1;
    NMLISTVIEW selectFavorite{};
    selectFavorite.hdr.hwndFrom = fixture.listHandle;
    selectFavorite.hdr.code = LVN_ITEMCHANGED;
    selectFavorite.iItem = 1;
    selectFavorite.uChanged = LVIF_STATE;
    selectFavorite.uNewState = LVIS_SELECTED;
    CHECK(fixture.application.ProcessWindowMessage(
              WM_NOTIFY,
              0,
              reinterpret_cast<LPARAM>(&selectFavorite)) == true);

    CHECK(fixture.application.ProcessWindowMessage(WM_KEYDOWN, VK_F2, 0) == true);
    CHECK(fixture.favoriteEditPresenterCalled == true);
    REQUIRE(fixture.favoriteEditIntents.size() == 1);
    CHECK(fixture.favoriteEditIntents.front().ownerWindow == fixture.windowHandle);
    CHECK(fixture.favoriteEditIntents.front().initialState.title == L"Before");
    CHECK(fixture.favoriteEditIntents.front().initialState.note == L"Keep me");
    CHECK(fixture.favoriteEditIntents.front().initialState.textContent == L"123456");

    const auto stored = fixture.favorites.GetById(L"fav-1");
    REQUIRE(stored.has_value());
    CHECK(stored->title == L"After");
    CHECK(stored->note == L"Edited");
    CHECK(stored->textContent == L"654321");
}

TEST_CASE("application routes WM_CHAR into popup search updates") {
    ApplicationControlRoutingFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);
    fixture.history.InsertText(L"gamma", L"gamma", false, 300);

    fixture.Initialize();

    CHECK(fixture.application.HandleTrayCommand(winclipboardx::TrayCommand::TogglePopup) == true);
    REQUIRE(fixture.showRequests.size() == 1);

    CHECK(fixture.application.ProcessWindowMessage(WM_CHAR, L'g', 0) == true);
    REQUIRE(fixture.textUpdates.empty() == false);
    CHECK(fixture.textUpdates.back().text == L"g");
    REQUIRE(fixture.listUpdates.empty() == false);
    CHECK(fixture.listUpdates.back().content.rowTexts == std::vector<std::wstring>{L"gamma"});

    CHECK(fixture.application.ProcessWindowMessage(WM_CHAR, VK_BACK, 0) == true);
    REQUIRE(fixture.textUpdates.empty() == false);
    CHECK(fixture.textUpdates.back().text == L"");
}

TEST_CASE("application saves settings back to the configured settings path") {
    ScopedTempDir tempDir(L"winclipboardx-settings-save");
    const auto settingsPath = tempDir.Path() / L"custom" / L"settings.json";

    ApplicationControlRoutingFixture fixture;
    fixture.settingsDialogEnablePreview = false;
    fixture.settingsDialogAutoHideOnFocusLoss = false;
    fixture.settingsDialogCompactListLayout = true;
    fixture.settingsDialogShowListDetails = false;
    fixture.Initialize();
    fixture.application.SetSettingsPath(settingsPath.wstring());

    const auto settingsMenuId = winclipboardx::TrayIcon().MenuIds().openSettings;
    CHECK(fixture.application.ProcessWindowMessage(WM_COMMAND, settingsMenuId, 0) == true);

    REQUIRE(std::filesystem::exists(settingsPath));
    const auto loaded = winclipboardx::Settings::LoadFromFile(settingsPath);
    CHECK(loaded.enableImagePreview == false);
    CHECK(loaded.autoHideOnFocusLoss == false);
    CHECK(loaded.compactListLayout == true);
    CHECK(loaded.showListDetails == false);
}

TEST_CASE("application settings can trigger database export history cleanup and image cleanup") {
    ApplicationControlRoutingFixture fixture;
    fixture.settingsDialogExportDirectoryPath = L"E:\\Exports";
    fixture.settingsDialogRequestDatabaseExport = true;
    fixture.settingsDialogHistoryClearScope = winclipboardx::HistoryClearScope::ImagesOnly;
    fixture.settingsDialogRequestImageCleanup = true;
    fixture.Initialize();

    std::vector<std::wstring> exportRequests;
    std::vector<winclipboardx::HistoryClearScope> clearRequests;
    int cleanupRequests = 0;
    fixture.application.SetDataMaintenanceHandlers(
        [&exportRequests](const std::wstring& destinationDirectory) {
            exportRequests.push_back(destinationDirectory);
            return winclipboardx::DatabaseExportResult{
                true,
                L"E:\\Exports\\backup.db",
                L"Database exported."};
        },
        [&clearRequests](const winclipboardx::HistoryClearScope scope) {
            clearRequests.push_back(scope);
            return winclipboardx::HistoryClearResult{
                true,
                2,
                L"History cleared."};
        },
        [&cleanupRequests]() {
            ++cleanupRequests;
            return winclipboardx::ImageCleanupResult{
                true,
                1,
                1,
                2,
                3,
                L"Image cleanup finished."};
        });

    const auto settingsMenuId = winclipboardx::TrayIcon().MenuIds().openSettings;
    CHECK(fixture.application.ProcessWindowMessage(WM_COMMAND, settingsMenuId, 0) == true);

    CHECK(exportRequests == std::vector<std::wstring>{L"E:\\Exports"});
    CHECK(clearRequests == std::vector<winclipboardx::HistoryClearScope>{winclipboardx::HistoryClearScope::ImagesOnly});
    CHECK(cleanupRequests == 1);
    REQUIRE(fixture.infoMessages.size() == 1);
    CHECK(fixture.infoMessages[0].first == L"WinClipboardX Data Maintenance");
    CHECK(fixture.infoMessages[0].second.find(L"Database exported.") != std::wstring::npos);
    CHECK(fixture.infoMessages[0].second.find(L"History cleared.") != std::wstring::npos);
    CHECK(fixture.infoMessages[0].second.find(L"Image cleanup finished.") != std::wstring::npos);
}

TEST_CASE("application stages a data-root migration request and exits after accepting a new data directory") {
    ScopedTempDir tempDir(L"winclipboardx-settings-data-root-migration");
    const auto settingsPath = tempDir.Path() / L"current-root" / L"settings.json";
    const auto targetRoot = tempDir.Path() / L"next-root";
    std::filesystem::create_directories(settingsPath.parent_path());

    ApplicationControlRoutingFixture fixture;
    fixture.Initialize();
    fixture.application.SetSettingsPath(settingsPath.wstring());
    fixture.settingsDialogDataRootPath = targetRoot.wstring();

    const auto settingsMenuId = winclipboardx::TrayIcon().MenuIds().openSettings;
    CHECK(fixture.application.ProcessWindowMessage(WM_COMMAND, settingsMenuId, 0) == true);
    CHECK(fixture.application.ExitRequested() == true);
    REQUIRE(fixture.application.PendingDataRootMigration().has_value());
    CHECK(std::filesystem::path(fixture.application.PendingDataRootMigration()->sourceDataRoot) ==
          (tempDir.Path() / L"current-root").lexically_normal());
    CHECK(std::filesystem::path(fixture.application.PendingDataRootMigration()->targetDataRoot) ==
          targetRoot.lexically_normal());
}

TEST_CASE("application row counts refresh when the attached content model reloads externally") {
    ApplicationControlRoutingFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);

    fixture.Initialize();

    CHECK(fixture.application.WindowRowCount() == 1);

    fixture.history.InsertText(L"beta", L"beta", false, 200);
    fixture.contentModel.Refresh();

    CHECK(fixture.application.WindowRowCount() == 2);
}
