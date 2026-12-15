#include "ui/UiLanguage.h"
#include <doctest/doctest.h>

#include "app/BackgroundPageLoader.h"
#include "core/PasteService.h"
#include "platform/ClipboardWatcher.h"
#include "storage/FavoritesRepository.h"
#include "storage/Schema.h"
#include "LegacySchemaFixture.h"
#include "ui/MainWindow.h"

#include <algorithm>
#include <filesystem>
#include <chrono>

using namespace winclipboardx;

namespace {
constexpr long long kTime = 1794000000000LL;

struct ScratchHistory {
    std::filesystem::path root = std::filesystem::temp_directory_path() /
        (L"winclipboardx-context-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
         std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()));
    ~ScratchHistory() { std::error_code error; std::filesystem::remove_all(root, error); }
};

struct ReadyEvent {
    HANDLE event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ~ReadyEvent() { ::CloseHandle(event); }
    bool Drain(MainWindowContentModel& model) {
        const auto deadline = ::GetTickCount64() + 3000;
        while (model.IsLoading()) {
            model.DrainAsyncResults();
            if (!model.IsLoading()) return true;
            const auto now = ::GetTickCount64();
            if (now >= deadline || ::WaitForSingleObject(event, static_cast<DWORD>(deadline - now)) != WAIT_OBJECT_0)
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
}

TEST_CASE("history context timeline preserves first capture after reuse and ignores pins") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    const auto auth = history.InsertText(L"synthetic authorization", L"", false, kTime);
    const auto email = history.InsertText(L"account@example.invalid", L"", false, kTime + 15000);
    const auto password = history.InsertText(L"synthetic password", L"", false, kTime + 22000);
    const auto image = history.InsertImage(L"synthetic.png", L"", L"img", true, kTime + 24000);
    const auto secret = history.InsertText(L"synthetic 2fa", L"", false, kTime + 27000);
    history.RefreshCapturedText(email, kTime + 9000000);
    history.SetPinned(auth, true, kTime + 9500000);
    const auto page = history.ListPage(0, 10, L"", std::nullopt, 0, HistorySortMode::FirstCaptured);
    REQUIRE(page.size() == 5);
    CHECK(page[0].id == secret);
    CHECK(page[1].id == image);
    CHECK(page[2].id == password);
    CHECK(page[3].id == email);
    CHECK(page[4].id == auth);
    CHECK(history.FindIndex(email, L"", std::nullopt, HistorySortMode::FirstCaptured) == 3);
    CHECK(history.FindIndex(email, L"", std::nullopt, HistorySortMode::LastActivity) == 1);
    CHECK(history.GetById(email)->createdAt == kTime + 15000);
    CHECK_FALSE(history.FindIndex(999999, L"", std::nullopt, HistorySortMode::FirstCaptured));
}

TEST_CASE("history context timeline normalizes legacy seconds with stable ties and page indices") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    const auto seconds = history.InsertText(L"match seconds", L"", false, kTime / 1000);
    const auto millis = history.InsertText(L"match millis", L"", true, kTime);
    const auto image = history.InsertImage(L"match.png", L"", L"img", false, kTime + 1000);
    for (const auto mode : {HistorySortMode::FirstCaptured, HistorySortMode::LastActivity}) {
        const auto page = history.ListPage(1, 2, L"match", std::nullopt, 8, mode);
        REQUIRE(page.size() == 2);
        CHECK(page.totalCount == 3);
        CHECK(page[0].id == millis);
        CHECK(page[1].id == seconds);
        CHECK(page[0].textContent.size() == 8);
        CHECK(history.FindIndex(seconds, L"match", std::nullopt, mode) == 2);
        CHECK(history.FindIndex(image, L"match", ItemKind::Image, mode) == 0);
        CHECK_FALSE(history.FindIndex(seconds, L"match", ItemKind::Image, mode));
        CHECK_FALSE(history.FindIndex(seconds, L"absent", std::nullopt, mode));
    }
}

