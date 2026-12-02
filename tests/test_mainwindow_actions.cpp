#include "ui/UiLanguage.h"
#include <doctest/doctest.h>

#include <windows.h>
#include <commctrl.h>

#include "app/ClipboardController.h"
#include "core/PasteService.h"
#include "platform/ClipboardWatcher.h"
#include "storage/Database.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryRepository.h"
#include "ui/FavoriteEditDialog.h"
#include "ui/MainWindow.h"
#include "ui/MainWindowContentModel.h"
#include "ui/PreviewWindow.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <system_error>
#include <vector>

namespace {

constexpr int kTestRowOuterPadding = 6;
constexpr int kTestRowActionTopInset = 10;
constexpr int kTestRowActionRightInset = 10;
constexpr int kTestRowActionButtonWidth = 34;
constexpr int kTestRowActionButtonHeight = 22;
constexpr int kTestRowActionButtonGap = 6;

void PumpWindowMessages(const int iterations = 12, const int delayMs = 20) {
    for (int index = 0; index < iterations; ++index) {
        MSG message{};
        while (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            ::TranslateMessage(&message);
            ::DispatchMessageW(&message);
        }
        ::Sleep(delayMs);
    }
}

void ActivatePopupWindow(HWND hwnd) {
    if (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) {
        ::ShowWindow(hwnd, SW_SHOW);
        ::SetForegroundWindow(hwnd);
        ::SetActiveWindow(hwnd);
    }
    PumpWindowMessages();
}

POINT RowActionPoint(const RECT& rowRect, const int actionIndex, const int actionCount) {
    RECT cardRect = rowRect;
    ::InflateRect(&cardRect, -kTestRowOuterPadding, -4);

    const auto totalWidth =
        (actionCount * kTestRowActionButtonWidth) + ((actionCount - 1) * kTestRowActionButtonGap);
    const auto groupLeft = cardRect.right - kTestRowActionRightInset - totalWidth;
    const auto buttonLeft = groupLeft + (actionIndex * (kTestRowActionButtonWidth + kTestRowActionButtonGap));
    const auto buttonTop = cardRect.top + kTestRowActionTopInset;

    return POINT{
        buttonLeft + (kTestRowActionButtonWidth / 2),
        buttonTop + (kTestRowActionButtonHeight / 2),
    };
}

bool IsListSurfacePixel(const COLORREF pixel) {
    return pixel != CLR_INVALID &&
           std::abs(static_cast<int>(GetRValue(pixel)) - 240) <= 3 &&
           std::abs(static_cast<int>(GetGValue(pixel)) - 244) <= 3 &&
           std::abs(static_cast<int>(GetBValue(pixel)) - 249) <= 3;
}

class RealPasteTargetWindow {
public:
    RealPasteTargetWindow() = default;

    ~RealPasteTargetWindow() {
        if (window_ != nullptr && ::IsWindow(window_) != FALSE) {
            ::DestroyWindow(window_);
        }
    }

    bool Create() {
        const auto instance = ::GetModuleHandleW(nullptr);
        if (instance == nullptr) {
            return false;
        }

        WNDCLASSW windowClass{};
        windowClass.lpfnWndProc = DefWindowProcW;
        windowClass.hInstance = instance;
        windowClass.lpszClassName = L"WinClipboardX.TestPasteTarget";
        windowClass.hCursor = ::LoadCursorW(nullptr, IDC_IBEAM);
        windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        ::RegisterClassW(&windowClass);

        window_ = ::CreateWindowExW(
            0,
            windowClass.lpszClassName,
            L"Paste Target",
            WS_OVERLAPPEDWINDOW | WS_VISIBLE,
            120,
            120,
            480,
            180,
            nullptr,
            nullptr,
            instance,
            nullptr);
        if (window_ == nullptr) {
            return false;
        }

        edit_ = ::CreateWindowExW(
            WS_EX_CLIENTEDGE,
            L"EDIT",
            L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
            16,
            16,
            420,
            28,
            window_,
            nullptr,
            instance,
            nullptr);
        return edit_ != nullptr;
    }

    void Activate() const {
        REQUIRE(window_ != nullptr);
        REQUIRE(edit_ != nullptr);
        ::ShowWindow(window_, SW_SHOW);
        ::SetForegroundWindow(window_);
        ::SetActiveWindow(window_);
        ::SetFocus(edit_);
        PumpWindowMessages();
    }

    std::wstring Text() const {
        const auto length = ::GetWindowTextLengthW(edit_);
        std::wstring text(static_cast<size_t>(length) + 1, L'\0');
        const auto copied = ::GetWindowTextW(edit_, text.data(), static_cast<int>(text.size()));
        text.resize(static_cast<size_t>(std::max(copied, 0)));
        return text;
    }

    HWND Handle() const noexcept {
        return window_;
    }

    HWND EditHandle() const noexcept {
        return edit_;
    }

private:
    HWND window_ = nullptr;
    HWND edit_ = nullptr;
};

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::wstring& leaf)
        : path_(std::filesystem::temp_directory_path() / L"winclipboardx-tests" / leaf) {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    const std::filesystem::path& Path() const {
        return path_;
    }

private:
    std::filesystem::path path_;
};

void WriteFixtureFile(const std::filesystem::path& path, const std::vector<unsigned char>& bytes) {
    std::ofstream stream(path, std::ios::binary);
    stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

struct WindowActionFixture {
    WindowActionFixture()
        : db(winclipboardx::Database::OpenInMemory()),
          history(*db),
          favorites(*db),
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
          model(controller) {}

    void AttachWindow() {
        REQUIRE(window.Create(nullptr) == true);
        window.AttachContentModel(&model);
    }

    std::unique_ptr<winclipboardx::Database> db;
    winclipboardx::HistoryRepository history;
    winclipboardx::FavoritesRepository favorites;
    winclipboardx::ClipboardWatcher watcher;
    std::vector<std::wstring> writtenTexts;
    int pasteInvocations = 0;
    winclipboardx::PasteService pasteService;
    winclipboardx::ClipboardController controller;
    winclipboardx::MainWindowContentModel model;
    winclipboardx::MainWindow window;
};

struct WindowControlSyncFixture {
    WindowControlSyncFixture()
        : db(winclipboardx::Database::OpenInMemory()),
          history(*db),
          favorites(*db),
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
          model(controller),
          window({}, BuildHooks()) {}

    winclipboardx::MainWindowPlatformHooks BuildHooks() {
        winclipboardx::MainWindowPlatformHooks hooks;
        hooks.createWindow = [this](HINSTANCE) {
            return windowHandle;
        };
        hooks.createChildControl = [this](const winclipboardx::MainWindowChildControlRequest& request) {
            childRequests.push_back(request);
            return childRequests.size() == 1 ? searchHandle : listHandle;
        };
        hooks.setControlText = [this](const winclipboardx::MainWindowTextControlUpdate& request) {
            textUpdates.push_back(request);
        };
        hooks.syncListContent = [this](const winclipboardx::MainWindowListControlUpdate& request) {
            listUpdates.push_back(request);
        };
        hooks.invalidateControl = [this](const winclipboardx::MainWindowInvalidateRequest& request) {
            invalidateRequests.push_back(request);
        };
        return hooks;
    }

    void AttachWindow() {
        REQUIRE(window.Create(nullptr) == true);
        window.AttachContentModel(&model);
    }

    std::vector<std::wstring> ActiveHistoryTexts() const {
        std::vector<std::wstring> texts;
        for (const auto& item : model.HistoryPage().items) {
            texts.push_back(item.textContent);
        }
        return texts;
    }

    std::unique_ptr<winclipboardx::Database> db;
    winclipboardx::HistoryRepository history;
    winclipboardx::FavoritesRepository favorites;
    winclipboardx::ClipboardWatcher watcher;
    std::vector<std::wstring> writtenTexts;
    int pasteInvocations = 0;
    winclipboardx::PasteService pasteService;
    winclipboardx::ClipboardController controller;
    winclipboardx::MainWindowContentModel model;
    std::vector<winclipboardx::MainWindowChildControlRequest> childRequests;
    std::vector<winclipboardx::MainWindowTextControlUpdate> textUpdates;
    std::vector<winclipboardx::MainWindowListControlUpdate> listUpdates;
    std::vector<winclipboardx::MainWindowInvalidateRequest> invalidateRequests;
    const HWND windowHandle = reinterpret_cast<HWND>(0x8100);
    const HWND searchHandle = reinterpret_cast<HWND>(0x8101);
    const HWND listHandle = reinterpret_cast<HWND>(0x8102);
    winclipboardx::MainWindow window;
};

struct FavoriteToolbarMenuFixture {
    FavoriteToolbarMenuFixture()
        : db(winclipboardx::Database::OpenInMemory()),
          history(*db),
          favorites(*db),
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
          model(controller),
          window({}, BuildHooks()) {}

    winclipboardx::MainWindowPlatformHooks BuildHooks() {
        winclipboardx::MainWindowPlatformHooks hooks;
        hooks.createWindow = [this](HINSTANCE) {
            return windowHandle;
        };
        hooks.createChildControl = [this](const winclipboardx::MainWindowChildControlRequest& request) {
            childRequests.push_back(request);
            return childRequests.size() == 1 ? searchHandle : listHandle;
        };
        hooks.setControlText = [this](const winclipboardx::MainWindowTextControlUpdate& request) {
            textUpdates.push_back(request);
        };
        hooks.syncListContent = [this](const winclipboardx::MainWindowListControlUpdate& request) {
            listUpdates.push_back(request);
        };
        hooks.showPopupMenu = [this](const winclipboardx::MainWindowPopupMenuRequest& request) {
            popupMenuRequests.push_back(request);
            if (popupMenuResponder) {
                return popupMenuResponder(request);
            }
            return std::optional<UINT>{};
        };
        return hooks;
    }

    void AttachWindow() {
        REQUIRE(window.Create(nullptr) == true);
        window.AttachContentModel(&model);
    }

    std::unique_ptr<winclipboardx::Database> db;
    winclipboardx::HistoryRepository history;
    winclipboardx::FavoritesRepository favorites;
    winclipboardx::ClipboardWatcher watcher;
    std::vector<std::wstring> writtenTexts;
    int pasteInvocations = 0;
    winclipboardx::PasteService pasteService;
    winclipboardx::ClipboardController controller;
    winclipboardx::MainWindowContentModel model;
    std::vector<winclipboardx::MainWindowChildControlRequest> childRequests;
    std::vector<winclipboardx::MainWindowTextControlUpdate> textUpdates;
    std::vector<winclipboardx::MainWindowListControlUpdate> listUpdates;
    std::vector<winclipboardx::MainWindowPopupMenuRequest> popupMenuRequests;
    std::function<std::optional<UINT>(const winclipboardx::MainWindowPopupMenuRequest&)> popupMenuResponder;
    const HWND windowHandle = reinterpret_cast<HWND>(0x8110);
    const HWND searchHandle = reinterpret_cast<HWND>(0x8111);
    const HWND listHandle = reinterpret_cast<HWND>(0x8112);
    winclipboardx::MainWindow window;
};

struct WindowInteractionFixture {
    WindowInteractionFixture()
        : db(winclipboardx::Database::OpenInMemory()),
          history(*db),
          favorites(*db),
          pasteService(
              history,
              watcher,
              [this](const winclipboardx::HistoryItem& item) {
                  pastedItems.push_back(item);
                  return true;
              },
              [this]() {
                  ++pasteInvocations;
                  return true;
              }),
          controller(history, favorites, pasteService),
          model(controller),
          previewWindow(BuildPreviewCallbacks()),
          window({}, BuildHooks()) {}

    winclipboardx::PreviewWindowCallbacks BuildPreviewCallbacks() {
        winclipboardx::PreviewWindowCallbacks callbacks;
        callbacks.onShow = [this](const winclipboardx::PreviewWindowShowRequest& request) {
            previewShowRequests.push_back(request);
        };
        callbacks.onHide = [this]() {
            ++previewHideRequests;
        };
        return callbacks;
    }

    winclipboardx::MainWindowPlatformHooks BuildHooks() {
        winclipboardx::MainWindowPlatformHooks hooks;
        hooks.createWindow = [this](HINSTANCE) {
            return windowHandle;
        };
        hooks.createChildControl = [this](const winclipboardx::MainWindowChildControlRequest& request) {
            childRequests.push_back(request);
            return childRequests.size() == 1 ? searchHandle : listHandle;
        };
        hooks.setControlText = [this](const winclipboardx::MainWindowTextControlUpdate& request) {
            textUpdates.push_back(request);
            controlSearchText = request.text;
        };
        hooks.syncListContent = [this](const winclipboardx::MainWindowListControlUpdate& request) {
            listUpdates.push_back(request);
        };
        hooks.readControlText = [this](HWND) {
            return controlSearchText;
        };
        hooks.readListSelection = [this](HWND) {
            return controlListSelection;
        };
        return hooks;
    }

    void AttachWindow() {
        REQUIRE(previewWindow.Create(nullptr) == true);
        REQUIRE(window.Create(nullptr) == true);
        window.AttachPreviewWindow(&previewWindow);
        window.AttachContentModel(&model);
    }

    std::unique_ptr<winclipboardx::Database> db;
    winclipboardx::HistoryRepository history;
    winclipboardx::FavoritesRepository favorites;
    winclipboardx::ClipboardWatcher watcher;
    std::vector<winclipboardx::HistoryItem> pastedItems;
    int pasteInvocations = 0;
    winclipboardx::PasteService pasteService;
    winclipboardx::ClipboardController controller;
    winclipboardx::MainWindowContentModel model;
    std::wstring controlSearchText;
    int controlListSelection = 0;
    std::vector<winclipboardx::MainWindowChildControlRequest> childRequests;
    std::vector<winclipboardx::MainWindowTextControlUpdate> textUpdates;
    std::vector<winclipboardx::MainWindowListControlUpdate> listUpdates;
    std::vector<winclipboardx::PreviewWindowShowRequest> previewShowRequests;
    int previewHideRequests = 0;
    const HWND windowHandle = reinterpret_cast<HWND>(0x8200);
    const HWND searchHandle = reinterpret_cast<HWND>(0x8201);
    const HWND listHandle = reinterpret_cast<HWND>(0x8202);
    winclipboardx::PreviewWindow previewWindow;
    winclipboardx::MainWindow window;
};

struct PasteTargetRestoreFixture {
    PasteTargetRestoreFixture()
        : db(winclipboardx::Database::OpenInMemory()),
          history(*db),
          favorites(*db),
          pasteService(
              history,
              watcher,
              [this](const winclipboardx::HistoryItem& item) {
                  pastedTexts.push_back(item.textContent);
                  return true;
              },
              [this]() {
                  ++pasteInvocations;
                  restoredBeforePaste =
                      std::find(foregroundRestores.begin(), foregroundRestores.end(), targetWindowHandle) != foregroundRestores.end();
                  return restoredBeforePaste;
              }),
          controller(history, favorites, pasteService),
          model(controller),
          window({}, BuildHooks()) {}

    winclipboardx::MainWindowPlatformHooks BuildHooks() {
        winclipboardx::MainWindowPlatformHooks hooks;
        hooks.createWindow = [this](HINSTANCE) {
            return windowHandle;
        };
        hooks.createChildControl = [this](const winclipboardx::MainWindowChildControlRequest& request) {
            childRequests.push_back(request);
            return childRequests.size() == 1 ? searchHandle : listHandle;
        };
        hooks.setControlText = [this](const winclipboardx::MainWindowTextControlUpdate& request) {
            textUpdates.push_back(request);
        };
        hooks.syncListContent = [this](const winclipboardx::MainWindowListControlUpdate& request) {
            listUpdates.push_back(request);
        };
        hooks.getForegroundWindow = [this]() {
            return currentForegroundWindow;
        };
        hooks.setForegroundWindow = [this](HWND handle) {
            foregroundRestores.push_back(handle);
            currentForegroundWindow = handle;
            return handle == targetWindowHandle;
        };
        hooks.setActiveWindow = [this](HWND handle) {
            activatedWindows.push_back(handle);
            currentForegroundWindow = handle;
            return handle;
        };
        return hooks;
    }

    void AttachWindow() {
        REQUIRE(window.Create(nullptr) == true);
        window.AttachContentModel(&model);
    }

    std::unique_ptr<winclipboardx::Database> db;
    winclipboardx::HistoryRepository history;
    winclipboardx::FavoritesRepository favorites;
    winclipboardx::ClipboardWatcher watcher;
    std::vector<std::wstring> pastedTexts;
    int pasteInvocations = 0;
    bool restoredBeforePaste = false;
    winclipboardx::PasteService pasteService;
    winclipboardx::ClipboardController controller;
    winclipboardx::MainWindowContentModel model;
    std::vector<winclipboardx::MainWindowChildControlRequest> childRequests;
    std::vector<winclipboardx::MainWindowTextControlUpdate> textUpdates;
    std::vector<winclipboardx::MainWindowListControlUpdate> listUpdates;
    std::vector<HWND> foregroundRestores;
    std::vector<HWND> activatedWindows;
    HWND currentForegroundWindow = reinterpret_cast<HWND>(0x8303);
    const HWND targetWindowHandle = reinterpret_cast<HWND>(0x8303);
    const HWND windowHandle = reinterpret_cast<HWND>(0x8300);
    const HWND searchHandle = reinterpret_cast<HWND>(0x8301);
    const HWND listHandle = reinterpret_cast<HWND>(0x8302);
    winclipboardx::MainWindow window;
};

}  // namespace

