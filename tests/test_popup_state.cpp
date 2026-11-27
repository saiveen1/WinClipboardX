#include <optional>
#include <vector>

#include <doctest/doctest.h>

#include "app/Application.h"
#include "app/Settings.h"
#include "core/PopupState.h"
#include "platform/HotkeyManager.h"
#include "platform/TrayIcon.h"
#include "ui/ListViewAdapter.h"
#include "ui/MainWindow.h"

TEST_CASE("popup state toggle and fresh open preserve tab/search while resetting selection") {
    winclipboardx::PopupState state;

    state.SwitchTab(winclipboardx::PopupTab::Favorites);
    state.SetSearch(L"clip");
    state.SetSelectedIndex(9);

    CHECK(state.ToggleVisible() == true);
    CHECK(state.IsVisible() == true);
    CHECK(state.ActiveTab() == winclipboardx::PopupTab::Favorites);
    CHECK(state.Search() == L"clip");
    CHECK(state.SelectedIndex() == 9);

    state.OpenFresh();

    CHECK(state.IsVisible() == true);
    CHECK(state.ActiveTab() == winclipboardx::PopupTab::Favorites);
    CHECK(state.Search() == L"clip");
    CHECK(state.SelectedIndex() == 0);
    CHECK(state.FocusTarget() == winclipboardx::PopupFocusTarget::List);

    state.Hide();

    CHECK(state.IsVisible() == false);
    CHECK(state.FocusTarget() == winclipboardx::PopupFocusTarget::None);
}

TEST_CASE("list view adapter clamps selection into the available row range") {
    winclipboardx::ListViewAdapter adapter;

    adapter.SetRowCount(3);
    adapter.ApplySelectedIndex(9);
    CHECK(adapter.RowCount() == 3);
    CHECK(adapter.SelectedIndex() == 2);

    adapter.SetRowCount(1);
    CHECK(adapter.SelectedIndex() == 0);

    adapter.SetRowCount(0);
    CHECK(adapter.RowCount() == 0);
    CHECK(adapter.SelectedIndex() == 0);
}

TEST_CASE("hotkey manager records parsed toggle hotkey intent without global registration") {
    winclipboardx::HotkeyManager manager;
    const auto hwnd = reinterpret_cast<HWND>(0x1234);

    CHECK(manager.RegisterToggleHotkey(hwnd, 7, L"Win+V") == true);
    CHECK(manager.HasRegistration() == true);
    CHECK(manager.LastRegistration().ownerWindow == hwnd);
    CHECK(manager.LastRegistration().id == 7);
    CHECK(manager.LastRegistration().modifiers == MOD_WIN);
    CHECK(manager.LastRegistration().virtualKey == static_cast<UINT>('V'));
    CHECK(manager.LastRegistration().hotkeyText == L"Win+V");

    manager.Unregister(hwnd, 7);
    CHECK(manager.HasRegistration() == false);
}

TEST_CASE("tray icon tracks shell installation intent without invoking the tray api") {
    winclipboardx::TrayIcon tray;
    const auto hwnd = reinterpret_cast<HWND>(0x5678);

    CHECK(tray.IsCreated() == false);
    CHECK(tray.Create(hwnd) == true);
    CHECK(tray.IsCreated() == true);
    CHECK(tray.OwnerWindow() == hwnd);

    tray.Destroy();
    CHECK(tray.IsCreated() == false);
    CHECK(tray.OwnerWindow() == nullptr);
}