TEST_CASE("history context timeline ranks and tail pages agree across normalized timestamp ties") {
    auto db = Database::OpenInMemory();
    db->Execute("WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<73) "
        "INSERT INTO history_items(id,item_kind,text_content,dedup_key,is_pinned,order_rank,created_at,updated_at) "
        "SELECT x,'text','row '||x,'key',x%2,1000-x,"
        "(1794000000+x%7)*CASE WHEN x%2=0 THEN 1 ELSE 1000 END,"
        "(1794000000+x%3)*CASE WHEN x%5=0 THEN 1 ELSE 1000 END FROM n");
    HistoryRepository history(*db);
    for (auto mode : {HistorySortMode::FirstCaptured, HistorySortMode::LastActivity}) {
        std::vector<int> expected;
        for (int id = 1; id <= 73; ++id) expected.push_back(id);
        const int groups = mode == HistorySortMode::FirstCaptured ? 7 : 3;
        std::sort(expected.begin(), expected.end(), [&](int a, int b) {
            return a % groups != b % groups ? a % groups > b % groups : a > b;
        });
        for (int start : {0, 1, 31, 32, 33, 55, 68, 72, 73}) {
            CAPTURE(start);
            const auto page = history.ListPage(start, 9, L"", {}, 512, mode);
            REQUIRE(page.totalCount == 73);
            REQUIRE(page.size() == static_cast<size_t>(std::min(9, 73 - start)));
            for (size_t i = 0; i < page.size(); ++i) {
                const int index = start + static_cast<int>(i);
                CHECK(page[i].id == expected[index]);
                CHECK(page[i].textContent == L"row " + std::to_wstring(expected[index]));
                CHECK(history.FindIndex(expected[index], L"", {}, mode) == index);
            }
        }
    }
}

TEST_CASE("history context return uses only the exact list, order and snapshot") {
    auto db = Database::OpenInMemory();
    db->Execute("INSERT INTO history_items(id,item_kind,text_content,search_terms,image_rel_path,dedup_key,is_pinned,order_rank,created_at,updated_at) VALUES"
        "(1,'text','outside','',NULL,'a',0,200,1,1),"
        "(2,'text','xxNested','',NULL,'b',0,7,2,7),"
        "(3,'image',NULL,'','nested.png','c',0,7,3,7),"
        "(4,'text','alias','nested',NULL,'d',1,1,4,1),"
        "(5,'text','nest','',NULL,'e',0,10,5,10)");
    HistoryRepository history(*db);
    REQUIRE(history.ListPage(0, 0, L"nest", {}, 512, HistorySortMode::ListOrder, 50).totalCount == 4);
    const auto first = history.ListPage(0, 1, L"nested", {}, 512);
    REQUIRE(first.size() == 1);
    CHECK(first.front().id == 4);
    REQUIRE(history.ListPage(0, 5, L"", {}, 512, HistorySortMode::FirstCaptured).size() == 5);
    CHECK(history.FindIndex(4, L"NESTED") == 0);
    CHECK(history.FindIndex(3, L"nested") == 1);
    CHECK(history.FindIndex(2, L"nested") == 2);
    CHECK_FALSE(history.FindIndex(1, L"nested"));
    CHECK_FALSE(history.FindIndex(5, L"nested"));
    CHECK(history.FindIndex(5, L"nest") == 1);
    CHECK(history.FindIndex(3, L"nested", ItemKind::Image) == 0);
    CHECK_FALSE(history.FindIndex(3, L"nested", ItemKind::Text));
    CHECK(history.FindIndex(4, L"nested", {}, HistorySortMode::LastActivity) == 2);
    db->Execute("BEGIN; DELETE FROM history_items WHERE id=4");
    CHECK_FALSE(history.FindIndex(4, L"nested"));
    CHECK(history.FindIndex(3, L"nested") == 0);
    db->Execute("ROLLBACK");
    CHECK(history.FindIndex(4, L"nested") == 0);
    REQUIRE(history.ListPage(0, 3, L"nested", {}, 512).size() == 3);
    auto writer = db->Clone();
    writer->Execute("UPDATE history_items SET is_pinned=1,order_rank=99 WHERE id=2; DELETE FROM history_items WHERE id=4");
    CHECK(history.FindIndex(2, L"nested") == 0);
    CHECK_FALSE(history.FindIndex(4, L"nested"));
}