TEST_CASE("list view adapter stores row texts with a clamped selection snapshot") {
    winclipboardx::ListViewAdapter adapter;

    adapter.SetItems({
        {L"alpha", L"text"},
        {L"beta", L"image"},
    });
    adapter.ApplySelectedIndex(9);

    CHECK(adapter.RowCount() == 2);
    CHECK(adapter.SelectedIndex() == 1);
    CHECK(adapter.RowTexts() == std::vector<std::wstring>{L"alpha", L"beta"});
    REQUIRE(adapter.Columns().size() == 1);
    CHECK(adapter.Columns()[0].title == L"Clipboard");
    REQUIRE(adapter.Rows().size() == 2);
    CHECK(adapter.Rows()[0].primaryText == L"alpha");
    CHECK(adapter.Rows()[0].secondaryText == L"text");
    CHECK(adapter.Rows()[1].primaryText == L"beta");
    CHECK(adapter.Rows()[1].secondaryText == L"image");

    const auto snapshot = adapter.Snapshot();
    REQUIRE(snapshot.columns.size() == 1);
    CHECK(snapshot.columns[0].title == L"Clipboard");
    REQUIRE(snapshot.rows.size() == 2);
    CHECK(snapshot.rows[0].primaryText == L"alpha");
    CHECK(snapshot.rows[0].secondaryText == L"text");
    CHECK(snapshot.rows[1].primaryText == L"beta");
    CHECK(snapshot.rows[1].secondaryText == L"image");
    CHECK(snapshot.rowTexts == std::vector<std::wstring>{L"alpha", L"beta"});
    CHECK(snapshot.selectedIndex == 1);

    adapter.SetRowCount(1);
    CHECK(adapter.RowTexts() == std::vector<std::wstring>{L"alpha"});
    CHECK(adapter.SelectedIndex() == 0);
}

TEST_CASE("main window requests an owner-data list view for native list controls") {
    WindowControlSyncFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);

    fixture.AttachWindow();

    REQUIRE(fixture.childRequests.size() == 2);
    CHECK((fixture.childRequests[1].style & LVS_OWNERDATA) != 0);
}

TEST_CASE("main window shared list invalidation path avoids background erase") {
    WindowControlSyncFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);

    fixture.AttachWindow();
    fixture.invalidateRequests.clear();

    fixture.window.SetImageStoreRoot(L"E:\\Cache\\WinClipboardX");

    REQUIRE(fixture.invalidateRequests.empty() == false);
    CHECK(fixture.invalidateRequests.back().control == fixture.listHandle);
    CHECK(fixture.invalidateRequests.back().eraseBackground == false);
    CHECK(fixture.invalidateRequests.back().bounds.has_value() == false);
}

TEST_CASE("main window executes the selected history item through the controller in headless mode") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.AttachWindow();

    CHECK(fixture.window.Handle() == nullptr);
    fixture.window.ShowPopup();
    fixture.window.SetSelectedIndex(0);

    CHECK(fixture.window.ExecuteSelectedHistoryItem(true, 300) == true);
    CHECK(fixture.writtenTexts == std::vector<std::wstring>{L"alpha"});
    CHECK(fixture.pasteInvocations == 1);
    CHECK(fixture.window.State().IsVisible() == false);
    CHECK(fixture.window.PlatformState().hideRequestCount == 1);
}

TEST_CASE("main window routes the Enter key into executing the selected history item in headless mode") {
    WindowInteractionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.AttachWindow();

    fixture.window.ShowPopup();
    fixture.window.SetSelectedIndex(0);

    CHECK(fixture.window.RouteKeyDown(VK_RETURN, false, 300) == true);
    REQUIRE(fixture.pastedItems.size() == 1);
    CHECK(fixture.pastedItems[0].textContent == L"alpha");
    CHECK(fixture.pasteInvocations == 1);
    CHECK(fixture.window.State().IsVisible() == false);
    CHECK(fixture.window.PlatformState().hideRequestCount == 1);
}

TEST_CASE("main window content model executes the active item on history and favorites tabs") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.favorites.InsertText(L"fav-1", L"OTP", L"Bank", L"123456", L"All", 200);

    fixture.model.Refresh();
    CHECK(fixture.model.ExecuteItemAt(0, true, 300) == true);

    fixture.model.SwitchTab(winclipboardx::PopupTab::Favorites);
    CHECK(fixture.model.ExecuteItemAt(0, true, 400) == true);

    CHECK(fixture.writtenTexts == std::vector<std::wstring>{L"alpha", L"123456"});
    CHECK(fixture.pasteInvocations == 2);
}

TEST_CASE("main window executes the selected favorite item through the generic execute path in headless mode") {
    WindowActionFixture fixture;
    fixture.favorites.InsertText(L"fav-1", L"OTP", L"Bank", L"123456", L"All", 100);
    fixture.AttachWindow();

    CHECK(fixture.window.Handle() == nullptr);
    fixture.window.SwitchTab(winclipboardx::PopupTab::Favorites);
    fixture.window.ShowPopup();
    fixture.window.SetSelectedIndex(0);

    CHECK(fixture.window.ExecuteSelectedItem(true, 300) == true);
    CHECK(fixture.writtenTexts == std::vector<std::wstring>{L"123456"});
    CHECK(fixture.pasteInvocations == 1);
    CHECK(fixture.window.State().IsVisible() == false);
    CHECK(fixture.window.PlatformState().hideRequestCount == 1);
}

TEST_CASE("main window toggles favorite on the selected history item through the controller") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"hello", L"hello", false, 100);
    fixture.AttachWindow();

    const auto added = fixture.window.ToggleFavoriteOnSelectedHistoryItem(200);
    const auto removed = fixture.window.ToggleFavoriteOnSelectedHistoryItem(300);

    REQUIRE(added.has_value());
    CHECK(added->isFavorite == true);
    REQUIRE(added->favorite.has_value());
    CHECK(added->favorite->title == L"hello");
    CHECK(added->favorite->textContent == L"hello");

    REQUIRE(removed.has_value());
    CHECK(removed->isFavorite == false);
    CHECK(removed->favorite.has_value() == false);
    CHECK(fixture.favorites.SearchPage(0, 10, L"hello").empty());
    CHECK(fixture.window.PlatformState().hideRequestCount == 0);
}

TEST_CASE("main window returns selected item metadata for the current active page") {
    WindowActionFixture fixture;
    const auto historyId = fixture.history.InsertText(L"clip", L"clip", false, 100);
    fixture.favorites.InsertText(L"fav-1", L"Address", L"Shipping", L"123 Main", L"All", 200);
    fixture.AttachWindow();

    const auto historyMetadata = fixture.window.GetSelectedItemMetadata();

    REQUIRE(historyMetadata.has_value());
    CHECK(historyMetadata->tab == winclipboardx::PopupTab::History);
    REQUIRE(historyMetadata->historyId.has_value());
    CHECK(*historyMetadata->historyId == historyId);
    CHECK(historyMetadata->favoriteId.has_value() == false);
    CHECK(historyMetadata->title == L"");
    CHECK(historyMetadata->note == L"");
    CHECK(historyMetadata->textContent == L"clip");

    fixture.window.SwitchTab(winclipboardx::PopupTab::Favorites);

    const auto favoriteMetadata = fixture.window.GetSelectedItemMetadata();

    REQUIRE(favoriteMetadata.has_value());
    CHECK(favoriteMetadata->tab == winclipboardx::PopupTab::Favorites);
    CHECK(favoriteMetadata->historyId.has_value() == false);
    REQUIRE(favoriteMetadata->favoriteId.has_value());
    CHECK(*favoriteMetadata->favoriteId == L"fav-1");
    CHECK(favoriteMetadata->title == L"Address");
    CHECK(favoriteMetadata->note == L"Shipping");
    CHECK(favoriteMetadata->textContent == L"123 Main");
}

TEST_CASE("main window favorites rows prefer title first and keep detail text available in the list adapter") {
    WindowActionFixture fixture;
    fixture.favorites.InsertText(L"fav-1", L"Address title", L"Shipping note", L"123 Main Street", L"All", 200);
    fixture.AttachWindow();

    fixture.window.SwitchTab(winclipboardx::PopupTab::Favorites);

    REQUIRE(fixture.window.ListAdapter().Rows().size() == 1);
    CHECK(fixture.window.ListAdapter().Rows()[0].primaryText == L"Address title");
    CHECK(fixture.window.ListAdapter().Rows()[0].secondaryText == L"Shipping note");
}