TEST_CASE("main window emits activating show and hide requests") {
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

    CHECK(window.Create(nullptr) == true);
    window.SwitchTab(winclipboardx::PopupTab::Favorites);
    window.SetSearch(L"persisted");
    window.SetRowCount(4);
    window.TogglePopup();

    REQUIRE(showRequests.size() == 1);
    CHECK(showRequests[0].activate == true);
    CHECK(showRequests[0].focusTarget == winclipboardx::PopupFocusTarget::List);
    CHECK(showRequests[0].activeTab == winclipboardx::PopupTab::Favorites);
    CHECK(showRequests[0].search == L"persisted");
    CHECK(showRequests[0].selectedIndex == 0);
    CHECK(window.State().IsVisible() == true);

    window.HidePopup();

    CHECK(window.State().IsVisible() == false);
    CHECK(hideRequests == 1);

    window.SetSelectedIndex(3);
    window.OpenPopupFresh();

    REQUIRE(showRequests.size() == 2);
    CHECK(showRequests[1].activate == true);
    CHECK(showRequests[1].selectedIndex == 0);
    CHECK(window.State().SelectedIndex() == 0);
    CHECK(window.State().ActiveTab() == winclipboardx::PopupTab::Favorites);
    CHECK(window.State().Search() == L"persisted");
}

TEST_CASE("application initialize uses injected shell hooks and short-circuits on failure") {
    std::vector<std::string> callOrder;
    const auto hwnd = reinterpret_cast<HWND>(0x4321);

    winclipboardx::ApplicationHooks hooks;
    hooks.acquireSingleInstance = [&callOrder]() {
        callOrder.emplace_back("instance");
        return true;
    };
    hooks.createMainWindow = [&callOrder](HINSTANCE) {
        callOrder.emplace_back("window");
        return true;
    };
    hooks.mainWindowHandle = [hwnd]() {
        return hwnd;
    };
    hooks.createTrayIcon = [&callOrder, hwnd](HWND ownerWindow) {
        callOrder.emplace_back(ownerWindow == hwnd ? "tray" : "tray-bad");
        return true;
    };
    hooks.registerToggleHotkey = [&callOrder, hwnd](HWND ownerWindow, int id, const std::wstring& hotkeyText) {
        callOrder.emplace_back("hotkey");
        CHECK(ownerWindow == hwnd);
        CHECK(id == winclipboardx::Application::kToggleHotkeyId);
        CHECK(hotkeyText == L"Win+V");
        return true;
    };

    winclipboardx::Application app(nullptr, winclipboardx::Settings::Defaults(), hooks);

    CHECK(app.Initialize() == true);
    CHECK(callOrder == std::vector<std::string>{"instance", "window", "tray", "hotkey"});

    callOrder.clear();
    hooks.createMainWindow = [&callOrder](HINSTANCE) {
        callOrder.emplace_back("window");
        return false;
    };

    winclipboardx::Application failingApp(nullptr, winclipboardx::Settings::Defaults(), hooks);
    CHECK(failingApp.Initialize() == false);
    CHECK(callOrder == std::vector<std::string>{"instance", "window"});
}

TEST_CASE("main window routes popup key presses across selection, tab, search focus, and hide state") {
    std::vector<winclipboardx::MainWindowShowRequest> showRequests;

    winclipboardx::MainWindowCallbacks callbacks;
    callbacks.onShow = [&showRequests](const winclipboardx::MainWindowShowRequest& request) {
        showRequests.push_back(request);
    };

    winclipboardx::MainWindow window(callbacks);

    REQUIRE(window.Create(nullptr) == true);
    window.SetRowCount(3);
    window.ShowPopup();

    REQUIRE(showRequests.size() == 1);
    CHECK(window.RouteKeyDown(VK_DOWN) == true);
    CHECK(window.State().SelectedIndex() == 1);

    CHECK(window.RouteKeyDown(VK_UP) == true);
    CHECK(window.State().SelectedIndex() == 0);

    CHECK(window.RouteKeyDown(VK_TAB) == true);
    CHECK(window.State().ActiveTab() == winclipboardx::PopupTab::Favorites);
    CHECK(window.State().FocusTarget() == winclipboardx::PopupFocusTarget::List);

    CHECK(window.RouteKeyDown(VK_TAB, true) == true);
    REQUIRE(showRequests.size() == 2);
    CHECK(showRequests.back().activeTab == winclipboardx::PopupTab::Favorites);
    CHECK(showRequests.back().focusTarget == winclipboardx::PopupFocusTarget::Search);
    CHECK(window.State().FocusTarget() == winclipboardx::PopupFocusTarget::Search);

    CHECK(window.RouteKeyDown(VK_ESCAPE) == true);
    CHECK(window.State().IsVisible() == false);
    CHECK(window.RouteKeyDown(VK_DOWN) == false);
}