TEST_CASE("history context keeps direct search positions across unordered ID batches without a hint") {
    auto db = Database::OpenInMemory();
    db->Execute("WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<4096) "
        "INSERT INTO history_items(id,item_kind,text_content,search_terms,dedup_key,is_pinned,order_rank,created_at,updated_at) "
        "SELECT x,'text','value',CASE WHEN x%2=0 THEN 'anchor' ELSE 'outside' END,'key',x%5=0,x%7,x,x%3 FROM n");
    HistoryPageTimings t;
    HistoryRepository history(*db, &t);
    const auto orderedId = [&](int index) {
        auto sql = db->Prepare(L"SELECT id FROM history_items WHERE id%2=0 ORDER BY is_pinned DESC,order_rank DESC,updated_at DESC,id DESC LIMIT 1 OFFSET ?");
        sql.Bind(1, index);
        REQUIRE(sql.Step());
        return sql.ColumnInt64(0);
    };
    REQUIRE(history.ListPage(0, 50, L"anchor", {}, 512).totalCount == 2048);
    for (auto mode : {HistorySortMode::FirstCaptured, HistorySortMode::LastActivity}) {
        const auto all = history.ListPage(0, 50, L"", {}, 512, mode);
        REQUIRE(all.totalCount == 4096);
        REQUIRE(all.size() == 50);
        CHECK(history.ListPage(50, 50, L"", {}, 512, mode).totalCount == 4096);
        CHECK(t.countPath == HistoryPageTimings::CountPath::ExactCache);
        for (int index : {0, 49, 50, 511, 512, 513, 1024, 1536, 2047}) {
            CAPTURE(index);
            CHECK(history.FindIndex(orderedId(index), L"Anchor") == index);
        }
        CHECK_FALSE(history.FindIndex(1, L"anchor"));
        const auto back = history.ListPage(2045, 50, L"anchor", {}, 512);
        REQUIRE(back.size() == 3);
        CHECK(t.countPath == HistoryPageTimings::CountPath::ExactCache);
        for (int i = 0; i < 3; ++i) CHECK(back[i].id == orderedId(2045 + i));
    }
    REQUIRE(history.ListPage(0, 50, L"", {}, 512, HistorySortMode::FirstCaptured).size() == 50);
    auto writer = db->Clone();
    writer->Execute("UPDATE history_items SET is_pinned=1,order_rank=999 WHERE id=2");
    CHECK(history.FindIndex(2, L"anchor") == 0);
    CHECK(history.ListPage(0, 50, L"anchor", {}, 512).totalCount == 2048);
    CHECK(t.countPath == HistoryPageTimings::CountPath::Full);
}

TEST_CASE("history context upgrade creates time indices without changing clipboard records") {
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    winclipboardx::test::CreateLegacyV5Fixture(*db);
    HistoryRepository history(*db);
    const auto id = history.InsertText(L"synthetic preserved text", L"", false, kTime);
    db->Execute("DROP INDEX idx_history_first_captured");
    db->Execute("DROP INDEX idx_history_last_activity");
    db->Execute("PRAGMA user_version=4");
    EnsureSchema(*db);
    auto indices = db->Prepare(L"SELECT count(*) FROM sqlite_master WHERE name IN ('idx_history_first_captured','idx_history_last_activity')");
    REQUIRE(indices.Step());
    CHECK(indices.ColumnInt(0) == 2);
    CHECK(history.GetById(id)->textContent == L"synthetic preserved text");
    CHECK(history.GetById(id)->createdAt == kTime);
    auto plan = db->Prepare(L"EXPLAIN QUERY PLAN SELECT id FROM history_items ORDER BY "
        L"CASE WHEN created_at BETWEEN 1000000000 AND 9999999999 THEN created_at * 1000 ELSE created_at END DESC, id DESC LIMIT 50");
    REQUIRE(plan.Step());
    CHECK(plan.ColumnText(3).find(L"idx_history_first_captured") != std::wstring::npos);
}