TEST_CASE("main window edits the selected favorite through a headless-safe dialog path") {
    WindowActionFixture fixture;
    fixture.favorites.InsertText(L"fav-1", L"Before", L"Keep me", L"123456", L"All", 100);
    fixture.AttachWindow();
    fixture.window.SwitchTab(winclipboardx::PopupTab::Favorites);

    bool presenterCalled = false;
    winclipboardx::FavoriteEditDialog dialog(
        [&presenterCalled](const winclipboardx::FavoriteEditDialogIntent& intent,
                           winclipboardx::FavoriteEditDialogState& state) {
            presenterCalled = true;
            CHECK(intent.ownerWindow == nullptr);
            CHECK(intent.initialState.title == L"Before");
            CHECK(intent.initialState.note == L"Keep me");
            CHECK(intent.initialState.textContent == L"123456");
            state.title = L"After";
            state.note = L"Edited";
            state.textContent = L"654321";
            return true;
        });

    const auto updated = fixture.window.EditSelectedFavorite(dialog);

    REQUIRE(updated.has_value());
    CHECK(presenterCalled == true);
    CHECK(dialog.HasIntent() == true);
    CHECK(dialog.LastIntent().ownerWindow == nullptr);
    CHECK(updated->id == L"fav-1");
    CHECK(updated->title == L"After");
    CHECK(updated->note == L"Edited");
    CHECK(updated->textContent == L"654321");

    const auto stored = fixture.favorites.GetById(L"fav-1");
    REQUIRE(stored.has_value());
    CHECK(stored->title == L"After");
    CHECK(stored->note == L"Edited");
    CHECK(stored->textContent == L"654321");

    const auto selected = fixture.window.GetSelectedItemMetadata();
    REQUIRE(selected.has_value());
    CHECK(selected->favoriteId == std::optional<std::wstring>{L"fav-1"});
    CHECK(selected->title == L"After");
    CHECK(selected->note == L"Edited");
    CHECK(selected->textContent == L"654321");
}

TEST_CASE("main window routes Ctrl+D and F2 through headless-safe favorite actions") {
    std::unique_ptr<winclipboardx::Database> db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::FavoritesRepository favorites(*db);
    winclipboardx::ClipboardWatcher watcher;
    std::vector<std::wstring> writtenTexts;
    int pasteInvocations = 0;
    winclipboardx::PasteService pasteService(
        history,
        watcher,
        [&writtenTexts](const winclipboardx::HistoryItem& item) {
            writtenTexts.push_back(item.textContent);
            return true;
        },
        [&pasteInvocations]() {
            ++pasteInvocations;
            return true;
        });
    winclipboardx::ClipboardController controller(history, favorites, pasteService);
    winclipboardx::MainWindowContentModel model(controller);
    bool presenterCalled = false;

    winclipboardx::MainWindowCallbacks callbacks;
    callbacks.presentFavoriteEditDialog =
        [&presenterCalled](const winclipboardx::FavoriteEditDialogIntent& intent,
                           winclipboardx::FavoriteEditDialogState& state) {
            presenterCalled = true;
            CHECK(intent.ownerWindow == nullptr);
            CHECK(intent.initialState.title == L"Before");
            CHECK(intent.initialState.note == L"Keep me");
            CHECK(intent.initialState.textContent == L"123456");
            state.title = L"After";
            state.note = L"Edited";
            state.textContent = L"654321";
            return true;
        };

    winclipboardx::MainWindow window(callbacks);
    history.InsertText(L"alpha", L"alpha", false, 100);
    favorites.InsertText(L"fav-1", L"Before", L"Keep me", L"123456", L"All", 200);

    REQUIRE(window.Create(nullptr) == true);
    window.AttachContentModel(&model);
    window.ShowPopup();

    CHECK(window.RouteKeyDown('D', winclipboardx::MainWindowKeyModifiers{false, true}, 300) == true);
    const auto addedFavorites = favorites.SearchPage(0, 10, L"alpha");
    REQUIRE(addedFavorites.size() == 1);
    CHECK(addedFavorites.front().textContent == L"alpha");
    CHECK(window.State().IsVisible() == true);

    window.SwitchTab(winclipboardx::PopupTab::Favorites);
    window.SetSearch(L"123456");
    window.SetSelectedIndex(0);

    CHECK(window.RouteKeyDown(VK_F2, winclipboardx::MainWindowKeyModifiers{}, 400) == true);
    CHECK(presenterCalled == true);

    const auto stored = favorites.GetById(L"fav-1");
    REQUIRE(stored.has_value());
    CHECK(stored->title == L"After");
    CHECK(stored->note == L"Edited");
    CHECK(stored->textContent == L"654321");
    CHECK(writtenTexts.empty());
    CHECK(pasteInvocations == 0);
}

TEST_CASE("main window routes header clicks into images and favorites tabs") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertImage(L"images\\original\\cat-shot.png", L"images\\thumbs\\cat-shot.png", L"image:cat", false, 200);
    fixture.favorites.InsertText(L"fav-1", L"OTP", L"Bank", L"123456", L"All", 300);
    fixture.AttachWindow();
    fixture.window.ShowPopup();

    CHECK(fixture.window.RoutePointerUp(POINT{130, 62}) == true);
    CHECK(fixture.window.State().ActiveTab() == winclipboardx::PopupTab::Images);
    CHECK(fixture.window.ListAdapter().RowTexts() == std::vector<std::wstring>{L"cat-shot.png"});

    CHECK(fixture.window.RoutePointerUp(POINT{230, 62}) == true);
    CHECK(fixture.window.State().ActiveTab() == winclipboardx::PopupTab::Favorites);
    CHECK(fixture.window.ListAdapter().RowTexts() == std::vector<std::wstring>{L"OTP"});
}

TEST_CASE("main window ignores the removed header favorite action on history") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.AttachWindow();
    fixture.window.ShowPopup();

    CHECK(fixture.window.RoutePointerUp(POINT{390, 62}, 300) == false);

    CHECK(fixture.favorites.SearchPage(0, 10, L"alpha").empty());
    CHECK(fixture.window.State().ActiveTab() == winclipboardx::PopupTab::History);
}

TEST_CASE("px1593 main window favorites sort menu applies most used without mutating the favorite") {
    FavoriteToolbarMenuFixture fixture;
    fixture.favorites.InsertText(L"fav-1", L"OTP", L"Bank", L"123456", L"All", 100);
    fixture.popupMenuResponder = [](const winclipboardx::MainWindowPopupMenuRequest& request) {
        CHECK(request.items.size() == 2);
        CHECK(request.items[0].label == winclipboardx::UiText(L"Updated", L"最近更新"));
        CHECK(request.items[0].checked == true);
        CHECK(request.items[1].label == winclipboardx::UiText(L"Most used", L"最常使用"));
        CHECK(request.items[1].checked == false);
        const auto selected = std::find_if(
            request.items.begin(),
            request.items.end(),
            [](const winclipboardx::MainWindowPopupMenuItem& item) {
                return item.label == winclipboardx::UiText(L"Most used", L"最常使用");
            });
        REQUIRE(selected != request.items.end());
        return std::optional<UINT>(selected->id);
    };
    fixture.AttachWindow();
    fixture.window.SwitchTab(winclipboardx::PopupTab::Favorites);
    fixture.window.ShowPopup();

    CHECK(fixture.model.FavoriteSortModeSelection() == winclipboardx::FavoriteSortMode::RecentUpdated);
    CHECK(fixture.window.RoutePointerUp(POINT{390, 62}, 300) == true);
    CHECK(fixture.popupMenuRequests.size() == 1);
    CHECK(fixture.model.FavoriteSortModeSelection() == winclipboardx::FavoriteSortMode::RecentlyUsed);

    const auto storedFavorite = fixture.favorites.GetById(L"fav-1");
    REQUIRE(storedFavorite.has_value());
    CHECK(storedFavorite->title == L"OTP");
    CHECK(fixture.window.State().ActiveTab() == winclipboardx::PopupTab::Favorites);
    CHECK(fixture.window.ListAdapter().RowCount() == 1);
}

TEST_CASE("px1593 favorites group menu keeps All and 全部 distinct from all groups") {
    FavoriteToolbarMenuFixture fixture;
    fixture.favorites.InsertText(L"fav-1", L"English group", L"", L"alpha", L"All", 100);
    fixture.favorites.InsertText(L"fav-2", L"Chinese group", L"", L"beta", L"全部", 200);
    const std::vector<std::wstring> labels{winclipboardx::UiText(L"All groups", L"全部分组"), L"All", L"全部"};
    size_t selected = 0, checked = 0;
    fixture.popupMenuResponder = [&](const winclipboardx::MainWindowPopupMenuRequest& request) {
        REQUIRE(request.items.size() == labels.size());
        for (size_t i = 0; i < labels.size(); ++i) {
            CHECK(request.items[i].label == labels[i]);
            CHECK(request.items[i].checked == (i == checked));
        }
        return std::optional<UINT>(request.items[selected].id);
    };
    fixture.AttachWindow();
    fixture.window.SwitchTab(winclipboardx::PopupTab::Favorites);
    fixture.window.ShowPopup();

    CHECK(fixture.model.FavoriteGroupFilter().empty());
    for (const auto index : {1, 2, 0}) {
        selected = index;
        REQUIRE(fixture.window.RoutePointerUp(POINT{320, 62}, 300));
        CHECK(fixture.model.FavoriteGroupFilter() == (selected ? labels[selected] : L""));
        CHECK(fixture.window.ListAdapter().RowCount() == (selected ? 1 : 2));
        checked = selected;
    }
}

TEST_CASE("px1593 main window hides the favorites group menu when there are no named groups") {
    FavoriteToolbarMenuFixture fixture;
    fixture.favorites.InsertText(L"fav-1", L"OTP", L"Bank", L"123456", L"", 100);
    fixture.AttachWindow();
    fixture.window.SwitchTab(winclipboardx::PopupTab::Favorites);
    fixture.window.ShowPopup();

    CHECK(fixture.window.RoutePointerUp(POINT{320, 62}, 300) == false);
    CHECK(fixture.popupMenuRequests.empty());
}

TEST_CASE("main window restores the pre-popup foreground window before executing paste") {
    PasteTargetRestoreFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.AttachWindow();
    fixture.window.ShowPopup();

    CHECK(fixture.window.ExecuteSelectedItem(true, 300) == true);
    CHECK(fixture.pasteInvocations == 1);
    CHECK(fixture.restoredBeforePaste == true);
    CHECK(fixture.foregroundRestores == std::vector<HWND>{fixture.targetWindowHandle});
    CHECK(fixture.activatedWindows == std::vector<HWND>{fixture.targetWindowHandle});
    CHECK(fixture.pastedTexts == std::vector<std::wstring>{L"alpha"});
}

TEST_CASE("main window deletes the selected favorite with Delete and refreshes the page") {
    WindowActionFixture fixture;
    fixture.favorites.InsertText(L"fav-1", L"First", L"", L"alpha", L"All", 100);
    fixture.favorites.InsertText(L"fav-2", L"Second", L"", L"beta", L"All", 200);
    fixture.AttachWindow();
    fixture.window.SwitchTab(winclipboardx::PopupTab::Favorites);
    fixture.window.ShowPopup();

    CHECK(fixture.window.RouteKeyDown(VK_DELETE) == true);
    CHECK(fixture.favorites.GetById(L"fav-2").has_value() == false);
    CHECK(fixture.favorites.GetById(L"fav-1").has_value() == true);
    CHECK(fixture.window.ListAdapter().RowCount() == 1);
}

TEST_CASE("main window deletes the selected history item with Delete and refreshes the page") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);
    fixture.AttachWindow();
    fixture.window.ShowPopup();

    CHECK(fixture.window.RouteKeyDown(VK_DELETE) == true);
    CHECK(fixture.history.GetById(2).has_value() == false);
    CHECK(fixture.window.ListAdapter().RowCount() == 1);
    REQUIRE(fixture.window.ListAdapter().RowTexts().size() == 1);
    CHECK(fixture.window.ListAdapter().RowTexts().front() == L"alpha");
}

TEST_CASE("main window keeps the popup visible after a successful paste when hide after paste is disabled") {
    WindowInteractionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.AttachWindow();
    fixture.window.SetHideAfterPaste(false);

    fixture.window.ShowPopup();
    fixture.window.SetSelectedIndex(0);

    CHECK(fixture.window.RouteKeyDown(VK_RETURN, false, 300) == true);
    REQUIRE(fixture.pastedItems.size() == 1);
    CHECK(fixture.pastedItems[0].textContent == L"alpha");
    CHECK(fixture.window.State().IsVisible() == true);
    CHECK(fixture.window.PlatformState().hideRequestCount == 0);
}

TEST_CASE("main window pushes active content-model text and selection into the child control layer") {
    WindowControlSyncFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);

    fixture.AttachWindow();

    REQUIRE(fixture.childRequests.size() == 2);
    CHECK(fixture.childRequests[0].className == L"EDIT");
    CHECK(fixture.childRequests[1].className == WC_LISTVIEWW);
    REQUIRE(fixture.textUpdates.empty() == false);
    CHECK(fixture.textUpdates.back().control == fixture.searchHandle);
    CHECK(fixture.textUpdates.back().text == L"");
    REQUIRE(fixture.listUpdates.empty() == false);
    CHECK(fixture.listUpdates.back().control == fixture.listHandle);
    REQUIRE(fixture.listUpdates.back().content.columns.size() == 1);
    CHECK(fixture.listUpdates.back().content.columns[0].title == L"Clipboard");
    CHECK(fixture.window.ListAdapter().RowTexts() == fixture.ActiveHistoryTexts());
    REQUIRE(fixture.listUpdates.back().content.rows.size() == 2);
    CHECK(fixture.listUpdates.back().content.rows[0].primaryText == L"beta");
    CHECK(fixture.listUpdates.back().content.rows[1].primaryText == L"alpha");
    CHECK(fixture.listUpdates.back().content.rowTexts == fixture.ActiveHistoryTexts());
    CHECK(fixture.listUpdates.back().content.selectedIndex == 0);

    fixture.window.SetSelectedIndex(1);

    REQUIRE(fixture.listUpdates.empty() == false);
    CHECK(fixture.listUpdates.back().content.selectedIndex == 1);

    fixture.window.SetSearch(L"alpha");

    REQUIRE(fixture.textUpdates.empty() == false);
    CHECK(fixture.textUpdates.back().control == fixture.searchHandle);
    CHECK(fixture.textUpdates.back().text == L"alpha");
    CHECK(fixture.window.ListAdapter().RowTexts() == fixture.ActiveHistoryTexts());
    CHECK(fixture.listUpdates.back().content.rowTexts == fixture.ActiveHistoryTexts());
    CHECK(fixture.listUpdates.back().content.selectedIndex == 0);
}