TEST_CASE("main window routes Ctrl+F into focused search even when the popup is hidden") {
    std::vector<winclipboardx::MainWindowShowRequest> showRequests;

    winclipboardx::MainWindowCallbacks callbacks;
    callbacks.onShow = [&showRequests](const winclipboardx::MainWindowShowRequest& request) {
        showRequests.push_back(request);
    };

    winclipboardx::MainWindow window(callbacks);

    REQUIRE(window.Create(nullptr) == true);
    window.SwitchTab(winclipboardx::PopupTab::Favorites);
    window.SetSearch(L"persisted");

    CHECK(window.RouteKeyDown('F', winclipboardx::MainWindowKeyModifiers{false, true}) == true);
    CHECK(window.State().IsVisible() == true);
    CHECK(window.State().ActiveTab() == winclipboardx::PopupTab::Favorites);
    CHECK(window.State().FocusTarget() == winclipboardx::PopupFocusTarget::Search);

    REQUIRE(showRequests.size() == 1);
    CHECK(showRequests.back().activeTab == winclipboardx::PopupTab::Favorites);
    CHECK(showRequests.back().focusTarget == winclipboardx::PopupFocusTarget::Search);
    CHECK(showRequests.back().search == L"persisted");
}

TEST_CASE("main window routes tab keys through an override seam before applying defaults") {
    std::vector<winclipboardx::MainWindowTabKeyRequest> tabRequests;
    std::vector<winclipboardx::MainWindowShowRequest> showRequests;

    winclipboardx::MainWindowCallbacks callbacks;
    callbacks.onShow = [&showRequests](const winclipboardx::MainWindowShowRequest& request) {
        showRequests.push_back(request);
    };
    callbacks.resolveTabKeyAction =
        [&tabRequests](const winclipboardx::MainWindowTabKeyRequest& request) {
            tabRequests.push_back(request);
            if (request.shiftPressed) {
                return std::optional{winclipboardx::MainWindowTabKeyAction::SwitchToPreviousTab};
            }

            return std::optional{winclipboardx::MainWindowTabKeyAction::FocusSearch};
        };

    winclipboardx::MainWindow window(callbacks);

    REQUIRE(window.Create(nullptr) == true);
    window.ShowPopup();

    CHECK(window.RouteKeyDown(VK_TAB) == true);
    CHECK(window.State().ActiveTab() == winclipboardx::PopupTab::History);
    CHECK(window.State().FocusTarget() == winclipboardx::PopupFocusTarget::Search);

    CHECK(window.RouteKeyDown(VK_TAB, true) == true);
    CHECK(window.State().ActiveTab() != winclipboardx::PopupTab::History);
    CHECK(window.State().FocusTarget() == winclipboardx::PopupFocusTarget::List);

    REQUIRE(tabRequests.size() == 2);
    CHECK(tabRequests[0].activeTab == winclipboardx::PopupTab::History);
    CHECK(tabRequests[0].focusTarget == winclipboardx::PopupFocusTarget::List);
    CHECK(tabRequests[0].shiftPressed == false);
    CHECK(tabRequests[1].activeTab == winclipboardx::PopupTab::History);
    CHECK(tabRequests[1].focusTarget == winclipboardx::PopupFocusTarget::Search);
    CHECK(tabRequests[1].shiftPressed == true);

    REQUIRE(showRequests.size() == 2);
    CHECK(showRequests.back().focusTarget == winclipboardx::PopupFocusTarget::Search);
}