TEST_CASE("history context search round trip retains identity across pages in sync and async windows") {
    for (const bool asynchronous : {false, true}) {
        INFO("async=", asynchronous);
        ScratchHistory scratch;
        const auto path = scratch.root / L"history.db";
        auto db = Database::OpenFile(path.wstring());
        HistoryRepository history(*db);
        FavoritesRepository favorites(*db);
        ClipboardWatcher watcher;
        long long pasted = 0;
        PasteService paste(history, watcher, [&](const HistoryItem& item) { pasted = item.id; return true; }, [] { return true; });
        ClipboardController controller(history, favorites, paste);
        long long anchor = 0;
        long long neighbor = 0;
        db->Execute("BEGIN");
        for (int i = 0; i < 230; ++i) {
            const auto id = history.InsertText(i == 100 ? L"account@example.invalid" : L"synthetic row " + std::to_wstring(i),
                L"", i % 20 == 0, kTime + i * 1000);
            if (i == 100) anchor = id;
            if (i == 101) neighbor = id;
        }
        history.RefreshCapturedText(anchor, kTime + 999000);
        db->Execute("COMMIT");
        ReadyEvent ready;
        MainWindowContentModel model(controller, ClipboardPageRequest{0, 20});
        MainWindow window({}, HiddenHooks());
        REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
        window.SetImagePreviewEnabled(false);
        window.SetAutoHideOnFocusLoss(false);
        if (asynchronous) model.EnableAsync([path] { return CreateBackgroundPageLoader(path.wstring()); },
            [&] { ::SetEvent(ready.event); });
        window.AttachContentModel(&model);
        struct Detach { MainWindow& window; MainWindowContentModel& model;
            ~Detach() { model.StopAsync(); window.AttachContentModel(nullptr); } } detach{window, model};
        window.ShowPopup();
        window.SetSearch(L"account@example.invalid");
        REQUIRE(ready.Drain(model));
        REQUIRE(window.GetSelectedItemMetadata());
        REQUIRE(window.GetSelectedItemMetadata()->historyId == anchor);
        REQUIRE(window.RouteKeyDown(VK_RETURN, MainWindowKeyModifiers{false, true}));
        if (asynchronous) CHECK_FALSE(window.DeleteSelectedHistoryItem());
        REQUIRE(ready.Drain(model));
        CHECK(pasted == 0);
        CHECK(model.RowCount() == 230);
        CHECK(window.State().Search().empty());
        CHECK(window.State().SelectedIndex() == 129);
        REQUIRE(window.GetSelectedItemMetadata());
        CHECK(window.GetSelectedItemMetadata()->historyId == anchor);
        CHECK(window.GetSelectedItemMetadata()->contextAnchor);
        REQUIRE(model.ActivePageItemAt(128));
        CHECK(model.ActivePageItemAt(128)->historyId == neighbor);
        const auto list = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
        const auto top = ListView_GetTopIndex(list);
        CHECK(top < 129);
        CHECK(top + ListView_GetCountPerPage(list) > 129);
        // Move away from the anchor; Back must still restore the original search hit.
        window.SetSelectedIndex(128);
        CHECK(model.ExecuteItemAt(128, false, kTime + 1000000));
        CHECK(pasted == neighbor);
        REQUIRE(window.RouteKeyDown(VK_ESCAPE));
        REQUIRE(ready.Drain(model));
        CHECK(window.State().IsVisible());
        CHECK(window.State().Search() == L"account@example.invalid");
        REQUIRE(window.GetSelectedItemMetadata());
        CHECK(window.GetSelectedItemMetadata()->historyId == anchor);
        CHECK_FALSE(model.InHistoryContext());
        // Returning immediately cancels an in-flight timeline generation.
        REQUIRE(window.ShowSelectedHistoryContext(HistorySortMode::LastActivity));
        REQUIRE(window.ReturnFromHistoryContext());
        REQUIRE(ready.Drain(model));
        CHECK(model.RowCount() == 1);
        REQUIRE(window.GetSelectedItemMetadata());
        CHECK(window.GetSelectedItemMetadata()->historyId == anchor);
        // A new query exits timeline mode instead of searching only that timeline.
        REQUIRE(window.ShowSelectedHistoryContext());
        window.SetSearch(L"synthetic row");
        REQUIRE(ready.Drain(model));
        CHECK_FALSE(model.InHistoryContext());
        CHECK(model.Request().historySortMode == HistorySortMode::ListOrder);
        CHECK(model.RowCount() == 229);
    }
}

