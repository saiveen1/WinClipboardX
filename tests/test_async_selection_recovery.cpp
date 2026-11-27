#include <doctest/doctest.h>

#include "app/BackgroundPageLoader.h"
#include "core/PasteService.h"
#include "platform/ClipboardWatcher.h"
#include "storage/FavoritesRepository.h"
#include "ui/MainWindow.h"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <stdexcept>

using namespace winclipboardx;

namespace {
struct ScratchDatabase {
    std::filesystem::path root = std::filesystem::temp_directory_path() /
        (L"winclipboardx-selection-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
         std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()));
    ~ScratchDatabase() { std::error_code error; std::filesystem::remove_all(root, error); }
};

struct ReadyEvent {
    HANDLE handle = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ~ReadyEvent() { ::CloseHandle(handle); }
    bool Drain(MainWindowContentModel& model) {
        const auto deadline = ::GetTickCount64() + 3000;
        while (model.IsLoading()) {
            model.DrainAsyncResults();
            if (!model.IsLoading()) return true;
            const auto now = ::GetTickCount64();
            if (now >= deadline || ::WaitForSingleObject(handle, static_cast<DWORD>(deadline - now)) != WAIT_OBJECT_0)
                return false;
        }
        return true;
    }
};

MainWindowPlatformHooks HiddenHooks() {
    MainWindowPlatformHooks hooks;
    hooks.showWindow = [](HWND, const MainWindowShowRequest&) {};
    hooks.hideWindow = [](HWND) {};
    hooks.getForegroundWindow = [] { return HWND{}; };
    return hooks;
}

class FailingPageLoader final : public ClipboardPageLoader {
public:
    explicit FailingPageLoader(std::shared_ptr<std::atomic<bool>> fail,
        std::shared_ptr<std::atomic<int>> calls) : fail_(std::move(fail)), calls_(std::move(calls)) {}
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
        ++*calls_;
        if (request.offset == 50 && *fail_) throw std::runtime_error("Synthetic page failure");
        HistoryPageResult result;
        result.request = request;
        result.totalCount = 150;
        for (int index = request.offset; index < std::min(150, request.offset + request.limit); ++index) {
            HistoryItem item;
            item.id = index + 1;
            item.textContent = L"Synthetic row";
            result.items.push_back(std::move(item));
        }
        return result;
    }
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override { return LoadHistoryPage(request); }
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest&) const override { return {}; }
    bool PasteHistoryItem(long long, bool, long long) override { return false; }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override { return {}; }
private:
    std::shared_ptr<std::atomic<bool>> fail_;
    std::shared_ptr<std::atomic<int>> calls_;
};

struct RestoreState {
    std::atomic<bool> pinned{false};
    std::atomic<int> failure{0};
    std::atomic<int> lookups{0};
    long long deleted = 0;
};

class RestoreLoader final : public ClipboardPageLoader {
public:
    explicit RestoreLoader(RestoreState& state) : state_(state) {}
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
        HistoryPageResult result{request, 2, {}};
        for (int i = request.offset; i < std::min(2, request.offset + request.limit); ++i) {
            HistoryItem item;
            item.id = i == TargetIndex(request) ? 11 : 22;
            item.textContent = L"Synthetic row";
            result.items.push_back(std::move(item));
        }
        return result;
    }
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override { return LoadHistoryPage(request); }
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest&) const override { return {}; }
    std::optional<int> FindHistoryItemIndex(long long id, const ClipboardPageRequest& request, bool) const override {
        ++state_.lookups;
        const auto failure = state_.failure.load();
        if (failure == 1) throw std::runtime_error("Synthetic selection lookup failure");
        if (failure == 2 || id != 11) return std::nullopt;
        return TargetIndex(request);
    }
    std::optional<HistoryItem> TogglePinnedHistoryItem(long long id, long long) override {
        HistoryItem item;
        item.id = id;
        item.pinned = state_.pinned = true;
        return item;
    }
    bool DeleteHistoryItem(long long id) override { state_.deleted = id; return true; }
    bool PasteHistoryItem(long long, bool, long long) override { return false; }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override { return {}; }
private:
    int TargetIndex(const ClipboardPageRequest& request) const {
        return state_.pinned || request.historySortMode != HistorySortMode::ListOrder ? 1 : 0;
    }
    RestoreState& state_;
};
}