TEST_CASE("selected clipped text previews the full original instead of the search snippet") {
    WindowInteractionFixture fixture;
    const std::wstring body = std::wstring(600, L'a') + L"\nneedle & value\n" + std::wstring(80, L'z');
    fixture.history.InsertText(body, L"long", false, 100);
    fixture.history.InsertText(L"short", L"short", false, 200);
    fixture.AttachWindow();
    fixture.window.ShowPopup();
    CHECK_FALSE(fixture.previewWindow.IsVisible());

    fixture.window.SetSearch(L"needle");
    REQUIRE(fixture.previewWindow.IsVisible());
    CHECK(fixture.previewWindow.Content().kind == winclipboardx::PreviewContentKind::Text);
    CHECK(fixture.previewWindow.Content().Body() == body);
    const auto shows = fixture.previewShowRequests.size();
    fixture.window.SyncPreviewWindow();
    CHECK(fixture.previewShowRequests.size() == shows);
    CHECK(fixture.pasteInvocations == 0);

    fixture.window.SetImagePreviewEnabled(false);
    CHECK_FALSE(fixture.previewWindow.IsVisible());
    fixture.window.SetImagePreviewEnabled(true);
    CHECK(fixture.previewWindow.IsVisible());
    fixture.window.SetSearch(L"short");
    CHECK_FALSE(fixture.previewWindow.IsVisible());
}

TEST_CASE("selected single-line text previews when its glyphs do not fit in the card") {
    WindowInteractionFixture fixture;
    const std::wstring body(80, L'W');
    fixture.history.InsertText(body, L"wide", false, 100);
    fixture.AttachWindow();
    fixture.window.ShowPopup();
    REQUIRE(fixture.previewWindow.IsVisible());
    CHECK(fixture.previewWindow.Content().Body() == body);
    fixture.window.HidePopup();
    CHECK_FALSE(fixture.previewWindow.IsVisible());
}

TEST_CASE("main window routes search and selection notifications into content refresh and image preview") {
    WindowInteractionFixture fixture;
    fixture.history.InsertImage(L"images\\original\\cat.png", L"images\\thumbs\\cat.png", L"image:cat", false, 200);
    fixture.history.InsertText(L"alpha", L"alpha", false, 300);
    fixture.AttachWindow();

    fixture.window.ShowPopup();
    CHECK(fixture.previewShowRequests.empty());

    fixture.textUpdates.clear();
    fixture.controlSearchText = L"alpha";
    CHECK(fixture.window.RouteControlNotification(fixture.searchHandle, EN_CHANGE) == true);
    CHECK(fixture.model.Search() == L"alpha");
    CHECK(fixture.textUpdates.empty() == true);
    REQUIRE(fixture.listUpdates.empty() == false);
    CHECK(fixture.listUpdates.back().content.rowTexts == std::vector<std::wstring>{L"alpha"});
    CHECK(fixture.listUpdates.back().content.selectedIndex == 0);

    fixture.controlSearchText = L"";
    CHECK(fixture.window.RouteControlNotification(fixture.searchHandle, EN_CHANGE) == true);

    fixture.controlListSelection = 1;
    CHECK(fixture.window.RouteControlNotification(fixture.listHandle, LVN_ITEMCHANGED) == true);
    CHECK(fixture.window.State().SelectedIndex() == 1);
    REQUIRE(fixture.previewShowRequests.size() == 1);
    CHECK(fixture.previewShowRequests.back().kind == winclipboardx::PreviewContentKind::Image);
    CHECK(fixture.previewShowRequests.back().title == L"");
    CHECK(fixture.previewShowRequests.back().Body().empty());
    CHECK(fixture.previewShowRequests.back().imagePath == L"images\\original\\cat.png");
    CHECK(fixture.previewShowRequests.back().metrics.width == 320);
    CHECK(fixture.previewShowRequests.back().metrics.height == 240);
    CHECK(fixture.previewWindow.IsVisible() == true);

    fixture.window.SyncPreviewWindow();
    CHECK(fixture.previewShowRequests.size() == 1);
}

TEST_CASE("main window preview decodes the thumbnail asynchronously when the original image is missing") {
    ScopedTempDir tempDir(L"mainwindow-preview-thumb-fallback");
    const auto thumbPath = tempDir.Path() / L"images" / L"thumbs" / L"solid-red.png";
    std::filesystem::create_directories(thumbPath.parent_path());
    WriteFixtureFile(
        thumbPath,
        std::vector<unsigned char>{
            0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
            0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x20, 0x08, 0x06, 0x00, 0x00, 0x00, 0x73, 0x7A, 0x7A,
            0xF4, 0x00, 0x00, 0x00, 0x01, 0x73, 0x52, 0x47, 0x42, 0x00, 0xAE, 0xCE, 0x1C, 0xE9, 0x00, 0x00,
            0x00, 0x04, 0x67, 0x41, 0x4D, 0x41, 0x00, 0x00, 0xB1, 0x8F, 0x0B, 0xFC, 0x61, 0x05, 0x00, 0x00,
            0x00, 0x09, 0x70, 0x48, 0x59, 0x73, 0x00, 0x00, 0x0E, 0xC3, 0x00, 0x00, 0x0E, 0xC3, 0x01, 0xC7,
            0x6F, 0xA8, 0x64, 0x00, 0x00, 0x00, 0x2C, 0x49, 0x44, 0x41, 0x54, 0x58, 0x47, 0xED, 0xCE, 0x21,
            0x01, 0x00, 0x00, 0x0C, 0x04, 0xA1, 0xEB, 0x5F, 0xFA, 0x17, 0x63, 0x06, 0x81, 0xA7, 0xD5, 0x3E,
            0x09, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x3C,
            0x07, 0xDA, 0x01, 0x54, 0x0D, 0xF8, 0x6A, 0x90, 0x4D, 0xDC, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x49,
            0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
        });

    WindowInteractionFixture fixture;
    fixture.history.InsertImage(
        L"images\\original\\missing.png",
        L"images\\thumbs\\solid-red.png",
        L"image:solid-red",
        false,
        200);
    fixture.history.InsertText(L"alpha", L"alpha", false, 300);
    fixture.window.SetImageStoreRoot(tempDir.Path().wstring());
    fixture.AttachWindow();

    fixture.window.ShowPopup();
    fixture.window.SetSelectedIndex(1);

    REQUIRE(fixture.previewShowRequests.empty() == false);
    // The UI preserves the requested identity; file probing and fallback happen on the worker.
    CHECK(fixture.previewShowRequests.back().imagePath == L"images\\original\\missing.png");
    winclipboardx::AsyncImageCache::Shared().WaitForIdle();
    const auto decoded = fixture.previewWindow.RequestImage();
    REQUIRE(decoded != nullptr);
    CHECK(decoded->sourceWidth == 32);
    CHECK(decoded->sourceHeight == 32);
    REQUIRE(!decoded->pixels.empty());
    const auto center = decoded->pixels[decoded->pixels.size() / 2];
    CHECK(((center >> 16) & 255) > 180);
    CHECK(((center >> 8) & 255) < 80);
}

TEST_CASE("main window routes printable characters and backspace into search state") {
    WindowControlSyncFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);
    fixture.history.InsertText(L"gamma", L"gamma", false, 300);
    fixture.AttachWindow();

    fixture.window.ShowPopup();

    CHECK(fixture.window.RouteCharacterInput(L'g') == true);
    CHECK(fixture.window.State().FocusTarget() == winclipboardx::PopupFocusTarget::Search);
    CHECK(fixture.window.State().Search() == L"g");
    REQUIRE(fixture.textUpdates.empty() == false);
    CHECK(fixture.textUpdates.back().text == L"g");
    REQUIRE(fixture.listUpdates.empty() == false);
    CHECK(fixture.listUpdates.back().content.rowTexts == std::vector<std::wstring>{L"gamma"});

    CHECK(fixture.window.RouteCharacterInput(VK_BACK) == true);
    CHECK(fixture.window.State().Search() == L"");
    REQUIRE(fixture.textUpdates.empty() == false);
    CHECK(fixture.textUpdates.back().text == L"");
    REQUIRE(fixture.listUpdates.empty() == false);
    CHECK(fixture.listUpdates.back().content.rowTexts == fixture.ActiveHistoryTexts());
}

TEST_CASE("main window ctrl+a focuses the search edit and does not consume delete from it on a real hwnd") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());
    window.SetSearch(L"alpha");
    PumpWindowMessages();

    const auto searchHandle = ::FindWindowExW(window.Handle(), nullptr, L"EDIT", nullptr);
    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(searchHandle != nullptr);
    REQUIRE(listHandle != nullptr);
    CHECK(::GetFocus() == listHandle);

    CHECK(window.RouteKeyDown(static_cast<UINT>('A'), winclipboardx::MainWindowKeyModifiers{false, true}, 0) == true);
    PumpWindowMessages();

    CHECK(::GetFocus() == searchHandle);
    DWORD selectionStart = 0;
    DWORD selectionEnd = 0;
    ::SendMessageW(
        searchHandle,
        EM_GETSEL,
        reinterpret_cast<WPARAM>(&selectionStart),
        reinterpret_cast<LPARAM>(&selectionEnd));
    CHECK(selectionStart == 0);
    CHECK(static_cast<int>(selectionEnd) == ::GetWindowTextLengthW(searchHandle));

    CHECK(window.RouteKeyDown(VK_DELETE, winclipboardx::MainWindowKeyModifiers{}, 0) == false);
    CHECK(fixture.history.ListPage(0, 10, L"").size() == 1);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window ignores deselection list notifications before the new item becomes selected") {
    WindowInteractionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);
    fixture.history.InsertText(L"gamma", L"gamma", false, 300);
    fixture.AttachWindow();

    fixture.window.ShowPopup();
    fixture.window.SetSelectedIndex(2);

    fixture.controlListSelection = 0;
    NMLISTVIEW notification{};
    notification.hdr.hwndFrom = fixture.listHandle;
    notification.hdr.code = LVN_ITEMCHANGED;
    notification.iItem = 2;
    notification.uChanged = LVIF_STATE;
    notification.uOldState = LVIS_SELECTED;
    notification.uNewState = 0;

    CHECK(fixture.window.RouteControlNotification(
              fixture.listHandle,
              LVN_ITEMCHANGED,
              0,
              true,
              reinterpret_cast<LPARAM>(&notification)) == true);
    CHECK(fixture.window.State().SelectedIndex() == 2);
}

TEST_CASE("main window ignores reentrant notifications raised while syncing native controls") {
    WindowControlSyncFixture fixture;
    bool reenteredSearch = false;
    bool reenteredList = false;
    winclipboardx::MainWindow* activeWindow = nullptr;

    auto hooks = fixture.BuildHooks();
    hooks.setControlText = [&](const winclipboardx::MainWindowTextControlUpdate& request) {
        fixture.textUpdates.push_back(request);
        if (!reenteredSearch) {
            reenteredSearch = true;
            CHECK(activeWindow->RouteControlNotification(fixture.searchHandle, EN_CHANGE) == true);
        }
    };
    hooks.syncListContent = [&](const winclipboardx::MainWindowListControlUpdate& request) {
        fixture.listUpdates.push_back(request);
        if (!reenteredList) {
            reenteredList = true;
            CHECK(activeWindow->RouteControlNotification(fixture.listHandle, LVN_ITEMCHANGED) == true);
        }
    };

    winclipboardx::MainWindow window({}, hooks);
    activeWindow = &window;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    REQUIRE(window.Create(nullptr));
    window.AttachContentModel(&fixture.model);

    window.SetSearch(L"needle");
    window.ShowPopup();

    CHECK(reenteredSearch == true);
    CHECK(reenteredList == true);
    CHECK(window.State().Search() == L"needle");
    CHECK(window.State().SelectedIndex() == 0);
}

TEST_CASE("main window routes list activation notifications into executing the selected history item") {
    WindowInteractionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.AttachWindow();
    fixture.window.ShowPopup();

    fixture.controlListSelection = 0;

    CHECK(fixture.window.RouteControlNotification(fixture.listHandle, NM_DBLCLK, 300) == true);
    REQUIRE(fixture.pastedItems.size() == 1);
    CHECK(fixture.pastedItems[0].textContent == L"alpha");
    CHECK(fixture.pasteInvocations == 1);
    CHECK(fixture.window.State().IsVisible() == false);
    CHECK(fixture.window.PlatformState().hideRequestCount == 1);
}

TEST_CASE("main window routes favorite list activation notifications into executing the selected item") {
    WindowInteractionFixture fixture;
    fixture.favorites.InsertText(L"fav-1", L"OTP", L"Bank", L"123456", L"All", 100);
    fixture.AttachWindow();
    fixture.window.SwitchTab(winclipboardx::PopupTab::Favorites);
    fixture.window.ShowPopup();

    fixture.controlListSelection = 0;

    CHECK(fixture.window.RouteControlNotification(fixture.listHandle, NM_DBLCLK, 300) == true);
    REQUIRE(fixture.pastedItems.size() == 1);
    CHECK(fixture.pastedItems[0].textContent == L"123456");
    CHECK(fixture.pastedItems[0].kind == winclipboardx::ItemKind::Text);
    CHECK(fixture.pasteInvocations == 1);
    CHECK(fixture.window.State().IsVisible() == false);
    CHECK(fixture.window.PlatformState().hideRequestCount == 1);
}