TEST_CASE("history context image search reveals text neighbors and restores the image filter") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    FavoritesRepository favorites(*db);
    ClipboardWatcher watcher;
    PasteService paste(history, watcher, [](const HistoryItem&) { return true; }, [] { return true; });
    ClipboardController controller(history, favorites, paste);
    history.InsertText(L"synthetic password", L"", false, kTime);
    const auto image = history.InsertImage(L"synthetic-2fa.png", L"", L"img", false, kTime + 1000);
    MainWindowContentModel model(controller);
    model.SwitchTab(PopupTab::Images);
    model.SetSearch(L"synthetic-2fa");
    REQUIRE(model.ShowHistoryContext(0, HistorySortMode::FirstCaptured));
    CHECK(model.ActiveTab() == PopupTab::History);
    CHECK(model.RowCount() == 2);
    CHECK(model.ActivePageItemAt(1)->textContent == L"synthetic password");
    REQUIRE(model.ReturnFromHistoryContext());
    CHECK(model.ActiveTab() == PopupTab::Images);
    CHECK(model.Search() == L"synthetic-2fa");
    CHECK(model.RowCount() == 1);
    CHECK(model.ActivePageItemAt(0)->historyId == image);
    history.DeleteById(image);
    model.Refresh();
    CHECK_FALSE(model.ShowHistoryContext(0, HistorySortMode::FirstCaptured));
}

TEST_CASE("history context native menu selects activity order and back restores search") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    FavoritesRepository favorites(*db);
    ClipboardWatcher watcher;
    PasteService paste(history, watcher, [](const HistoryItem&) { return true; }, [] { return true; });
    ClipboardController controller(history, favorites, paste);
    const auto email = history.InsertText(L"account@example.invalid", L"", false, kTime);
    history.InsertText(L"synthetic password", L"", false, kTime + 1000);
    history.RefreshCapturedText(email, kTime + 2000);
    MainWindowContentModel model(controller);
    auto hooks = HiddenHooks();
    int menus = 0;
    hooks.showPopupMenu = [&](const MainWindowPopupMenuRequest& request) -> std::optional<UINT> {
        ++menus;
        REQUIRE(request.items.size() == 2);
        CHECK(request.items[0].label.find(winclipboardx::UiText(L"first capture", L"首次记录")) != std::wstring::npos);
        CHECK(request.items[1].label.find(winclipboardx::UiText(L"latest activity", L"最近活动")) != std::wstring::npos);
        return request.items[1].id;
    };
    MainWindow window({}, hooks);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    window.SetImagePreviewEnabled(false);
    window.AttachContentModel(&model);
    struct Detach { MainWindow& window; ~Detach() { window.AttachContentModel(nullptr); } } detach{window};
    window.ShowPopup();
    window.SetSearch(L"account@example.invalid");
    const auto list = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(list);
    NMITEMACTIVATE click{};
    click.iItem = 0;
    REQUIRE(window.RouteControlNotification(list, NM_RCLICK, 0, reinterpret_cast<LPARAM>(&click)));
    CHECK(menus == 1);
    CHECK(model.Request().historySortMode == HistorySortMode::LastActivity);
    CHECK(window.State().SelectedIndex() == 0);
    REQUIRE(window.GetSelectedItemMetadata());
    CHECK(window.GetSelectedItemMetadata()->historyId == email);
    POINT back{340, 60};
    ::ClientToScreen(window.Handle(), &back);
    CHECK(::SendMessageW(window.Handle(), WM_NCHITTEST, 0, MAKELPARAM(back.x, back.y)) == HTCLIENT);
    CHECK(window.RoutePointerUp(POINT{340, 60}));
    CHECK(window.State().Search() == L"account@example.invalid");
    CHECK_FALSE(model.InHistoryContext());
    // The same entry is reachable from the row's visible nearby button.
    RECT row{};
    REQUIRE(ListView_GetItemRect(list, 0, &row, LVIR_BOUNDS));
    click.ptAction = POINT{row.right - 6 - 10 - (4 * 34 + 3 * 6) + 17, row.top + 4 + 10 + 11};
    REQUIRE(window.RouteControlNotification(list, NM_CLICK, 0, reinterpret_cast<LPARAM>(&click)));
    CHECK(menus == 2);
    CHECK(model.InHistoryContext());
    window.SetWindowMetrics(320, 640, L"bottom_right");
    POINT narrowBack{276, 20};
    ::ClientToScreen(window.Handle(), &narrowBack);
    CHECK(::SendMessageW(window.Handle(), WM_NCHITTEST, 0, MAKELPARAM(narrowBack.x, narrowBack.y)) == HTCLIENT);
    CHECK(window.RoutePointerUp(POINT{276, 20}));
    CHECK_FALSE(model.InHistoryContext());
    REQUIRE(window.ShowSelectedHistoryContext());
    window.SwitchTab(PopupTab::Favorites);
    CHECK_FALSE(model.InHistoryContext());
    CHECK(model.Request().historySortMode == HistorySortMode::ListOrder);
}