TEST_CASE("async pin and unpin retain the same filtered history identity across pages") {
    ScratchDatabase scratch;
    const auto path = scratch.root / L"history.db";
    auto database = Database::OpenFile(path.wstring());
    HistoryRepository history(*database);
    FavoritesRepository favorites(*database);
    ClipboardWatcher watcher;
    long long pastedId = 0;
    PasteService paste(history, watcher, [&](const HistoryItem& item) { pastedId = item.id; return true; }, [] { return true; });
    ClipboardController controller(history, favorites, paste);
    long long target = 0;
    for (int index = 0; index < 120; ++index) {
        const auto id = history.InsertText(L"match row " + std::to_wstring(index), L"", false, 100 + index);
        if (index == 0) target = id;
        history.InsertText(L"other row " + std::to_wstring(index), L"", false, 100 + index);
    }
    for (int index = 0; index < 65; ++index) {
        history.InsertText(L"match pinned " + std::to_wstring(index), L"", true, 500 + index);
        history.InsertText(L"other pinned " + std::to_wstring(index), L"", true, 500 + index);
    }
    ReadyEvent ready;
    MainWindowContentModel model(controller, ClipboardPageRequest{0, 50});
    MainWindow window({}, HiddenHooks());
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    window.SetImagePreviewEnabled(false);
    model.EnableAsync([path] { return CreateBackgroundPageLoader(path.wstring()); }, [&] { ::SetEvent(ready.handle); });
    window.AttachContentModel(&model);
    struct Detach { MainWindow& window; MainWindowContentModel& model;
        ~Detach() { model.StopAsync(); window.AttachContentModel(nullptr); } } detach{window, model};
    window.SetSearch(L"match");
    REQUIRE(ready.Drain(model));
    REQUIRE(model.RowCount() == 185);
    // Scroll the native viewport first: its cache hints may retire prefetch work
    // requested while the control still displays the old viewport.
    window.SetSelectedIndex(184);
    const auto list = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(list != nullptr);
    REQUIRE(ListView_GetNextItem(list, -1, LVNI_SELECTED) == 184);
    const int top = ListView_GetTopIndex(list);
    const int visibleCount = std::max(1, ListView_GetCountPerPage(list));
    INFO("native viewport ", top, "..", top + visibleCount);
    REQUIRE(top <= 184);
    REQUIRE(top + visibleCount >= 184);
    NMLVCACHEHINT hint{};
    hint.hdr.hwndFrom = list;
    hint.hdr.code = LVN_ODCACHEHINT;
    hint.iFrom = top;
    hint.iTo = top + visibleCount;
    ::SendMessageW(window.Handle(), WM_NOTIFY, ::GetDlgCtrlID(list), reinterpret_cast<LPARAM>(&hint));
    REQUIRE(ready.Drain(model));
    REQUIRE(window.GetSelectedItemMetadata());
    REQUIRE(window.GetSelectedItemMetadata()->historyId == target);
    REQUIRE(window.TogglePinnedOnSelectedHistoryItem(10000));
    CHECK_FALSE(window.DeleteSelectedHistoryItem());
    REQUIRE(ready.Drain(model));
    REQUIRE(window.GetSelectedItemMetadata());
    CHECK(window.GetSelectedItemMetadata()->historyId == target);
    CHECK(window.State().SelectedIndex() == 0);
    REQUIRE(window.TogglePinnedOnSelectedHistoryItem(10001));
    REQUIRE(ready.Drain(model));
    REQUIRE(window.GetSelectedItemMetadata());
    CHECK(window.GetSelectedItemMetadata()->historyId == target);
    CHECK(window.State().SelectedIndex() == 65);
    CHECK(window.ExecuteSelectedItem(false, 10002));
    CHECK(pastedId == target);
    CHECK(window.DeleteSelectedHistoryItem());
    CHECK_FALSE(history.GetById(target));
    CHECK(history.ListPage(0, 1, L"match").totalCount == 184);
}

TEST_CASE("history index lookup respects image filters and deterministic equal-rank ordering") {
    auto database = Database::OpenInMemory();
    HistoryRepository history(*database);
    const auto text = history.InsertText(L"match", L"", true, 100);
    const auto first = history.InsertImage(L"match-one.png", L"", L"one", true, 100);
    const auto second = history.InsertImage(L"match-two.png", L"", L"two", true, 100);
    CHECK(history.FindIndex(second, L"match", ItemKind::Image) == 0);
    CHECK(history.FindIndex(first, L"match", ItemKind::Image) == 1);
    CHECK_FALSE(history.FindIndex(text, L"match", ItemKind::Image));
    CHECK_FALSE(history.FindIndex(first, L"missing", ItemKind::Image));
    const auto page = history.ListPage(0, 10, L"match", ItemKind::Image);
    REQUIRE(page.size() == 2);
    CHECK(page[0].id == second);
    CHECK(page[1].id == first);
}