TEST_CASE("main window schedules a full custom repaint after clicking a favorite row") {
    WindowActionFixture fixture;
    for (int index = 0; index < 4; ++index) {
        fixture.favorites.InsertText(
            L"fav-click-" + std::to_wstring(index),
            L"Favorite click " + std::to_wstring(index),
            L"note " + std::to_wstring(index),
            L"value " + std::to_wstring(index),
            L"All",
            100 + index);
    }

    int repaintRequests = 0;
    winclipboardx::MainWindowPlatformHooks hooks;
    hooks.repaintListControl = [&repaintRequests](HWND handle) {
        ++repaintRequests;
        ::RedrawWindow(handle, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
    };

    winclipboardx::MainWindow window({}, hooks);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.SwitchTab(winclipboardx::PopupTab::Favorites);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    RECT clickedRowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 1, &clickedRowRect, LVIR_BOUNDS) != FALSE);
    const POINT clickPoint{
        clickedRowRect.left + 24,
        clickedRowRect.top + 24,
    };

    repaintRequests = 0;
    NMITEMACTIVATE click{};
    click.hdr.hwndFrom = listHandle;
    click.hdr.code = NM_CLICK;
    click.iItem = 1;
    click.ptAction = clickPoint;

    CHECK(window.RouteControlNotification(
              listHandle,
              NM_CLICK,
              300,
              true,
              reinterpret_cast<LPARAM>(&click)) == true);
    CHECK(window.State().SelectedIndex() == 1);
    CHECK(repaintRequests >= 1);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window does not schedule a full custom repaint after clicking an image row") {
    WindowActionFixture fixture;
    for (int index = 0; index < 4; ++index) {
        fixture.history.InsertImage(
            L"images\\original\\img-click-" + std::to_wstring(index) + L".png",
            L"images\\thumbs\\img-click-" + std::to_wstring(index) + L".png",
            L"image:click-" + std::to_wstring(index),
            false,
            100 + index);
    }

    int repaintRequests = 0;
    winclipboardx::MainWindowPlatformHooks hooks;
    hooks.repaintListControl = [&repaintRequests](HWND handle) {
        ++repaintRequests;
        ::RedrawWindow(handle, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
    };

    winclipboardx::MainWindow window({}, hooks);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.SwitchTab(winclipboardx::PopupTab::Images);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    repaintRequests = 0;
    NMITEMACTIVATE click{};
    click.hdr.hwndFrom = listHandle;
    click.hdr.code = NM_CLICK;
    click.iItem = 1;

    CHECK(window.RouteControlNotification(
              listHandle,
              NM_CLICK,
              300,
              true,
              reinterpret_cast<LPARAM>(&click)) == true);
    CHECK(window.State().SelectedIndex() == 1);
    CHECK(repaintRequests == 0);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window does not schedule a full custom repaint after clicking a favorite image row") {
    WindowActionFixture fixture;
    for (int index = 0; index < 4; ++index) {
        const auto historyId = fixture.history.InsertImage(
            L"images\\original\\fav-img-click-" + std::to_wstring(index) + L".png",
            L"images\\thumbs\\fav-img-click-" + std::to_wstring(index) + L".png",
            L"image:fav-click-" + std::to_wstring(index),
            false,
            100 + index);
        fixture.favorites.ToggleFromHistory(fixture.history, historyId, 200 + index);
    }

    int repaintRequests = 0;
    winclipboardx::MainWindowPlatformHooks hooks;
    hooks.repaintListControl = [&repaintRequests](HWND handle) {
        ++repaintRequests;
        ::RedrawWindow(handle, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
    };

    winclipboardx::MainWindow window({}, hooks);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.SwitchTab(winclipboardx::PopupTab::Favorites);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    repaintRequests = 0;
    NMITEMACTIVATE click{};
    click.hdr.hwndFrom = listHandle;
    click.hdr.code = NM_CLICK;
    click.iItem = 1;

    CHECK(window.RouteControlNotification(
              listHandle,
              NM_CLICK,
              300,
              true,
              reinterpret_cast<LPARAM>(&click)) == true);
    CHECK(window.State().SelectedIndex() == 1);
    CHECK(repaintRequests == 0);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window routes hovered history row actions into favorite pin and delete commands") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    RECT historyRowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 1, &historyRowRect, LVIR_BOUNDS) != FALSE);

    auto favoritePoint = RowActionPoint(historyRowRect, 1, 4);
    ::SendMessageW(listHandle, WM_MOUSEMOVE, 0, MAKELPARAM(favoritePoint.x, favoritePoint.y));
    PumpWindowMessages();

    NMITEMACTIVATE favoriteClick{};
    favoriteClick.hdr.hwndFrom = listHandle;
    favoriteClick.hdr.code = NM_CLICK;
    favoriteClick.iItem = 1;
    favoriteClick.ptAction = favoritePoint;
    CHECK(window.RouteControlNotification(
              listHandle,
              NM_CLICK,
              300,
              true,
              reinterpret_cast<LPARAM>(&favoriteClick)) == true);
    CHECK(fixture.favorites.GetById(L"history-1").has_value() == true);

    RECT pinnedRowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 1, &pinnedRowRect, LVIR_BOUNDS) != FALSE);
    auto pinPoint = RowActionPoint(pinnedRowRect, 2, 4);
    ::SendMessageW(listHandle, WM_MOUSEMOVE, 0, MAKELPARAM(pinPoint.x, pinPoint.y));
    PumpWindowMessages();

    NMITEMACTIVATE pinClick{};
    pinClick.hdr.hwndFrom = listHandle;
    pinClick.hdr.code = NM_CLICK;
    pinClick.iItem = 1;
    pinClick.ptAction = pinPoint;
    CHECK(window.RouteControlNotification(
              listHandle,
              NM_CLICK,
              400,
              true,
              reinterpret_cast<LPARAM>(&pinClick)) == true);
    const auto pinnedPage = fixture.history.ListPage(0, 10, L"");
    REQUIRE(pinnedPage.size() == 2);
    CHECK(pinnedPage[0].textContent == L"alpha");
    CHECK(pinnedPage[0].pinned == true);

    RECT deleteRowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &deleteRowRect, LVIR_BOUNDS) != FALSE);
    auto deletePoint = RowActionPoint(deleteRowRect, 3, 4);
    ::SendMessageW(listHandle, WM_MOUSEMOVE, 0, MAKELPARAM(deletePoint.x, deletePoint.y));
    PumpWindowMessages();

    NMITEMACTIVATE deleteClick{};
    deleteClick.hdr.hwndFrom = listHandle;
    deleteClick.hdr.code = NM_CLICK;
    deleteClick.iItem = 0;
    deleteClick.ptAction = deletePoint;
    CHECK(window.RouteControlNotification(
              listHandle,
              NM_CLICK,
              500,
              true,
              reinterpret_cast<LPARAM>(&deleteClick)) == true);
    CHECK(fixture.history.GetById(1).has_value() == false);
    CHECK(window.ListAdapter().RowCount() == 1);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window keeps history rows non-overlapping after pinning and unpinning on a real hwnd") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    window.SetSelectedIndex(1);
    REQUIRE(window.TogglePinnedOnSelectedHistoryItem(300).has_value());
    PumpWindowMessages();

    window.SetSelectedIndex(0);
    REQUIRE(window.TogglePinnedOnSelectedHistoryItem(400).has_value());
    PumpWindowMessages();

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    RECT firstRowRect{};
    RECT secondRowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &firstRowRect, LVIR_BOUNDS) != FALSE);
    REQUIRE(ListView_GetItemRect(listHandle, 1, &secondRowRect, LVIR_BOUNDS) != FALSE);
    CHECK(firstRowRect.top <= 4);
    CHECK(secondRowRect.top >= firstRowRect.bottom);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window keeps the same history item selected across pin reorder operations") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();

    window.SetSelectedIndex(1);
    auto selected = window.GetSelectedItemMetadata();
    REQUIRE(selected.has_value());
    REQUIRE(selected->historyId.has_value());
    CHECK(*selected->historyId == 1);

    const auto pinned = window.TogglePinnedOnSelectedHistoryItem(300);
    REQUIRE(pinned.has_value());
    selected = window.GetSelectedItemMetadata();
    REQUIRE(selected.has_value());
    REQUIRE(selected->historyId.has_value());
    CHECK(*selected->historyId == 1);
    CHECK(selected->pinned == true);

    const auto unpinned = window.TogglePinnedOnSelectedHistoryItem(400);
    REQUIRE(unpinned.has_value());
    selected = window.GetSelectedItemMetadata();
    REQUIRE(selected.has_value());
    REQUIRE(selected->historyId.has_value());
    CHECK(*selected->historyId == 1);
    CHECK(selected->pinned == false);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window keeps row geometry stable when unpinning after a scrolled pin reorder") {
    WindowActionFixture fixture;
    for (int index = 0; index < 80; ++index) {
        fixture.history.InsertText(
            L"row-" + std::to_wstring(index),
            L"row-" + std::to_wstring(index),
            false,
            100 + index);
    }

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    REQUIRE(ListView_EnsureVisible(listHandle, 24, FALSE) != FALSE);
    PumpWindowMessages();

    const auto topBeforePin = ListView_GetTopIndex(listHandle);
    REQUIRE(topBeforePin > 0);

    window.SetSelectedIndex(24, true);
    REQUIRE(window.TogglePinnedOnSelectedHistoryItem(300).has_value());
    PumpWindowMessages();

    window.SetSelectedIndex(0);
    REQUIRE(window.TogglePinnedOnSelectedHistoryItem(400).has_value());
    PumpWindowMessages();

    RECT firstRowRect{};
    RECT secondRowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &firstRowRect, LVIR_BOUNDS) != FALSE);
    REQUIRE(ListView_GetItemRect(listHandle, 1, &secondRowRect, LVIR_BOUNDS) != FALSE);
    CHECK(firstRowRect.top <= 4);
    CHECK(secondRowRect.top >= firstRowRect.bottom);
    CHECK(ListView_GetTopIndex(listHandle) >= 0);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window hover invalidates only the affected rows on a real hwnd") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertImage(L"images\\original\\img-1.png", L"images\\thumbs\\img-1.png", L"image:img-1", false, 200);
    fixture.history.InsertText(L"gamma", L"gamma", false, 300);

    std::vector<winclipboardx::MainWindowInvalidateRequest> invalidateRequests;
    winclipboardx::MainWindowPlatformHooks hooks;
    hooks.invalidateControl = [&invalidateRequests](const winclipboardx::MainWindowInvalidateRequest& request) {
        invalidateRequests.push_back(request);
    };

    winclipboardx::MainWindow window({}, hooks);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    RECT firstRowRect{};
    RECT secondRowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &firstRowRect, LVIR_BOUNDS) != FALSE);
    REQUIRE(ListView_GetItemRect(listHandle, 1, &secondRowRect, LVIR_BOUNDS) != FALSE);

    invalidateRequests.clear();
    const POINT firstPoint{firstRowRect.left + 12, firstRowRect.top + 12};
    window.HandleListPointerMove(firstPoint);

    REQUIRE(invalidateRequests.empty() == false);
    REQUIRE(invalidateRequests.back().bounds.has_value());
    CHECK(invalidateRequests.back().eraseBackground == false);
    CHECK(invalidateRequests.back().bounds->top == firstRowRect.top);
    CHECK(invalidateRequests.back().bounds->bottom == firstRowRect.bottom);

    invalidateRequests.clear();
    const POINT secondPoint{secondRowRect.left + 12, secondRowRect.top + 12};
    window.HandleListPointerMove(secondPoint);

    REQUIRE(invalidateRequests.empty() == false);
    REQUIRE(invalidateRequests.back().bounds.has_value());
    CHECK(invalidateRequests.back().eraseBackground == false);
    CHECK(invalidateRequests.back().bounds->top == firstRowRect.top);
    CHECK(invalidateRequests.back().bounds->bottom == secondRowRect.bottom);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window routes hovered favorite row actions into pin edit and delete commands") {
    WindowActionFixture fixture;
    fixture.favorites.InsertText(L"fav-1", L"Before", L"Keep me", L"123456", L"All", 100);

    bool presenterCalled = false;
    winclipboardx::MainWindowCallbacks callbacks;
    callbacks.presentFavoriteEditDialog =
        [&presenterCalled](const winclipboardx::FavoriteEditDialogIntent& intent,
                           winclipboardx::FavoriteEditDialogState& state) {
            presenterCalled = true;
            CHECK(intent.initialState.title == L"Before");
            CHECK(intent.initialState.note == L"Keep me");
            CHECK(intent.initialState.textContent == L"123456");
            state.title = L"After";
            state.note = L"Edited";
            state.textContent = L"654321";
            return true;
        };

    winclipboardx::MainWindow window(callbacks);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.SwitchTab(winclipboardx::PopupTab::Favorites);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    RECT favoriteRowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &favoriteRowRect, LVIR_BOUNDS) != FALSE);

    NMITEMACTIVATE pinClick{};
    pinClick.hdr.hwndFrom = listHandle;
    pinClick.hdr.code = NM_CLICK;
    pinClick.iItem = 0;
    pinClick.ptAction = RowActionPoint(favoriteRowRect, 0, 3);
    for (const bool expected : {true, false}) {
        REQUIRE(window.RouteControlNotification(listHandle, NM_CLICK, 250, true, reinterpret_cast<LPARAM>(&pinClick)));
        CHECK(fixture.model.ActivePageItemAt(0)->pinned == expected);
    }

    auto editPoint = RowActionPoint(favoriteRowRect, 1, 3);
    ::SendMessageW(listHandle, WM_MOUSEMOVE, 0, MAKELPARAM(editPoint.x, editPoint.y));
    PumpWindowMessages();

    NMITEMACTIVATE editClick{};
    editClick.hdr.hwndFrom = listHandle;
    editClick.hdr.code = NM_CLICK;
    editClick.iItem = 0;
    editClick.ptAction = editPoint;
    CHECK(window.RouteControlNotification(
              listHandle,
              NM_CLICK,
              300,
              true,
              reinterpret_cast<LPARAM>(&editClick)) == true);
    CHECK(presenterCalled == true);
    const auto updated = fixture.favorites.GetById(L"fav-1");
    REQUIRE(updated.has_value());
    CHECK(updated->title == L"After");
    CHECK(updated->note == L"Edited");
    CHECK(updated->textContent == L"654321");

    auto deletePoint = RowActionPoint(favoriteRowRect, 2, 3);
    ::SendMessageW(listHandle, WM_MOUSEMOVE, 0, MAKELPARAM(deletePoint.x, deletePoint.y));
    PumpWindowMessages();

    NMITEMACTIVATE deleteClick{};
    deleteClick.hdr.hwndFrom = listHandle;
    deleteClick.hdr.code = NM_CLICK;
    deleteClick.iItem = 0;
    deleteClick.ptAction = deletePoint;
    CHECK(window.RouteControlNotification(
              listHandle,
              NM_CLICK,
              400,
              true,
              reinterpret_cast<LPARAM>(&deleteClick)) == true);
    CHECK(fixture.favorites.GetById(L"fav-1").has_value() == false);
    CHECK(window.ListAdapter().RowCount() == 0);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window text rows do not paint a dedicated preview tile on a real hwnd") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());
    REQUIRE(window.State().IsVisible() == true);

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    RECT rowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &rowRect, LVIR_BOUNDS) != FALSE);

    const auto deviceContext = ::GetDC(listHandle);
    REQUIRE(deviceContext != nullptr);
    const auto oldPreviewLanePixel = ::GetPixel(deviceContext, rowRect.left + 48, rowRect.bottom - 18);
    const auto cardBackgroundPixel = ::GetPixel(deviceContext, rowRect.right - 28, rowRect.bottom - 18);
    ::ReleaseDC(listHandle, deviceContext);

    const auto channelDelta = [](const BYTE left, const BYTE right) {
        return left > right ? left - right : right - left;
    };

    CHECK(oldPreviewLanePixel != CLR_INVALID);
    CHECK(cardBackgroundPixel != CLR_INVALID);
    CHECK(channelDelta(GetRValue(oldPreviewLanePixel), GetRValue(cardBackgroundPixel)) <= 4);
    CHECK(channelDelta(GetGValue(oldPreviewLanePixel), GetGValue(cardBackgroundPixel)) <= 4);
    CHECK(channelDelta(GetBValue(oldPreviewLanePixel), GetBValue(cardBackgroundPixel)) <= 4);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window hover invalidation avoids repainting the image preview tile") {
    WindowActionFixture fixture;
    fixture.history.InsertImage(L"images\\original\\img-1.png", L"images\\thumbs\\img-1.png", L"image:img-1", false, 100);
    fixture.history.InsertImage(L"images\\original\\img-2.png", L"images\\thumbs\\img-2.png", L"image:img-2", false, 200);

    std::vector<winclipboardx::MainWindowInvalidateRequest> invalidateRequests;
    winclipboardx::MainWindowPlatformHooks hooks;
    hooks.invalidateControl = [&invalidateRequests](const winclipboardx::MainWindowInvalidateRequest& request) {
        invalidateRequests.push_back(request);
    };

    winclipboardx::MainWindow window({}, hooks);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.SwitchTab(winclipboardx::PopupTab::Images);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    RECT firstRowRect{};
    RECT secondRowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &firstRowRect, LVIR_BOUNDS) != FALSE);
    REQUIRE(ListView_GetItemRect(listHandle, 1, &secondRowRect, LVIR_BOUNDS) != FALSE);

    invalidateRequests.clear();
    const POINT firstPoint{firstRowRect.left + 12, firstRowRect.top + 12};
    window.HandleListPointerMove(firstPoint);

    REQUIRE(invalidateRequests.empty() == false);
    REQUIRE(invalidateRequests.back().bounds.has_value());
    CHECK(invalidateRequests.back().eraseBackground == false);
    CHECK(invalidateRequests.back().bounds->top == firstRowRect.top);
    CHECK(invalidateRequests.back().bounds->bottom == firstRowRect.bottom);
    CHECK(invalidateRequests.back().bounds->left >= firstRowRect.left + 56);

    invalidateRequests.clear();
    const POINT secondPoint{secondRowRect.left + 12, secondRowRect.top + 12};
    window.HandleListPointerMove(secondPoint);

    REQUIRE(invalidateRequests.empty() == false);
    REQUIRE(invalidateRequests.back().bounds.has_value());
    CHECK(invalidateRequests.back().eraseBackground == false);
    CHECK(invalidateRequests.back().bounds->top == firstRowRect.top);
    CHECK(invalidateRequests.back().bounds->bottom == secondRowRect.bottom);
    CHECK(invalidateRequests.back().bounds->left >= firstRowRect.left + 56);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window paints visible non-black preview tiles for image rows on a real hwnd") {
    ScopedTempDir tempDir(L"mainwindow-image-row-real-hwnd");
    const auto imagePath = tempDir.Path() / L"solid-red.png";
    WriteFixtureFile(
        imagePath,
        std::vector<unsigned char>{
            0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
            0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x20, 0x08, 0x06, 0x00, 0x00, 0x00, 0x73, 0x7A, 0x7A,
            0xF4, 0x00, 0x00, 0x00, 0x01, 0x73, 0x52, 0x47, 0x42, 0x00, 0xAE, 0xCE, 0x1C, 0xE9, 0x00, 0x00,
            0x00, 0x04, 0x67, 0x41, 0x4D, 0x41, 0x00, 0x00, 0xB1, 0x8F, 0x0B, 0xFC, 0x61, 0x05, 0x00, 0x00,
            0x00, 0x09, 0x70, 0x48, 0x59, 0x73, 0x00, 0x00, 0x0E, 0xC3, 0x00, 0x00, 0x0E, 0xC3, 0x01, 0xC7,
            0x6F, 0xA8, 0x64, 0x00, 0x00, 0x00, 0x2C, 0x49, 0x44, 0x41, 0x54, 0x58, 0x47, 0xED, 0xCE, 0x21,
            0x01, 0x00, 0x00, 0x0C, 0x04, 0xA1, 0xEB, 0x5F, 0xFA, 0x17, 0x63, 0x06, 0x81, 0xA7, 0xD5, 0x3E,
            0x09, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x3C,
            0x07, 0xDA, 0x01, 0x54, 0x0D, 0xF8, 0x6A, 0x90, 0x4D, 0xDC, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x49,
            0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
        });

    WindowActionFixture fixture;
    fixture.history.InsertImage(imagePath.wstring(), imagePath.wstring(), L"image:solid-red", false, 200);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());
    winclipboardx::AsyncImageCache::Shared().WaitForIdle();
    PumpWindowMessages(2, 0);
    REQUIRE(window.State().IsVisible() == true);

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    RECT rowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &rowRect, LVIR_BOUNDS) != FALSE);

    const auto deviceContext = ::GetDC(listHandle);
    REQUIRE(deviceContext != nullptr);
    const auto edgePixel = ::GetPixel(deviceContext, rowRect.left + 4, rowRect.top + 32);
    const auto pixel = ::GetPixel(deviceContext, rowRect.left + 32, rowRect.top + 32);
    ::ReleaseDC(listHandle, deviceContext);

    CHECK(edgePixel != CLR_INVALID);
    CHECK(GetRValue(edgePixel) > 60);
    CHECK(GetGValue(edgePixel) > 60);
    CHECK(GetBValue(edgePixel) > 60);
    CHECK(pixel != CLR_INVALID);
    CHECK(GetRValue(pixel) > 180);
    CHECK(GetGValue(pixel) < 100);
    CHECK(GetBValue(pixel) < 100);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window resolves relative image preview paths against its configured store root on a real hwnd") {
    ScopedTempDir tempDir(L"mainwindow-relative-image-row-real-hwnd");
    const auto imagePath = tempDir.Path() / L"images" / L"thumbs" / L"solid-red.png";
    std::filesystem::create_directories(imagePath.parent_path());
    WriteFixtureFile(
        imagePath,
        std::vector<unsigned char>{
            0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
            0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x20, 0x08, 0x06, 0x00, 0x00, 0x00, 0x73, 0x7A, 0x7A,
            0xF4, 0x00, 0x00, 0x00, 0x01, 0x73, 0x52, 0x47, 0x42, 0x00, 0xAE, 0xCE, 0x1C, 0xE9, 0x00, 0x00,
            0x00, 0x04, 0x67, 0x41, 0x4D, 0x41, 0x00, 0x00, 0xB1, 0x8F, 0x0B, 0xFC, 0x61, 0x05, 0x00, 0x00,
            0x00, 0x09, 0x70, 0x48, 0x59, 0x73, 0x00, 0x00, 0x0E, 0xC3, 0x00, 0x00, 0x0E, 0xC3, 0x01, 0xC7,
            0x6F, 0xA8, 0x64, 0x00, 0x00, 0x00, 0x2C, 0x49, 0x44, 0x41, 0x54, 0x58, 0x47, 0xED, 0xCE, 0x21,
            0x01, 0x00, 0x00, 0x0C, 0x04, 0xA1, 0xEB, 0x5F, 0xFA, 0x17, 0x63, 0x06, 0x81, 0xA7, 0xD5, 0x3E,
            0x09, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x3C,
            0x07, 0xDA, 0x01, 0x54, 0x0D, 0xF8, 0x6A, 0x90, 0x4D, 0xDC, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x49,
            0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
        });

    WindowActionFixture fixture;
    fixture.history.InsertImage(L"images\\original\\solid-red.png", L"images\\thumbs\\solid-red.png", L"image:solid-red", false, 200);

    winclipboardx::MainWindow window;
    window.SetImageStoreRoot(tempDir.Path().wstring());
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());
    winclipboardx::AsyncImageCache::Shared().WaitForIdle();
    PumpWindowMessages(2, 0);
    REQUIRE(window.State().IsVisible() == true);

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    RECT rowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &rowRect, LVIR_BOUNDS) != FALSE);

    const auto deviceContext = ::GetDC(listHandle);
    REQUIRE(deviceContext != nullptr);
    const auto pixel = ::GetPixel(deviceContext, rowRect.left + 32, rowRect.top + 32);
    ::ReleaseDC(listHandle, deviceContext);

    CHECK(pixel != CLR_INVALID);
    CHECK(GetRValue(pixel) > 180);
    CHECK(GetGValue(pixel) < 100);
    CHECK(GetBValue(pixel) < 100);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window paints the original image when the stored thumbnail path is missing on a real hwnd") {
    ScopedTempDir tempDir(L"mainwindow-missing-thumb-row-real-hwnd");
    const auto imagePath = tempDir.Path() / L"images" / L"original" / L"solid-red.png";
    std::filesystem::create_directories(imagePath.parent_path());
    WriteFixtureFile(
        imagePath,
        std::vector<unsigned char>{
            0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
            0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x20, 0x08, 0x06, 0x00, 0x00, 0x00, 0x73, 0x7A, 0x7A,
            0xF4, 0x00, 0x00, 0x00, 0x01, 0x73, 0x52, 0x47, 0x42, 0x00, 0xAE, 0xCE, 0x1C, 0xE9, 0x00, 0x00,
            0x00, 0x04, 0x67, 0x41, 0x4D, 0x41, 0x00, 0x00, 0xB1, 0x8F, 0x0B, 0xFC, 0x61, 0x05, 0x00, 0x00,
            0x00, 0x09, 0x70, 0x48, 0x59, 0x73, 0x00, 0x00, 0x0E, 0xC3, 0x00, 0x00, 0x0E, 0xC3, 0x01, 0xC7,
            0x6F, 0xA8, 0x64, 0x00, 0x00, 0x00, 0x2C, 0x49, 0x44, 0x41, 0x54, 0x58, 0x47, 0xED, 0xCE, 0x21,
            0x01, 0x00, 0x00, 0x0C, 0x04, 0xA1, 0xEB, 0x5F, 0xFA, 0x17, 0x63, 0x06, 0x81, 0xA7, 0xD5, 0x3E,
            0x09, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x3C,
            0x07, 0xDA, 0x01, 0x54, 0x0D, 0xF8, 0x6A, 0x90, 0x4D, 0xDC, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x49,
            0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
        });

    WindowActionFixture fixture;
    fixture.history.InsertImage(
        L"images\\original\\solid-red.png",
        L"images\\thumbs\\missing-red.png",
        L"image:solid-red",
        false,
        200);

    winclipboardx::MainWindow window;
    window.SetImageStoreRoot(tempDir.Path().wstring());
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());
    winclipboardx::AsyncImageCache::Shared().WaitForIdle();
    PumpWindowMessages(2, 0);
    REQUIRE(window.State().IsVisible() == true);

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    RECT rowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &rowRect, LVIR_BOUNDS) != FALSE);

    const auto deviceContext = ::GetDC(listHandle);
    REQUIRE(deviceContext != nullptr);
    const auto pixel = ::GetPixel(deviceContext, rowRect.left + 32, rowRect.top + 32);
    ::ReleaseDC(listHandle, deviceContext);

    CHECK(pixel != CLR_INVALID);
    CHECK(GetRValue(pixel) > 180);
    CHECK(GetGValue(pixel) < 100);
    CHECK(GetBValue(pixel) < 100);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window list placeholder image is not a black square") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());
    REQUIRE(window.State().IsVisible() == true);

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    const auto imageList = ListView_GetImageList(listHandle, LVSIL_SMALL);
    REQUIRE(imageList != nullptr);
    int imageWidth = 0;
    int imageHeight = 0;
    REQUIRE(ImageList_GetIconSize(imageList, &imageWidth, &imageHeight) != FALSE);
    CHECK(imageWidth <= 2);
    CHECK(imageHeight >= 64);

    BITMAPINFO bitmapInfo{};
    bitmapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmapInfo.bmiHeader.biWidth = 64;
    bitmapInfo.bmiHeader.biHeight = -64;
    bitmapInfo.bmiHeader.biPlanes = 1;
    bitmapInfo.bmiHeader.biBitCount = 32;
    bitmapInfo.bmiHeader.biCompression = BI_RGB;

    void* pixels = nullptr;
    const auto deviceContext = ::CreateCompatibleDC(nullptr);
    REQUIRE(deviceContext != nullptr);
    const auto bitmap = ::CreateDIBSection(deviceContext, &bitmapInfo, DIB_RGB_COLORS, &pixels, nullptr, 0);
    REQUIRE(bitmap != nullptr);

    const auto oldBitmap = ::SelectObject(deviceContext, bitmap);
    RECT bounds{0, 0, 64, 64};
    const auto brush = ::CreateSolidBrush(RGB(255, 255, 255));
    ::FillRect(deviceContext, &bounds, brush);
    ::DeleteObject(brush);

    REQUIRE(ImageList_Draw(imageList, 0, deviceContext, 0, 0, ILD_NORMAL) != FALSE);
    const auto pixel = ::GetPixel(deviceContext, 32, 32);

    ::SelectObject(deviceContext, oldBitmap);
    ::DeleteObject(bitmap);
    ::DeleteDC(deviceContext);

    CHECK(pixel != CLR_INVALID);
    CHECK(GetRValue(pixel) > 60);
    CHECK(GetGValue(pixel) > 60);
    CHECK(GetBValue(pixel) > 60);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window preserves scroll position when re-syncing the same selected row on a real hwnd") {
    WindowActionFixture fixture;
    for (int index = 0; index < 80; ++index) {
        fixture.history.InsertText(L"row-" + std::to_wstring(index), L"row-" + std::to_wstring(index), false, 100 + index);
    }

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());
    REQUIRE(window.State().IsVisible() == true);

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    REQUIRE(ListView_EnsureVisible(listHandle, 24, FALSE) != FALSE);
    PumpWindowMessages();

    const auto topBefore = ListView_GetTopIndex(listHandle);
    REQUIRE(topBefore > 0);

    window.SetSelectedIndex(0);
    PumpWindowMessages();

    const auto topAfter = ListView_GetTopIndex(listHandle);
    CHECK(topAfter > 0);
    CHECK(topAfter >= topBefore - 1);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window hides when the activated popup loses focus on a real hwnd") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    CHECK(window.State().IsVisible() == true);

    ::SendMessageW(window.Handle(), WM_ACTIVATE, MAKEWPARAM(WA_INACTIVE, 0), 0);
    PumpWindowMessages();

    CHECK(window.State().IsVisible() == false);
    CHECK(window.PlatformState().hideRequestCount == 1);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window defers real-window paste execution until after the focus handoff returns to the message loop") {
    WindowActionFixture fixture;
    RealPasteTargetWindow targetWindow;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);

    REQUIRE(targetWindow.Create() == true);
    targetWindow.Activate();

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    CHECK(window.ExecuteSelectedItem(true, 300) == true);
    CHECK(fixture.pasteInvocations == 0);

    PumpWindowMessages(20, 25);

    CHECK(fixture.pasteInvocations == 1);
    CHECK(fixture.writtenTexts == std::vector<std::wstring>{L"alpha"});

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window stays visible on focus loss when auto hide is disabled") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.SetAutoHideOnFocusLoss(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    CHECK(window.State().IsVisible() == true);

    ::SendMessageW(window.Handle(), WM_ACTIVATE, MAKEWPARAM(WA_INACTIVE, 0), 0);
    PumpWindowMessages();

    CHECK(window.State().IsVisible() == true);
    CHECK(window.PlatformState().hideRequestCount == 0);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window keeps the current scroll position when a visible image row is clicked") {
    WindowActionFixture fixture;
    for (int index = 0; index < 18; ++index) {
        fixture.history.InsertText(L"text-" + std::to_wstring(index), L"text-" + std::to_wstring(index), false, 100 + index);
    }
    for (int index = 0; index < 40; ++index) {
        fixture.history.InsertImage(
            L"images\\original\\img-" + std::to_wstring(index) + L".png",
            L"images\\thumbs\\img-" + std::to_wstring(index) + L".png",
            L"image:img-" + std::to_wstring(index),
            false,
            1000 + index);
    }

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());
    REQUIRE(window.State().IsVisible() == true);

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    REQUIRE(ListView_EnsureVisible(listHandle, 18, FALSE) != FALSE);
    PumpWindowMessages();

    const auto topBefore = ListView_GetTopIndex(listHandle);
    REQUIRE(topBefore > 0);
    const auto clickedIndex = topBefore + 1;

    NMITEMACTIVATE click{};
    click.hdr.hwndFrom = listHandle;
    click.hdr.code = NM_CLICK;
    click.iItem = clickedIndex;

    CHECK(window.RouteControlNotification(
              listHandle,
              NM_CLICK,
              0,
              true,
              reinterpret_cast<LPARAM>(&click)) == true);
    PumpWindowMessages();

    const auto topAfter = ListView_GetTopIndex(listHandle);
    CHECK(window.State().SelectedIndex() == clickedIndex);
    CHECK(topAfter >= topBefore - 1);
    CHECK(topAfter <= topBefore + 1);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window resets the stale history scroll offset when switching to images") {
    WindowActionFixture fixture;
    for (int index = 0; index < 36; ++index) {
        fixture.history.InsertText(L"text-" + std::to_wstring(index), L"text-" + std::to_wstring(index), false, 100 + index);
    }
    for (int index = 0; index < 36; ++index) {
        fixture.history.InsertImage(
            L"images\\original\\img-" + std::to_wstring(index) + L".png",
            L"images\\thumbs\\img-" + std::to_wstring(index) + L".png",
            L"image:img-" + std::to_wstring(index),
            false,
            1000 + index);
    }

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());
    REQUIRE(window.State().ActiveTab() == winclipboardx::PopupTab::History);

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    REQUIRE(ListView_EnsureVisible(listHandle, 24, FALSE) != FALSE);
    PumpWindowMessages();

    const auto historyTopBefore = ListView_GetTopIndex(listHandle);
    REQUIRE(historyTopBefore > 0);

    window.SwitchTab(winclipboardx::PopupTab::Images);
    PumpWindowMessages();

    CHECK(window.State().ActiveTab() == winclipboardx::PopupTab::Images);
    CHECK(window.State().SelectedIndex() == 0);
    CHECK(ListView_GetTopIndex(listHandle) == 0);

    RECT rowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &rowRect, LVIR_BOUNDS) != FALSE);
    CHECK(rowRect.top >= 0);
    CHECK(rowRect.top <= 4);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window resets the stale favorites scroll offset after search narrows results") {
    WindowActionFixture fixture;
    for (int index = 0; index < 260; ++index) {
        fixture.favorites.InsertText(
            L"fav-bulk-" + std::to_wstring(index),
            L"Bulk favorite " + std::to_wstring(index),
            L"",
            L"value " + std::to_wstring(index),
            L"All",
            100 + index);
    }
    fixture.favorites.InsertText(L"fav-match-1", L"needle sms", L"", L"needle value 1", L"All", 500);
    fixture.favorites.InsertText(L"fav-match-2", L"needle browser", L"", L"needle value 2", L"All", 501);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.SwitchTab(winclipboardx::PopupTab::Favorites);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    REQUIRE(ListView_EnsureVisible(listHandle, 240, FALSE) != FALSE);
    PumpWindowMessages();
    REQUIRE(ListView_GetTopIndex(listHandle) > 0);
    window.SetSelectedIndex(240, true);
    PumpWindowMessages();

    window.SetSearch(L"needle");
    PumpWindowMessages();

    CHECK(window.ListAdapter().RowCount() == 2);
    CHECK(window.State().SelectedIndex() == 0);
    CHECK(ListView_GetTopIndex(listHandle) == 0);

    RECT firstRowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &firstRowRect, LVIR_BOUNDS) != FALSE);
    CHECK(firstRowRect.top >= 0);
    CHECK(firstRowRect.top <= 4);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window snaps a clipped first favorites row back to the top during preserved selection sync") {
    WindowActionFixture fixture;
    for (int index = 0; index < 12; ++index) {
        fixture.favorites.InsertText(
            L"fav-" + std::to_wstring(index),
            L"Favorite " + std::to_wstring(index),
            L"",
            L"value",
            L"All",
            100 + index);
    }

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.AttachContentModel(&fixture.model);
    window.SwitchTab(winclipboardx::PopupTab::Favorites);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    RECT firstRowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &firstRowRect, LVIR_BOUNDS) != FALSE);
    const auto rowHeight = std::max<LONG>(1, firstRowRect.bottom - firstRowRect.top);
    ListView_Scroll(listHandle, 0, rowHeight / 2);
    PumpWindowMessages();

    RECT clippedFirstRowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &clippedFirstRowRect, LVIR_BOUNDS) != FALSE);
    CHECK(clippedFirstRowRect.top >= 0);
    CHECK(clippedFirstRowRect.top <= 4);
    CHECK(ListView_GetTopIndex(listHandle) == 0);

    window.SetSelectedIndex(2, true);
    PumpWindowMessages();

    RECT restoredFirstRowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &restoredFirstRowRect, LVIR_BOUNDS) != FALSE);
    CHECK(ListView_GetTopIndex(listHandle) == 0);
    CHECK(restoredFirstRowRect.top >= 0);
    CHECK(restoredFirstRowRect.top <= 4);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window repaints visible favorite cards after rapid native scrolling") {
    WindowActionFixture fixture;
    for (int index = 0; index < 48; ++index) {
        fixture.favorites.InsertText(
            L"fav-scroll-" + std::to_wstring(index),
            L"Favorite scroll " + std::to_wstring(index),
            L"note " + std::to_wstring(index),
            L"value " + std::to_wstring(index),
            L"All",
            100 + index);
    }

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.AttachContentModel(&fixture.model);
    window.SwitchTab(winclipboardx::PopupTab::Favorites);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    for (int index = 0; index < 8; ++index) {
        ::SendMessageW(listHandle, WM_VSCROLL, SB_PAGEDOWN, 0);
    }
    for (int index = 0; index < 6; ++index) {
        ::SendMessageW(listHandle, WM_VSCROLL, SB_PAGEUP, 0);
    }
    PumpWindowMessages();

    RECT clientRect{};
    REQUIRE(::GetClientRect(listHandle, &clientRect) != FALSE);
    const auto topIndex = ListView_GetTopIndex(listHandle);
    REQUIRE(topIndex >= 0);

    const auto deviceContext = ::GetDC(listHandle);
    REQUIRE(deviceContext != nullptr);

    int sampledRows = 0;
    for (int rowIndex = topIndex; rowIndex < fixture.model.RowCount() && sampledRows < 4; ++rowIndex) {
        RECT rowRect{};
        if (ListView_GetItemRect(listHandle, rowIndex, &rowRect, LVIR_BOUNDS) == FALSE) {
            continue;
        }
        if (rowRect.bottom <= clientRect.top || rowRect.top >= clientRect.bottom) {
            continue;
        }

        const auto sampleX = std::clamp(rowRect.left + 24, clientRect.left, clientRect.right - 1);
        const auto sampleY = std::clamp(rowRect.top + 20, clientRect.top, clientRect.bottom - 1);
        const auto pixel = ::GetPixel(deviceContext, sampleX, sampleY);
        CHECK(pixel != CLR_INVALID);
        CHECK(IsListSurfacePixel(pixel) == false);
        ++sampledRows;
    }

    ::ReleaseDC(listHandle, deviceContext);
    CHECK(sampledRows >= 3);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window skips full list repaint for no-op upward wheel at the top") {
    WindowActionFixture fixture;
    for (int index = 0; index < 40; ++index) {
        fixture.history.InsertText(
            L"wheel-" + std::to_wstring(index),
            L"wheel-" + std::to_wstring(index),
            false,
            100 + index);
    }

    int repaintRequests = 0;
    winclipboardx::MainWindowPlatformHooks hooks;
    hooks.repaintListControl = [&repaintRequests](HWND handle) {
        ++repaintRequests;
        ::RedrawWindow(handle, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
    };

    winclipboardx::MainWindow window({}, hooks);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);
    REQUIRE(ListView_GetTopIndex(listHandle) == 0);

    RECT firstRowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &firstRowRect, LVIR_BOUNDS) != FALSE);
    REQUIRE(firstRowRect.top >= 0);

    repaintRequests = 0;
    for (int index = 0; index < 3; ++index) {
        ::SendMessageW(listHandle, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(WHEEL_DELTA)), 0);
    }
    PumpWindowMessages();
    CHECK(ListView_GetTopIndex(listHandle) == 0);
    CHECK(repaintRequests == 0);

    ::SendMessageW(listHandle, WM_VSCROLL, SB_PAGEDOWN, 0);
    PumpWindowMessages();
    CHECK(repaintRequests > 0);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window suppresses native list background erase to avoid image-scroll flicker") {
    WindowActionFixture fixture;
    fixture.history.InsertImage(L"images\\original\\cat.png", L"images\\thumbs\\cat.png", L"image:cat", false, 100);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.SwitchTab(winclipboardx::PopupTab::Images);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    const auto deviceContext = ::GetDC(listHandle);
    REQUIRE(deviceContext != nullptr);
    CHECK(::SendMessageW(listHandle, WM_ERASEBKGND, reinterpret_cast<WPARAM>(deviceContext), 0) == 1);
    ::ReleaseDC(listHandle, deviceContext);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window repaints the image list immediately after switching tabs") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"text", L"text", false, 100);
    for (int index = 0; index < 8; ++index) {
        fixture.history.InsertImage(
            L"images\\original\\switch-" + std::to_wstring(index) + L".png",
            L"images\\thumbs\\switch-" + std::to_wstring(index) + L".png",
            L"image:switch-" + std::to_wstring(index),
            false,
            200 + index);
    }

    int repaintRequests = 0;
    winclipboardx::MainWindowPlatformHooks hooks;
    hooks.repaintListControl = [&repaintRequests](HWND handle) {
        ++repaintRequests;
        ::RedrawWindow(handle, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
    };

    winclipboardx::MainWindow window({}, hooks);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    repaintRequests = 0;
    window.SwitchTab(winclipboardx::PopupTab::Images);
    PumpWindowMessages();

    CHECK(repaintRequests >= 1);
    CHECK(window.State().ActiveTab() == winclipboardx::PopupTab::Images);
    CHECK(window.ListAdapter().RowCount() == 8);

    RECT firstRowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &firstRowRect, LVIR_BOUNDS) != FALSE);
    CHECK(firstRowRect.top >= 0);
    CHECK(firstRowRect.bottom > firstRowRect.top);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window custom draw skips default list painting at item prepaint stage") {
    WindowControlSyncFixture fixture;
    fixture.AttachWindow();
    fixture.window.SetRowCount(1);

    auto deviceContext = ::CreateCompatibleDC(nullptr);
    REQUIRE(deviceContext != nullptr);

    NMLVCUSTOMDRAW customDraw{};
    customDraw.nmcd.hdr.hwndFrom = fixture.listHandle;
    customDraw.nmcd.hdr.code = NM_CUSTOMDRAW;
    customDraw.nmcd.dwDrawStage = CDDS_ITEMPREPAINT;
    customDraw.nmcd.dwItemSpec = 0;
    customDraw.nmcd.hdc = deviceContext;
    customDraw.nmcd.rc = RECT{0, 0, 160, 96};

    const auto result = fixture.window.HandleCustomDrawNotification(reinterpret_cast<LPARAM>(&customDraw));
    REQUIRE(result.has_value());
    CHECK(*result == static_cast<LRESULT>(CDRF_SKIPDEFAULT));

    ::DeleteDC(deviceContext);
}