TEST_CASE("failed middle pages expose retry and recover on reopening or F5 without paint retries") {
    for (const bool reopen : {false, true}) {
        auto fail = std::make_shared<std::atomic<bool>>(true);
        auto calls = std::make_shared<std::atomic<int>>(0);
        FailingPageLoader commands(fail, calls);
        ReadyEvent ready;
        MainWindowContentModel model(commands, ClipboardPageRequest{0, 50});
        MainWindow window({}, HiddenHooks());
        REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
        window.SetImagePreviewEnabled(false);
        window.SetAutoHideOnFocusLoss(false);
        model.EnableAsync([fail, calls] { return std::make_unique<FailingPageLoader>(fail, calls); },
            [&] { ::SetEvent(ready.handle); });
        window.AttachContentModel(&model);
        struct Detach { MainWindow& window; MainWindowContentModel& model;
            ~Detach() { model.StopAsync(); window.AttachContentModel(nullptr); } } detach{window, model};
        window.ShowPopup();
        REQUIRE(ready.Drain(model));
        model.PrimeVisibleRange(50, 55);
        REQUIRE(ready.Drain(model));
        REQUIRE(model.RowCount() == 150);
        CHECK_FALSE(model.ActivePageItemAt(50));
        CHECK(window.ActivityText().find(L"F5") != std::wstring::npos);
        const int before = calls->load();
        for (int paint = 0; paint < 20; ++paint) {
            model.PrimeVisibleRange(50, 55);
            model.DrainAsyncResults();
        }
        CHECK(calls->load() == before);
        *fail = false;
        if (reopen) { window.HidePopup(); window.ShowPopup(); }
        else REQUIRE(window.RouteKeyDown(VK_F5));
        REQUIRE(ready.Drain(model));
        model.PrimeVisibleRange(50, 55);
        REQUIRE(ready.Drain(model));
        REQUIRE(model.ActivePageItemAt(50));
        CHECK(model.LastError().empty());
        CHECK(window.ActivityText().empty());
    }
}

TEST_CASE("px1593 failed selection restore clears unsafe rows and retries only the original identity") {
    for (const int scenario : {0, 1, 2, 3}) {
        CAPTURE(scenario);
        RestoreState state;
        RestoreLoader commands(state);
        ReadyEvent ready;
        MainWindowContentModel model(commands, ClipboardPageRequest{0, 1});
        MainWindow window({}, HiddenHooks());
        REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
        window.SetImagePreviewEnabled(false);
        window.SetAutoHideOnFocusLoss(false);
        if (scenario != 3) {
            model.EnableAsync([&] { return std::make_unique<RestoreLoader>(state); },
                [&] { ::SetEvent(ready.handle); });
        }
        window.AttachContentModel(&model);
        struct Detach { MainWindow& window; MainWindowContentModel& model;
            ~Detach() { model.StopAsync(); window.AttachContentModel(nullptr); } } detach{window, model};
        window.ShowPopup();
        REQUIRE(ready.Drain(model));
        REQUIRE(window.GetSelectedItemMetadata());
        REQUIRE(window.GetSelectedItemMetadata()->historyId == 11);
        if (scenario == 2) {
            REQUIRE(window.ShowSelectedHistoryContext(HistorySortMode::FirstCaptured));
            REQUIRE(ready.Drain(model));
            REQUIRE(window.State().SelectedIndex() == 1);
        }

        state.failure = scenario == 1 ? 2 : 1; // Missing target is as unsafe as a thrown lookup.
        if (scenario == 0) REQUIRE(window.TogglePinnedOnSelectedHistoryItem(100));
        else if (scenario == 2) REQUIRE(window.ReturnFromHistoryContext());
        else REQUIRE(window.ShowSelectedHistoryContext(HistorySortMode::FirstCaptured));
        if (scenario != 3) CHECK(model.IsRestoringHistorySelection());
        CHECK_FALSE(window.DeleteSelectedHistoryItem());
        REQUIRE(ready.Drain(model));
        CHECK_FALSE(model.IsRestoringHistorySelection());
        CHECK(model.RowCount() == 0);
        CHECK_FALSE(window.GetSelectedItemMetadata());
        CHECK_FALSE(window.DeleteSelectedHistoryItem());
        CHECK(state.deleted == 0);
        CHECK(window.ActivityText().find(L"F5") != std::wstring::npos);
        const auto calls = state.lookups.load();
        model.PrimeVisibleRange(0, 1);
        CHECK_FALSE(model.IsLoading());
        CHECK(state.lookups == calls);

        state.failure = 0;
        if (scenario == 1) { window.HidePopup(); window.ShowPopup(); }
        else REQUIRE(window.RouteKeyDown(VK_F5));
        REQUIRE(ready.Drain(model));
        REQUIRE(window.GetSelectedItemMetadata());
        CHECK(window.GetSelectedItemMetadata()->historyId == 11);
        CHECK(window.State().SelectedIndex() == (scenario == 2 ? 0 : 1));
        CHECK(window.ActivityText().empty());
        CHECK(window.DeleteSelectedHistoryItem());
        CHECK(state.deleted == 11);
    }
}