TEST_CASE("main window custom draw falls back to the real list row bounds when NM_CUSTOMDRAW rc is empty") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    PumpWindowMessages();

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    RECT listRect{};
    REQUIRE(::GetClientRect(listHandle, &listRect) != FALSE);

    RECT rowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &rowRect, LVIR_BOUNDS) != FALSE);
    REQUIRE(rowRect.right > rowRect.left);
    REQUIRE(rowRect.bottom > rowRect.top);

    BITMAPINFO bitmapInfo{};
    bitmapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmapInfo.bmiHeader.biWidth = listRect.right - listRect.left;
    bitmapInfo.bmiHeader.biHeight = -(listRect.bottom - listRect.top);
    bitmapInfo.bmiHeader.biPlanes = 1;
    bitmapInfo.bmiHeader.biBitCount = 32;
    bitmapInfo.bmiHeader.biCompression = BI_RGB;

    void* pixels = nullptr;
    const auto deviceContext = ::CreateCompatibleDC(nullptr);
    REQUIRE(deviceContext != nullptr);
    const auto bitmap = ::CreateDIBSection(deviceContext, &bitmapInfo, DIB_RGB_COLORS, &pixels, nullptr, 0);
    REQUIRE(bitmap != nullptr);
    const auto oldBitmap = ::SelectObject(deviceContext, bitmap);

    RECT paintBounds{0, 0, listRect.right - listRect.left, listRect.bottom - listRect.top};
    const auto sentinelBrush = ::CreateSolidBrush(RGB(255, 0, 255));
    ::FillRect(deviceContext, &paintBounds, sentinelBrush);
    ::DeleteObject(sentinelBrush);

    NMLVCUSTOMDRAW customDraw{};
    customDraw.nmcd.hdr.hwndFrom = listHandle;
    customDraw.nmcd.hdr.code = NM_CUSTOMDRAW;
    customDraw.nmcd.dwDrawStage = CDDS_ITEMPREPAINT;
    customDraw.nmcd.dwItemSpec = 0;
    customDraw.nmcd.hdc = deviceContext;
    customDraw.nmcd.rc = RECT{0, 0, 0, 0};

    const auto result = window.HandleCustomDrawNotification(reinterpret_cast<LPARAM>(&customDraw));
    REQUIRE(result.has_value());
    CHECK(*result == static_cast<LRESULT>(CDRF_SKIPDEFAULT));

    const auto farRightPixel = ::GetPixel(deviceContext, rowRect.right - 24, rowRect.top + 18);
    CHECK(farRightPixel != CLR_INVALID);
    CHECK(farRightPixel != RGB(255, 0, 255));

    ::SelectObject(deviceContext, oldBitmap);
    ::DeleteObject(bitmap);
    ::DeleteDC(deviceContext);
    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window owner-data list serves row text on demand on a real hwnd") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);
    CHECK((::GetWindowLongPtrW(listHandle, GWL_STYLE) & LVS_OWNERDATA) != 0);

    wchar_t buffer[64] = {};
    ListView_GetItemText(listHandle, 0, 0, buffer, static_cast<int>(sizeof(buffer) / sizeof(buffer[0])));
    CHECK(std::wstring(buffer) == L"beta");
    CHECK(window.ListAdapter().RowCount() == 2);
    CHECK(window.ListAdapter().RowTexts().empty());

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window custom draw ignores stale native selected state for non-selected rows") {
    WindowActionFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertText(L"beta", L"beta", false, 200);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&fixture.model);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());
    window.SetSelectedIndex(0);

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    BITMAPINFO bitmapInfo{};
    bitmapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmapInfo.bmiHeader.biWidth = 360;
    bitmapInfo.bmiHeader.biHeight = -80;
    bitmapInfo.bmiHeader.biPlanes = 1;
    bitmapInfo.bmiHeader.biBitCount = 32;
    bitmapInfo.bmiHeader.biCompression = BI_RGB;

    void* pixels = nullptr;
    const auto deviceContext = ::CreateCompatibleDC(nullptr);
    REQUIRE(deviceContext != nullptr);
    const auto bitmap = ::CreateDIBSection(deviceContext, &bitmapInfo, DIB_RGB_COLORS, &pixels, nullptr, 0);
    REQUIRE(bitmap != nullptr);
    const auto oldBitmap = ::SelectObject(deviceContext, bitmap);

    RECT paintBounds{0, 0, 360, 80};
    const auto sentinelBrush = ::CreateSolidBrush(RGB(255, 0, 255));
    ::FillRect(deviceContext, &paintBounds, sentinelBrush);
    ::DeleteObject(sentinelBrush);

    NMLVCUSTOMDRAW customDraw{};
    customDraw.nmcd.hdr.hwndFrom = listHandle;
    customDraw.nmcd.hdr.code = NM_CUSTOMDRAW;
    customDraw.nmcd.dwDrawStage = CDDS_ITEMPREPAINT;
    customDraw.nmcd.dwItemSpec = 1;
    customDraw.nmcd.hdc = deviceContext;
    customDraw.nmcd.rc = paintBounds;
    customDraw.nmcd.uItemState = CDIS_SELECTED;

    const auto result = window.HandleCustomDrawNotification(reinterpret_cast<LPARAM>(&customDraw));
    REQUIRE(result.has_value());
    CHECK(*result == static_cast<LRESULT>(CDRF_SKIPDEFAULT));

    const auto cardPixel = ::GetPixel(deviceContext, 340, 68);
    CHECK(cardPixel != CLR_INVALID);
    CHECK(GetRValue(cardPixel) > 245);
    CHECK(GetGValue(cardPixel) > 245);
    CHECK(GetBValue(cardPixel) > 245);

    ::SelectObject(deviceContext, oldBitmap);
    ::DeleteObject(bitmap);
    ::DeleteDC(deviceContext);
    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window can switch between detailed and compact list metrics on a real hwnd") {
    WindowActionFixture fixture;
    fixture.favorites.InsertText(
        L"fav-1",
        L"Long favorite title that needs more room",
        L"Long favorite note for details",
        L"Long favorite content for preview",
        L"All",
        100);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.AttachContentModel(&fixture.model);
    window.SwitchTab(winclipboardx::PopupTab::Favorites);
    window.SetListPresentation(false, true);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);

    RECT rowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &rowRect, LVIR_BOUNDS) != FALSE);
    CHECK(rowRect.top >= 0);
    CHECK(rowRect.top <= 4);

    auto imageList = ListView_GetImageList(listHandle, LVSIL_SMALL);
    REQUIRE(imageList != nullptr);
    int imageWidth = 0;
    int imageHeight = 0;
    REQUIRE(ImageList_GetIconSize(imageList, &imageWidth, &imageHeight) != FALSE);
    CHECK(imageHeight >= 88);

    window.SetListPresentation(true, false);
    PumpWindowMessages();

    imageList = ListView_GetImageList(listHandle, LVSIL_SMALL);
    REQUIRE(imageList != nullptr);
    REQUIRE(ImageList_GetIconSize(imageList, &imageWidth, &imageHeight) != FALSE);
    CHECK(imageHeight <= 72);
    REQUIRE(ListView_GetItemRect(listHandle, 0, &rowRect, LVIR_BOUNDS) != FALSE);
    CHECK(rowRect.top >= 0);
    CHECK(rowRect.top <= 4);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("main window favorites list suppresses the native report header so the first row reaches the top") {
    WindowActionFixture fixture;
    fixture.favorites.InsertText(L"fav-1", L"OTP", L"Bank", L"123456", L"All", 100);

    winclipboardx::MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)) == true);
    REQUIRE(window.Handle() != nullptr);
    window.AttachContentModel(&fixture.model);
    window.SwitchTab(winclipboardx::PopupTab::Favorites);
    window.ShowPopup();
    ActivatePopupWindow(window.Handle());

    const auto listHandle = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(listHandle != nullptr);
    CHECK((::GetWindowLongPtrW(listHandle, GWL_STYLE) & LVS_NOCOLUMNHEADER) != 0);

    if (const auto header = ListView_GetHeader(listHandle); header != nullptr) {
        CHECK(::IsWindowVisible(header) == FALSE);
    }

    RECT rowRect{};
    REQUIRE(ListView_GetItemRect(listHandle, 0, &rowRect, LVIR_BOUNDS) != FALSE);
    CHECK(rowRect.top >= 0);
    CHECK(rowRect.top <= 4);

    ::DestroyWindow(window.Handle());
}

TEST_CASE("favorite edit targets the original id when a refresh reorders rows during the dialog") {
    WindowActionFixture fixture;
    fixture.favorites.InsertText(L"original", L"Before", L"", L"full original content", L"All", 100);
    winclipboardx::MainWindow window;
    REQUIRE(window.Create(nullptr));
    window.AttachContentModel(&fixture.model);
    window.SwitchTab(winclipboardx::PopupTab::Favorites);
    winclipboardx::FavoriteEditDialog dialog(
        [&](const winclipboardx::FavoriteEditDialogIntent& intent, winclipboardx::FavoriteEditDialogState& state) {
            REQUIRE(intent.availableGroups.size() == 1);
            CHECK(intent.availableGroups.front() == L"All");
            CHECK(intent.initialState.textContent == L"full original content");
            fixture.favorites.InsertText(L"new first row", L"Other", L"", L"leave untouched", L"All", 200);
            fixture.model.Refresh();
            state.title = L"Edited original";
            return true;
        });
    const auto updated = window.EditSelectedFavorite(dialog);
    REQUIRE(updated.has_value());
    CHECK(updated->id == L"original");
    CHECK(fixture.favorites.GetById(L"original")->title == L"Edited original");
    CHECK(fixture.favorites.GetById(L"new first row")->title == L"Other");
}
