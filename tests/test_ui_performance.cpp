#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <ostream>
#include <stdexcept>
#include <thread>

#include "core/HistoryPrimeHandoff.h"
#include "ui/AsyncImageCache.h"
#include "ui/MainWindow.h"
#include "ui/PreviewWindow.h"
#include "ui/UiLanguage.h"

namespace {
using namespace winclipboardx;

struct SyntheticLoader : ClipboardPageLoader {
    mutable std::vector<std::wstring> queries;
    std::wstring text = L"synthetic text";
    std::shared_ptr<const HistoryListIdentity> listIdentity;
    int writes = 0;
    bool failWrites = false;
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
        queries.push_back(request.query);
        HistoryPageResult result;
        result.request = request;
        if (request.query != L"missing") {
            result.totalCount = 1;
            if (request.offset == 0) {
                result.listIdentity = listIdentity;
                HistoryItem item;
                item.id = 1;
                item.textContent = text;
                result.items.push_back(std::move(item));
            }
        }
        return result;
    }
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override { return LoadHistoryPage(request); }
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest&) const override { return {}; }
    bool DeleteHistoryItem(long long) override {
        ++writes;
        if (failWrites) throw std::runtime_error("database is busy");
        return true;
    }
    bool PasteHistoryItem(long long, bool, long long) override {
        ++writes;
        if (failWrites) throw std::runtime_error("database is busy");
        return true;
    }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override {
        ++writes;
        if (failWrites) throw std::runtime_error("database is busy");
        return {};
    }
};

struct HiddenWindow {
    SyntheticLoader loader;
    MainWindowContentModel model{loader};
    MainWindow window;
    HWND list = nullptr;
    explicit HiddenWindow(MainWindowPlatformHooks hooks = {}) : window({}, std::move(hooks)) {
        INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES};
        ::InitCommonControlsEx(&controls);
        window.SetImagePreviewEnabled(false);
        REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
        window.AttachContentModel(&model);
        list = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
        REQUIRE(list != nullptr);
    }
    ~HiddenWindow() { ::DestroyWindow(window.Handle()); }
};

MainWindowPlatformHooks WithSearchClock(ULONGLONG& tick) {
    MainWindowPlatformHooks hooks;
    hooks.searchTickMillis = [&tick] { return tick; };
    return hooks;
}

void QueueSearchTimer(HWND hwnd) {
    REQUIRE(::PostMessageW(hwnd, WM_TIMER, MainWindow::kSearchDebounceTimer, 0));
}

void PumpWindowMessages(HWND hwnd) {
    MSG message{};
    while (::PeekMessageW(&message, hwnd, 0, 0, PM_REMOVE)) ::DispatchMessageW(&message);
}

struct MemorySurface {
    HDC dc = ::CreateCompatibleDC(nullptr);
    HBITMAP bitmap = nullptr;
    HGDIOBJ previous = nullptr;
    MemorySurface() {
        const auto screen = ::GetDC(nullptr);
        bitmap = ::CreateCompatibleBitmap(screen, 800, 800);
        ::ReleaseDC(nullptr, screen);
        previous = ::SelectObject(dc, bitmap);
    }
    ~MemorySurface() { ::SelectObject(dc, previous); ::DeleteObject(bitmap); ::DeleteDC(dc); }
    void Print(HWND control) {
        RECT rect{}; ::GetClientRect(control, &rect);
        const auto brush = ::CreateSolidBrush(RGB(255, 0, 255));
        ::FillRect(dc, &rect, brush); ::DeleteObject(brush);
        ::SendMessageW(control, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT | PRF_ERASEBKGND);
    }
    std::vector<DWORD> Pixels() const {
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = 800;
        info.bmiHeader.biHeight = -800;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        std::vector<DWORD> pixels(800 * 800);
        REQUIRE(::SelectObject(dc, previous) == bitmap);
        const auto copied = ::GetDIBits(dc, bitmap, 0, 800, pixels.data(), &info, DIB_RGB_COLORS);
        REQUIRE(::SelectObject(dc, bitmap) == previous);
        REQUIRE(copied == 800);
        return pixels;
    }
};

void PumpUntil(ULONGLONG deadline) {
    do {
        MSG message{};
        while (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            ::TranslateMessage(&message); ::DispatchMessageW(&message);
        }
        ::Sleep(2);
    } while (::GetTickCount64() < deadline);
}

struct DecodeGate {
    std::mutex mutex;
    std::condition_variable condition;
    bool released = false;
    std::atomic<int> calls{0};
    std::shared_ptr<DecodedImage> Decode(const ImageDecodeRequest&) {
        ++calls;
        std::unique_lock<std::mutex> lock(mutex);
        condition.wait(lock, [this] { return released; });
        auto image = std::make_shared<DecodedImage>();
        image->width = image->height = image->sourceWidth = image->sourceHeight = 2;
        image->pixels.assign(4, 0xffffffff);
        return image;
    }
    void Release() { { std::lock_guard<std::mutex> lock(mutex); released = true; } condition.notify_all(); }
};

struct PagedLoader : ClipboardPageLoader {
    std::shared_ptr<std::atomic<int>> calls;
    explicit PagedLoader(std::shared_ptr<std::atomic<int>> count) : calls(std::move(count)) {}
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
        ++*calls;
        HistoryPageResult result;
        result.request = request;
        result.totalCount = 500;
        for (int index = request.offset; index < std::min(500, request.offset + request.limit); ++index) {
            HistoryItem item;
            item.id = index + 1;
            item.textContent = L"Synthetic row " + std::to_wstring(index);
            result.items.push_back(std::move(item));
        }
        return result;
    }
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override { return LoadHistoryPage(request); }
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest&) const override { return {}; }
    bool PasteHistoryItem(long long, bool, long long) override { return false; }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override { return {}; }
};

LRESULT CALLBACK CountNativeListUpdates(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                       UINT_PTR, DWORD_PTR context) {
    if (message == LVM_SETITEMCOUNT) ++*reinterpret_cast<int*>(context);
    return ::DefSubclassProc(hwnd, message, wParam, lParam);
}
}

TEST_CASE("list painting covers empty results and the area below the last row") {
    HiddenWindow fixture;
    MemorySurface surface;
    surface.Print(fixture.list);
    CHECK(::GetPixel(surface.dc, 25, 180) == RGB(240, 244, 249));
    fixture.window.SetSearch(L"missing");
    REQUIRE(ListView_GetItemCount(fixture.list) == 0);
    surface.Print(fixture.list);
    CHECK(::GetPixel(surface.dc, 25, 180) == RGB(240, 244, 249));
    fixture.window.SetSearch(L"");
    surface.Print(fixture.list);
    CHECK(::GetPixel(surface.dc, 25, 25) != RGB(255, 0, 255));
    CHECK(::GetPixel(surface.dc, 25, 180) == RGB(240, 244, 249));
}

TEST_CASE("repainting long list titles matches native ellipsis pixels across width and content changes") {
    HiddenWindow fixture;
    MemorySurface surface;
    int index = 0;
    for (const auto* phrase : {L"Simple & literal... ", L"中英混排 abc，中文。", L"e\u0301 àé … \U0001F600 ",
                              L"abc \u05e9\u05dc\u05d5\u05dd 123 ", L".........", L"WW\tII"}) {
        std::wstring text;
        while (text.size() < 215) text += phrase;
        text += L"end";
        if (index == 0) text.resize(512, L'Z');
        fixture.loader.text = text;
        fixture.loader.listIdentity = std::make_shared<const HistoryListIdentity>();
        const auto query = std::to_wstring(++index);
        fixture.window.SetSearch(query);
        for (int width : {420, 290, 640, 420}) {
            CAPTURE(index);
            CAPTURE(width);
            REQUIRE(::SetWindowPos(fixture.window.Handle(), nullptr, 0, 0, width, 570,
                                   SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
            surface.Print(fixture.list);
            const auto first = surface.Pixels();
            surface.Print(fixture.list);
            CHECK(bool(surface.Pixels() == first));
            fixture.window.SetSearch(L"missing");
            surface.Print(fixture.list);
            fixture.window.SetSearch(query);
            surface.Print(fixture.list);
            CHECK(bool(surface.Pixels() == first));
            const int saved = ::SaveDC(surface.dc);
            REQUIRE(saved != 0);
            REQUIRE(::IntersectClipRect(surface.dc, 65, 12, 195, 25) != ERROR);
            surface.Print(fixture.list);
            REQUIRE(::RestoreDC(surface.dc, saved));
            CHECK(bool(surface.Pixels() == first));
            // Direct per-item rendering is deliberately uncached, unlike the list DIB.
            NMLVCUSTOMDRAW direct{};
            direct.nmcd.hdr.hwndFrom = fixture.list;
            direct.nmcd.hdr.code = NM_CUSTOMDRAW;
            direct.nmcd.dwDrawStage = CDDS_ITEMPREPAINT;
            direct.nmcd.hdc = surface.dc;
            REQUIRE(ListView_GetItemRect(fixture.list, 0, &direct.nmcd.rc, LVIR_BOUNDS));
            REQUIRE(fixture.window.HandleCustomDrawNotification(reinterpret_cast<LPARAM>(&direct)) == CDRF_SKIPDEFAULT);
            CHECK(bool(surface.Pixels() == first));
            wchar_t display[513]{};
            NMLVDISPINFOW info{};
            info.hdr.hwndFrom = fixture.list;
            info.hdr.code = LVN_GETDISPINFO;
            info.item.mask = LVIF_TEXT;
            info.item.pszText = display;
            info.item.cchTextMax = 513;
            REQUIRE(fixture.window.HandleListDataNotification(reinterpret_cast<LPARAM>(&info)));
            CHECK(bool(text == display));
        }
    }
}

TEST_CASE("retyping with the same row ID and title length cannot carry a cut into a new list identity") {
    HiddenWindow fixture;
    MemorySurface surface;
    const auto show = [&](wchar_t glyph) {
        fixture.window.SetSearch(L"missing");
        fixture.loader.text.assign(220, glyph);
        fixture.loader.listIdentity = std::make_shared<const HistoryListIdentity>();
        fixture.window.SetSearch(L"same");
        surface.Print(fixture.list);
        const auto first = surface.Pixels();
        // An uncached native item draw must agree even on the first frame after replacement.
        NMLVCUSTOMDRAW direct{};
        direct.nmcd.hdr.hwndFrom = fixture.list;
        direct.nmcd.hdr.code = NM_CUSTOMDRAW;
        direct.nmcd.dwDrawStage = CDDS_ITEMPREPAINT;
        direct.nmcd.hdc = surface.dc;
        REQUIRE(ListView_GetItemRect(fixture.list, 0, &direct.nmcd.rc, LVIR_BOUNDS));
        REQUIRE(fixture.window.HandleCustomDrawNotification(reinterpret_cast<LPARAM>(&direct)) == CDRF_SKIPDEFAULT);
        CHECK(bool(surface.Pixels() == first));
        return first;
    };
    const auto wide = show(L'W');
    CHECK(bool(show(L'i') != wide));
    CHECK(bool(show(L'W') == wide));
}

TEST_CASE("native UI windows release owned handles and preserve borrowed platform handles") {
    HWND mainHandle = nullptr;
    HWND listHandle = nullptr;
    HWND previewHandle = nullptr;
    {
        MainWindow main;
        REQUIRE(main.Create(::GetModuleHandleW(nullptr)));
        mainHandle = main.Handle();
        listHandle = ::FindWindowExW(mainHandle, nullptr, WC_LISTVIEWW, nullptr);
        REQUIRE(listHandle != nullptr);
        CHECK((::GetWindowLongPtrW(listHandle, GWL_STYLE) & LVS_SHAREIMAGELISTS) != 0);
        PreviewWindow preview;
        REQUIRE(preview.Create(::GetModuleHandleW(nullptr)));
        previewHandle = preview.Handle();
    }
    CHECK_FALSE(::IsWindow(mainHandle));
    CHECK_FALSE(::IsWindow(listHandle));
    CHECK_FALSE(::IsWindow(previewHandle));
    const auto borrowed = ::CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 20, 20,
                                           nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    REQUIRE(borrowed != nullptr);
    {
        MainWindowPlatformHooks hooks;
        hooks.createWindow = [borrowed](HINSTANCE) { return borrowed; };
        MainWindow main({}, hooks);
        REQUIRE(main.Create(::GetModuleHandleW(nullptr)));
    }
    CHECK(::IsWindow(borrowed));
    ::DestroyWindow(borrowed);
}

TEST_CASE("history popup reopen reuses settled rows and repairs stale list state") {
    struct ReopenLoader : PagedLoader {
        using PagedLoader::PagedLoader;
        mutable int firstPageReads = 0;
        HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
            auto page = PagedLoader::LoadHistoryPage(request);
            if (request.offset == 0) {
                // Same IDs and lengths on reload, different glyph widths and ellipsis positions.
                const auto glyph = ++firstPageReads == 1 ? L'W' : L'i';
                for (auto& item : page.items) item.textContent.append(240, glyph);
            }
            return page;
        }
    };
    auto calls = std::make_shared<std::atomic<int>>(0);
    ReopenLoader actions(calls);
    MainWindowContentModel model(actions, ClipboardPageRequest{0, 50});
    int updates = 0;
    MainWindowPlatformHooks hooks;
    hooks.applyVisibilityRequest = [](const MainWindowVisibilityRequest&) { return true; };
    hooks.getForegroundWindow = []() -> HWND { return nullptr; };
    PreviewWindowPlatformHooks previewHooks;
    previewHooks.applyVisibilityRequest = [](const PreviewWindowVisibilityRequest&) { return true; };
    PreviewWindow preview({}, previewHooks);
    MainWindow window({}, hooks);
    window.SetAutoHideOnFocusLoss(false);
    REQUIRE(preview.Create(::GetModuleHandleW(nullptr)));
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    const auto list = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(list != nullptr);
    REQUIRE(::SetWindowSubclass(list, CountNativeListUpdates, 77, reinterpret_cast<DWORD_PTR>(&updates)));
    model.EnableAsync([calls] { return std::make_unique<ReopenLoader>(calls); }, [] {});
    model.SetVisible(false);
    window.AttachContentModel(&model);
    window.AttachPreviewWindow(&preview);
    MemorySurface surface;
    const auto show = [&] {
        REQUIRE(window.RouteCommand(MainWindowCommand::ToggleVisibility));
        const auto deadline = ::GetTickCount64() + 3000;
        do {
            while (model.IsLoading() && ::GetTickCount64() < deadline) {
                model.DrainAsyncResults();
                if (model.IsLoading()) ::Sleep(1);
            }
            surface.Print(list); // A paint can request pages missing from the viewport.
        } while (model.IsLoading() && ::GetTickCount64() < deadline);
        REQUIRE_FALSE(model.IsLoading());
        REQUIRE(bool(model.Search() == window.State().Search()));
        REQUIRE(model.LastError().empty());
        REQUIRE(window.State().IsVisible());
        REQUIRE(preview.IsVisible());
        REQUIRE_FALSE(::IsWindowVisible(window.Handle()));
        REQUIRE_FALSE(::IsWindowVisible(preview.Handle()));
        REQUIRE(model.IsHistoryItemResident(0, 1));
        REQUIRE(ListView_GetItemCount(list) == 500);
    };
    int selection = 0;
    bool stable = false;
    SUBCASE("settled search with the third result selected") {
        window.SetSearch(L"synthetic");
        selection = 2;
        stable = true;
    }
    show();
    if (selection) {
        window.SetSelectedIndex(selection);
        surface.Print(list);
    }
    SUBCASE("settled first row keeps its pixels and restores the preview") { stable = true; }
    SUBCASE("a different visible selection survives reopening") {
        selection = 2;
        stable = true;
        window.SetSelectedIndex(selection);
        surface.Print(list);
    }
    SUBCASE("a wheel scroll left the selected row offscreen") {
        REQUIRE(ListView_EnsureVisible(list, 35, FALSE));
        REQUIRE(ListView_GetTopIndex(list) > 0);
    }
    SUBCASE("the native column width changed") { REQUIRE(ListView_SetColumnWidth(list, 0, 100)); }
    SUBCASE("the native list lost its focused item") {
        ListView_SetItemState(list, 0, 0, LVIS_FOCUSED);
        REQUIRE(ListView_GetNextItem(list, -1, LVNI_FOCUSED) == -1);
    }
    REQUIRE(::GetPixel(surface.dc, 25, 25) != RGB(255, 0, 255));
    const auto before = surface.Pixels();
    const int loads = calls->load(), shows = preview.PlatformState().showRequestCount;
    REQUIRE(window.RouteCommand(MainWindowCommand::ToggleVisibility));
    REQUIRE_FALSE(window.State().IsVisible());
    REQUIRE_FALSE(preview.IsVisible());
    bool reload = false;
    SUBCASE("hidden refresh replaces the same IDs") {
        model.MarkDirty();
        model.MarkDirty();
        reload = true;
    }
    SUBCASE("the first page was trimmed without notification") {
        model.PrimeVisibleRange(250, 257);
        REQUIRE_FALSE(model.IsHistoryItemResident(0, 1));
        reload = true;
    }
    CHECK(calls->load() == loads);
    window.SetAutoFocusSearch(true);
    updates = 0;
    show();
    CHECK(window.State().FocusTarget() == PopupFocusTarget::Search);
    CHECK(window.State().SelectedIndex() == selection);
    CHECK(ListView_GetSelectedCount(list) == 1);
    CHECK(ListView_GetNextItem(list, -1, LVNI_SELECTED) == selection);
    CHECK(ListView_GetNextItem(list, -1, LVNI_FOCUSED) == selection);
    CHECK(ListView_GetTopIndex(list) == 0);
    RECT row{}, client{};
    REQUIRE(ListView_GetItemRect(list, 0, &row, LVIR_BOUNDS));
    REQUIRE(::GetClientRect(list, &client));
    CHECK((row.top >= 0 && row.top <= 4 && row.bottom <= client.bottom));
    CHECK(ListView_GetColumnWidth(list, 0) == client.right - 8);
    CHECK((::GetWindowLongPtrW(list, GWL_STYLE) & WS_HSCROLL) == 0);
    const auto expected = L"Synthetic row " + std::to_wstring(selection) + std::wstring(240, reload ? L'i' : L'W');
    CHECK(bool(preview.Content().Body() == expected));
    const auto edit = ::FindWindowExW(preview.Handle(), nullptr, L"EDIT", nullptr);
    wchar_t text[512]{};
    REQUIRE(edit != nullptr);
    REQUIRE(::GetWindowTextW(edit, text, 512) > 0);
    CHECK(bool(expected == text));
    CHECK(preview.PlatformState().showRequestCount > shows);
    CHECK((updates == 0) == stable);
    if (reload) CHECK(calls->load() > loads);
    else CHECK(calls->load() == loads);
    const bool samePixels = surface.Pixels() == before;
    CHECK(samePixels == !reload);
    model.StopAsync();
    ::RemoveWindowSubclass(list, CountNativeListUpdates, 77);
    window.AttachPreviewWindow(nullptr);
    window.AttachContentModel(nullptr);
}

TEST_CASE("history popup reopen with pending changes never renders or executes an obsolete row") {
    enum class Case { SameId, NewId, Images, Retry, Rehide, Search, Scroll, Visible,
                      Favorites, Context, Back } mode = Case::SameId;
    SUBCASE("same ID and length with a different body") {}
    SUBCASE("another row replaces the selection in a filtered list") { mode = Case::NewId; }
    SUBCASE("the images tab must drop stale actions too") { mode = Case::Images; }
    SUBCASE("failure leaves no stale action until F5 succeeds") { mode = Case::Retry; }
    SUBCASE("rehiding cancels the blocked generation") { mode = Case::Rehide; }
    SUBCASE("a new search supersedes the blocked generation") { mode = Case::Search; }
    SUBCASE("a distant viewport can jump while the old anchor reloads") { mode = Case::Scroll; }
    SUBCASE("an ordinary visible refresh keeps its displayed rows") { mode = Case::Visible; }
    SUBCASE("filtered favorites retain groups and sort while replacing the same ID") { mode = Case::Favorites; }
    SUBCASE("timeline refresh preserves the selected neighbor and the original anchor") { mode = Case::Context; }
    SUBCASE("Back during refresh restores the filtered hit even after another hide") { mode = Case::Back; }
    const bool favorites = mode == Case::Favorites;
    const bool context = mode == Case::Context || mode == Case::Back;

    struct Gate {
        std::mutex mutex;
        std::condition_variable changed;
        std::atomic<int> revision{0};
        int offset = -1;
        bool released = false;
        void Open() {
            { std::lock_guard lock(mutex); released = true; }
            changed.notify_all();
        }
    } gate;
    struct Loader : PagedLoader {
        Gate& gate;
        Case mode;
        Loader(std::shared_ptr<std::atomic<int>> calls, Gate& gate, Case mode)
            : PagedLoader(std::move(calls)), gate(gate), mode(mode) {}
        HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
            const int revision = gate.revision.load();
            if (revision == 1) {
                std::unique_lock lock(gate.mutex);
                gate.offset = request.offset;
                gate.changed.notify_all();
                if (!gate.changed.wait_for(lock, std::chrono::seconds(10), [&] { return gate.released; }))
                    throw std::runtime_error("Timed out waiting for the UI");
                if (mode == Case::Retry) throw std::runtime_error("Synthetic refresh failure");
            }
            auto page = PagedLoader::LoadHistoryPage(request);
            for (auto& item : page.items) {
                if (mode == Case::NewId && revision) item.id += 1000;
                // One hundred new filtered hits move the original ID 3 to a different page.
                if (mode == Case::Back && revision == 2) item.id += item.id <= 100 ? 500 : -100;
                if (mode == Case::Images) {
                    item.kind = ItemKind::Image; // Empty paths keep the fixture independent of image files.
                    item.textContent.clear();
                    item.sourceApp = revision ? L"new" : L"old";
                } else {
                    item.textContent.assign(240, revision == 0 ? L'W' : revision == 1 ? L'i' : L'X');
                }
            }
            return page;
        }
        FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest& request) const override {
            auto rows = LoadHistoryPage(request); // Same gate, IDs and changing bodies.
            FavoritesPageResult page{request, rows.totalCount, {}, {L"Work", L"Other"}};
            for (auto& row : rows.items) {
                FavoriteItem item;
                item.id = std::to_wstring(row.id);
                item.title = L"filtered";
                item.groupName = request.groupFilter;
                item.textContent = std::move(row.textContent);
                page.items.push_back(std::move(item));
            }
            return page;
        }
        std::optional<int> FindHistoryItemIndex(long long id, const ClipboardPageRequest& request,
                                                bool imagesOnly) const override {
            if (id != 3 || imagesOnly) return {};
            if (request.historySortMode == HistorySortMode::LastActivity && request.query.empty()) return 2;
            if (request.historySortMode == HistorySortMode::ListOrder && request.query == L"filtered") return 102;
            return {};
        }
    };
    struct Actions : SyntheticLoader {
        long long pasted = 0;
        std::wstring savedId;
        bool PasteHistoryItem(long long id, bool, long long) override { pasted = id; return true; }
        bool PasteFavoriteItem(const std::wstring& id) override { savedId = id; return true; }
        bool DeleteFavoriteItem(const std::wstring&) override { ++writes; return false; }
    } actions;
    auto calls = std::make_shared<std::atomic<int>>(0);
    MainWindowContentModel model(actions, ClipboardPageRequest{0, 50});
    MainWindowPlatformHooks hooks;
    hooks.applyVisibilityRequest = [](const MainWindowVisibilityRequest&) { return true; };
    hooks.getForegroundWindow = [] { return HWND{}; };
    PreviewWindowPlatformHooks previewHooks;
    previewHooks.applyVisibilityRequest = [](const PreviewWindowVisibilityRequest&) { return true; };
    PreviewWindow preview({}, previewHooks);
    MainWindow window({}, hooks);
    window.SetAutoHideOnFocusLoss(false);
    REQUIRE(preview.Create(::GetModuleHandleW(nullptr)));
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    const auto list = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(list);
    struct Cleanup {
        Gate& gate;
        MainWindowContentModel& model;
        MainWindow& window;
        ~Cleanup() {
            gate.Open(); // Also release on a failed REQUIRE before joining the loader.
            model.StopAsync();
            window.AttachPreviewWindow(nullptr);
            window.AttachContentModel(nullptr);
        }
    } cleanup{gate, model, window};
    model.EnableAsync([&] { return std::make_unique<Loader>(calls, gate, mode); }, [] {});
    model.SetVisible(false);
    window.AttachContentModel(&model);
    window.AttachPreviewWindow(&preview);
    if (mode == Case::Images) window.SwitchTab(PopupTab::Images);
    if (favorites) {
        window.SwitchTab(PopupTab::Favorites);
        model.SetFavoriteGroupFilter(L"Work");
        model.SetFavoriteSortMode(FavoriteSortMode::RecentlyUsed);
    }
    if (mode == Case::NewId || favorites || context) window.SetSearch(L"filtered");
    MemorySurface surface;
    const auto settle = [&] {
        const auto deadline = ::GetTickCount64() + 3000;
        do {
            while (model.IsLoading() && ::GetTickCount64() < deadline) {
                model.DrainAsyncResults();
                if (model.IsLoading()) ::Sleep(1);
            }
            surface.Print(list);
        } while (model.IsLoading() && ::GetTickCount64() < deadline);
        REQUIRE_FALSE(model.IsLoading());
    };
    int selected = mode == Case::Scroll ? 120 : 2;
    window.ShowPopup();
    settle();
    window.SetSelectedIndex(selected);
    settle();
    if (favorites) REQUIRE(bool(window.GetSelectedItemMetadata().value().favoriteId == L"3"));
    else REQUIRE(window.GetSelectedItemMetadata().value().historyId == selected + 1);
    if (context) {
        REQUIRE(window.ShowSelectedHistoryContext(HistorySortMode::LastActivity));
        settle();
        REQUIRE(window.GetSelectedItemMetadata().value().contextAnchor);
        selected = 3; // Move away from the original search hit at index 2.
        window.SetSelectedIndex(selected);
        settle();
    }
    REQUIRE(preview.IsVisible() == (mode != Case::Images));
    const int shows = preview.PlatformState().showRequestCount;
    const int anchor = ListView_GetTopIndex(list) / 50 * 50;
    if (mode == Case::Scroll) REQUIRE(anchor > 0);
    if (mode != Case::Visible) window.HidePopup();
    gate.revision = 1;
    model.MarkDirty();
    if (mode != Case::Visible) {
        REQUIRE_FALSE(model.IsLoading());
        window.ShowPopup();
    }
    {
        std::unique_lock lock(gate.mutex);
        REQUIRE(gate.changed.wait_for(lock, std::chrono::seconds(3), [&] { return gate.offset >= 0; }));
        CHECK(gate.offset == anchor);
    }

    const auto checkFavoriteFilter = [&] {
        CHECK(model.Search() == L"filtered");
        CHECK(model.FavoriteGroupFilter() == L"Work");
        CHECK(model.FavoriteSortModeSelection() == FavoriteSortMode::RecentlyUsed);
        CHECK((model.AvailableFavoriteGroups() == std::vector<std::wstring>{L"Work", L"Other"}));
    };
    const auto checkUnavailable = [&] {
        CHECK_FALSE(preview.IsVisible());
        CHECK(preview.PlatformState().showRequestCount == shows);
        CHECK_FALSE(window.GetSelectedItemMetadata());
        CHECK_FALSE(model.ActivePageItemAt(selected));
        CHECK(model.HistoryPage().items.empty());
        if (favorites) {
            CHECK(model.FavoritesPage().items.empty());
            checkFavoriteFilter();
        }
        CHECK_FALSE(::IsWindowVisible(window.Handle()));
        CHECK_FALSE(::IsWindowVisible(preview.Handle()));
        CHECK_FALSE(window.RouteKeyDown(VK_RETURN, false, 10));
        window.ExecutePendingPaste(); // The action spy never touches the system clipboard.
        REQUIRE((actions.pasted == 0 && actions.savedId.empty()));
        REQUIRE(window.State().IsVisible());
        if (favorites) CHECK_FALSE(window.DeleteSelectedFavorite());
        CHECK_FALSE(window.DeleteSelectedHistoryItem());
        CHECK_FALSE(window.ToggleFavoriteOnSelectedHistoryItem(11));
        CHECK(actions.writes == 0);
    };
    REQUIRE(model.IsLoading());
    CHECK(model.RowCount() == 500);
    CHECK(ListView_GetItemCount(list) == 500);
    CHECK(window.State().SelectedIndex() == selected);
    if (mode == Case::Visible) {
        CHECK(bool(window.GetSelectedItemMetadata().value().textContent == std::wstring(240, L'W')));
        CHECK(preview.IsVisible());
    } else {
        surface.Print(list);
        RECT row{};
        REQUIRE(ListView_GetItemRect(list, selected, &row, LVIR_BOUNDS));
        CHECK(::GetPixel(surface.dc, 25, row.top + 15) == RGB(240, 244, 249));
        checkUnavailable();
    }
    if (mode == Case::Back) {
        REQUIRE(window.ReturnFromHistoryContext());
        REQUIRE(model.IsRestoringHistorySelection());
        selected = 102;
    }
    if (mode == Case::Rehide || mode == Case::Back) {
        window.HidePopup();
        REQUIRE_FALSE(model.IsLoading());
        gate.revision = 2;
        window.ShowPopup();
        if (mode == Case::Back) CHECK(model.IsRestoringHistorySelection());
        checkUnavailable();
    } else if (mode == Case::Search) {
        gate.revision = 2;
        window.SetSearch(L"replacement");
        selected = 0;
        checkUnavailable();
    } else if (mode == Case::Scroll) {
        selected = 330;
        window.SetSelectedIndex(selected);
        surface.Print(list);
        checkUnavailable();
    }
    gate.Open();
    settle();
    if (mode == Case::Retry) {
        REQUIRE_FALSE(model.LastError().empty());
        checkUnavailable();
        gate.revision = 2;
        REQUIRE(window.RouteKeyDown(VK_F5));
        settle();
    }
    REQUIRE(model.LastError().empty());
    REQUIRE(window.State().SelectedIndex() == selected);
    const auto current = window.GetSelectedItemMetadata();
    REQUIRE(current);
    const auto id = mode == Case::Back ? 3 : selected + (mode == Case::NewId ? 1001 : 1);
    if (favorites) {
        checkFavoriteFilter();
        CHECK(bool(current->favoriteId == L"3"));
        CHECK(current->groupName == L"Work");
        CHECK(model.FavoritesPage().request.favoriteSortMode == FavoriteSortMode::RecentlyUsed);
    } else CHECK(current->historyId == id);
    if (mode == Case::Context) {
        CHECK(model.InHistoryContext());
        CHECK(model.Request().historySortMode == HistorySortMode::LastActivity);
        CHECK_FALSE(current->contextAnchor);
        CHECK(model.ActivePageItemAt(2).value().contextAnchor);
    } else if (mode == Case::Back) {
        CHECK_FALSE(model.InHistoryContext());
        CHECK_FALSE(model.IsRestoringHistorySelection());
        CHECK(model.Request().historySortMode == HistorySortMode::ListOrder);
        CHECK(window.State().Search() == L"filtered");
    }
    if (mode == Case::NewId) CHECK(model.Search() == L"filtered");
    if (mode == Case::Search) CHECK(model.Search() == L"replacement");
    if (mode == Case::Images) {
        CHECK(current->kind == ItemKind::Image);
        CHECK(current->sourceApp == L"new");
    } else {
        REQUIRE(preview.IsVisible());
        const std::wstring expected(240, gate.revision.load() == 1 ? L'i' : L'X');
        CHECK(bool(preview.Content().Body() == expected));
        if (mode != Case::Visible) CHECK(preview.PlatformState().showRequestCount == shows + 1);
    }
    window.SetDataActionsEnabled(false);
    CHECK_FALSE(window.RouteKeyDown(VK_RETURN, false, 12));
    CHECK((actions.pasted == 0 && actions.savedId.empty()));
    window.SetDataActionsEnabled(true);
    REQUIRE(window.RouteKeyDown(VK_RETURN, false, 13));
    window.ExecutePendingPaste();
    if (favorites) CHECK(actions.savedId == L"3");
    else CHECK(actions.pasted == id);
}

TEST_CASE("async history prefetch repaints only when the extra page affects the native viewport") {
    enum class Scenario { Below, Visible, ChangedCount, Error } scenario = Scenario::Below;
    SUBCASE("extra page below the client area") {}
    SUBCASE("user scrolled before the extra page was applied") { scenario = Scenario::Visible; }
    SUBCASE("offscreen result changes the total") { scenario = Scenario::ChangedCount; }
    SUBCASE("offscreen result failed") { scenario = Scenario::Error; }
    struct TwoPages : PagedLoader {
        Scenario scenario;
        TwoPages(std::shared_ptr<std::atomic<int>> calls, Scenario s) : PagedLoader(std::move(calls)), scenario(s) {}
        HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
            auto page = PagedLoader::LoadHistoryPage(request);
            page.totalCount = 100;
            if (request.offset && scenario == Scenario::Error) throw std::runtime_error("page unavailable");
            if (request.offset && scenario == Scenario::ChangedCount) {
                page.totalCount = 99;
                page.items.pop_back();
            }
            return page;
        }
    };
    auto calls = std::make_shared<std::atomic<int>>(0);
    std::promise<void> initial, extra;
    int notifications = 0, repaints = 0;
    MainWindowPlatformHooks hooks;
    hooks.repaintListControl = [&](HWND) { ++repaints; };
    TwoPages actions(calls, scenario);
    MainWindowContentModel model(actions);
    MainWindow window({}, hooks);
    window.SetImagePreviewEnabled(false);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    const auto list = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(list != nullptr);
    model.EnableAsync([&] { return std::make_unique<TwoPages>(calls, scenario); }, [&] {
        if (++notifications == 1) initial.set_value();
        else if (notifications == 2) extra.set_value();
    });
    window.AttachContentModel(&model);
    const auto timeout = std::chrono::seconds(2);
    REQUIRE(initial.get_future().wait_for(timeout) == std::future_status::ready);
    repaints = 0;
    model.DrainAsyncResults();
    REQUIRE(model.RowCount() == 100);
    CHECK(repaints > 0);
    REQUIRE(extra.get_future().wait_for(timeout) == std::future_status::ready);
    if (scenario == Scenario::Visible) REQUIRE(ListView_EnsureVisible(list, 50, FALSE));
    RECT row{}, client{}, intersection{};
    REQUIRE(ListView_GetItemRect(list, 50, &row, LVIR_BOUNDS));
    REQUIRE(::GetClientRect(list, &client));
    REQUIRE(bool(::IntersectRect(&intersection, &row, &client)) == (scenario == Scenario::Visible));
    repaints = 0;
    model.DrainAsyncResults();
    CHECK((repaints > 0) == (scenario != Scenario::Below));
    CHECK(model.RowCount() == (scenario == Scenario::ChangedCount ? 99 : 100));
    CHECK(ListView_GetItemCount(list) == model.RowCount());
    CHECK(model.LastError().empty() == (scenario != Scenario::Error));
    CHECK(model.ActivePageItemAt(50).has_value() == (scenario != Scenario::Error));
    CHECK_FALSE(model.IsLoading());
    CHECK(calls->load() == 2);
    model.StopAsync();
    window.AttachContentModel(nullptr);
}

TEST_CASE("async history prefetch preserves visible pixels and discards reloaded or evicted rows") {
    struct ThreePages : PagedLoader {
        using PagedLoader::PagedLoader;
        HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
            auto page = PagedLoader::LoadHistoryPage(request);
            page.totalCount = 150;
            for (auto& item : page.items)
                item.textContent = std::to_wstring(calls->load()) + L" " + std::wstring(200, L'界');
            return page;
        }
    };
    auto calls = std::make_shared<std::atomic<int>>(0);
    std::promise<void> arrivals[6];
    int notified = 0;
    ThreePages actions(calls);
    MainWindowContentModel model(actions, ClipboardPageRequest{0, 50});
    MainWindow window;
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    const auto list = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(list != nullptr);
    model.EnableAsync([calls] { return std::make_unique<ThreePages>(calls); }, [&] {
        if (notified < 6) arrivals[notified++].set_value();
    });
    const auto deliver = [&](int batch) {
        REQUIRE(arrivals[batch - 1].get_future().wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        model.DrainAsyncResults();
    };
    const auto label = [&](int index) {
        wchar_t text[256]{};
        NMLVDISPINFOW info{};
        info.hdr.hwndFrom = list;
        info.hdr.code = LVN_GETDISPINFO;
        info.item.iItem = index;
        info.item.mask = LVIF_TEXT;
        info.item.pszText = text;
        info.item.cchTextMax = 256;
        REQUIRE(window.HandleListDataNotification(reinterpret_cast<LPARAM>(&info)));
        return std::wstring(text);
    };
    window.AttachContentModel(&model);
    deliver(1);
    MemorySurface surface;
    surface.Print(list);
    const auto pixels = surface.Pixels();
    deliver(2);
    surface.Print(list);
    CHECK(bool(pixels == surface.Pixels()));
    CHECK(model.IsHistoryItemResident(0, 1));
    CHECK_FALSE(model.IsHistoryItemResident(0, 2));
    CHECK(label(0).find(L"1 ") == 0);

    // Trim page 2 without a notification, then reload it offscreen with the same IDs.
    model.PrimeVisibleRange(50, 57);
    deliver(3);
    CHECK(label(100).find(L"3 ") == 0);
    model.PrimeVisibleRange(0, 7);
    CHECK_FALSE(model.IsHistoryItemResident(100, 101));
    CHECK_FALSE(model.IsLoading());
    model.PrimeVisibleRange(50, 57);
    deliver(4);
    CHECK(label(100).find(L"4 ") == 0);

    // Move the cache window ahead of the native viewport. The previous first row
    // must not remain available to the list while its page is no longer resident.
    model.PrimeVisibleRange(0, 7);
    model.PrimeVisibleRange(100, 107);
    deliver(5);
    CHECK_FALSE(model.IsHistoryItemResident(0, 1));
    CHECK(label(0).empty());
    CHECK_FALSE(model.IsLoading());
    model.PrimeVisibleRange(0, 7);
    deliver(6);
    CHECK(label(0).find(L"6 ") == 0);
    CHECK(calls->load() == 6);
    model.StopAsync();
    window.AttachContentModel(nullptr);
}

TEST_CASE("async list settles across page boundaries without resetting native count or repaint-query loops") {
    auto calls = std::make_shared<std::atomic<int>>(0);
    PagedLoader actions(calls);
    MainWindowContentModel model(actions);
    MainWindow window;
    window.SetImagePreviewEnabled(false);
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    const auto list = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
    REQUIRE(list != nullptr);
    int nativeCountUpdates = 0;
    REQUIRE(::SetWindowSubclass(list, CountNativeListUpdates, 77, reinterpret_cast<DWORD_PTR>(&nativeCountUpdates)));
    model.EnableAsync([calls] { return std::make_unique<PagedLoader>(calls); },
        [hwnd = window.Handle()] { ::PostMessageW(hwnd, MainWindow::kContentReadyMessage, 0, 0); });
    window.AttachContentModel(&model);
    const auto initialDeadline = ::GetTickCount64() + 3000;
    while (model.RowCount() == 0 && ::GetTickCount64() < initialDeadline) PumpUntil(::GetTickCount64() + 2);
    REQUIRE(model.RowCount() == 500);
    RECT first{};
    REQUIRE(ListView_GetItemRect(list, 0, &first, LVIR_BOUNDS));
    const auto rowHeight = first.bottom - first.top;
    REQUIRE(ListView_EnsureVisible(list, 47, FALSE));
    ListView_Scroll(list, 0, (47 - ListView_GetTopIndex(list)) * rowHeight);
    REQUIRE(ListView_GetTopIndex(list) == 47);
    const auto countUpdatesBeforePages = nativeCountUpdates;
    MemorySurface surface;
    const auto deadline = ::GetTickCount64() + 3000;
    int stableRounds = 0;
    int lastCalls = calls->load();
    while (stableRounds < 10 && ::GetTickCount64() < deadline) {
        surface.Print(list);
        PumpUntil(::GetTickCount64() + 2);
        if (!model.IsLoading() && lastCalls == calls->load()) ++stableRounds;
        else stableRounds = 0;
        lastCalls = calls->load();
    }
    CHECK(stableRounds == 10);
    CHECK_FALSE(model.IsLoading());
    CHECK(nativeCountUpdates == countUpdatesBeforePages);
    CHECK(ListView_GetTopIndex(list) == 47);
    CHECK(calls->load() <= 8);
    surface.Print(list);
    for (int index = 47; index < 54; ++index) {
        RECT row{};
        REQUIRE(ListView_GetItemRect(list, index, &row, LVIR_BOUNDS));
        CHECK(::GetPixel(surface.dc, 25, row.top + 25) != RGB(240, 244, 249));
    }
    // A native cache hint including an off-screen selection must not move the
    // viewport anchor or trigger requests for unrelated pages.
    const auto settledCalls = calls->load();
    NMLVCACHEHINT hint{};
    hint.hdr.hwndFrom = list;
    hint.hdr.code = LVN_ODCACHEHINT;
    hint.iFrom = 400; hint.iTo = 450;
    REQUIRE(window.HandleListDataNotification(reinterpret_cast<LPARAM>(&hint)));
    for (int round = 0; round < 10; ++round) {
        surface.Print(list);
        PumpUntil(::GetTickCount64() + 2);
    }
    CHECK(calls->load() == settledCalls);
    CHECK(ListView_GetTopIndex(list) == 47);
    model.StopAsync();
    window.AttachContentModel(nullptr);
    ::RemoveWindowSubclass(list, CountNativeListUpdates, 77);
}

TEST_CASE("an isolated search edit reaches the model without a timer tick") {
    HiddenWindow fixture;
    const auto edit = ::FindWindowExW(fixture.window.Handle(), nullptr, L"EDIT", nullptr);
    REQUIRE(edit);
    ::SetWindowTextW(edit, L"isolated");
    fixture.window.RouteControlNotification(edit, EN_CHANGE);
    CHECK(fixture.model.Search().empty());
    MSG message{};
    while (::PeekMessageW(&message, fixture.window.Handle(), WM_APP, 0xbfff, PM_REMOVE))
        ::DispatchMessageW(&message);
    CHECK(fixture.model.Search() == L"isolated");
}

TEST_CASE("typing connect echoes immediately and coalesces intermediate prefixes") {
    ULONGLONG tick = 1000;
    HiddenWindow fixture(WithSearchClock(tick));
    const auto hwnd = fixture.window.Handle();
    fixture.window.SetAutoHideOnFocusLoss(false);
    fixture.window.ShowPopup();
    const auto edit = ::FindWindowExW(fixture.window.Handle(), nullptr, L"EDIT", nullptr);
    REQUIRE(edit);
    fixture.loader.queries.clear();
    SUBCASE("starting in the list") {
        ::SetFocus(fixture.list);
        REQUIRE(fixture.window.RouteCharacterInput(L'c'));
        REQUIRE(::GetFocus() == edit);
    }
    SUBCASE("starting in the search edit") {
        ::SetFocus(edit);
        ::SendMessageW(edit, WM_CHAR, L'c', 0);
        fixture.window.RouteControlNotification(edit, EN_CHANGE);
    }
    const std::wstring word = L"connect";
    for (size_t i = 0; i < word.size(); ++i) {
        if (i != 0) {
            ::SendMessageW(edit, WM_CHAR, word[i], 0);
            fixture.window.RouteControlNotification(edit, EN_CHANGE);
        }
        wchar_t visible[16]{};
        ::GetWindowTextW(edit, visible, 16);
        const std::wstring typed(visible);
        INFO("character " << i + 1 << ", visible=" << std::string(typed.begin(), typed.end()));
        REQUIRE(typed == word.substr(0, i + 1));
        PumpWindowMessages(hwnd);
        CHECK(fixture.loader.queries.empty());
        const bool last = i + 1 == word.size();
        tick += last ? 180 : 35;
        // Even a queued timer waking between keys must respect the latest deadline.
        QueueSearchTimer(hwnd);
        PumpWindowMessages(hwnd);
        if (!last) CHECK(fixture.loader.queries.empty());
    }
    CHECK(fixture.model.Search() == word);
    CHECK(fixture.loader.queries.size() == 1);
    CHECK(fixture.loader.queries == std::vector<std::wstring>{word});
}

TEST_CASE("uninterrupted typing coalesces across fast ordinary and slower cadences") {
    ULONGLONG tick = 1000;
    UINT gap = 0;
    SUBCASE("fast burst") { gap = 16; }
    SUBCASE("ordinary burst") { gap = 35; }
    SUBCASE("slower burst") { gap = 70; }
    auto hooks = WithSearchClock(tick);
    UINT armed = 0;
    hooks.onSearchScheduled = [&](const std::wstring&, UINT delay) { armed = delay; };
    HiddenWindow fixture(std::move(hooks));
    const auto edit = ::FindWindowExW(fixture.window.Handle(), nullptr, L"EDIT", nullptr);
    REQUIRE(edit);
    fixture.loader.queries.clear();
    const std::wstring word = L"keyboard";
    for (size_t n = 1; n <= word.size(); ++n) {
        if (n > 1) {
            tick += gap;
            fixture.window.DispatchScheduledSearch(true);
            REQUIRE(fixture.loader.queries.empty());
        }
        ::SetWindowTextW(edit, word.substr(0, n).c_str());
        fixture.window.RouteControlNotification(edit, EN_CHANGE);
        if (n <= 2) CHECK(armed == 120);
    }
    REQUIRE(armed > gap);
    tick += armed - 1;
    fixture.window.DispatchScheduledSearch(true);
    REQUIRE(fixture.loader.queries.empty());
    ++tick;
    fixture.window.DispatchScheduledSearch(true);
    CHECK(fixture.loader.queries == std::vector<std::wstring>{word});
}

TEST_CASE("duplicate search wakes respect replacement, cancellation and the latest deadline") {
    ULONGLONG tick = 2000;
    UINT wait = 0;
    int applied = 0;
    auto hooks = WithSearchClock(tick);
    hooks.onSearchScheduled = [&](const std::wstring&, UINT ms) { wait = ms; };
    hooks.onSearchApplying = [&](const std::wstring&) { ++applied; };
    HiddenWindow fixture(std::move(hooks));
    const auto hwnd = fixture.window.Handle();
    const auto edit = ::FindWindowExW(hwnd, nullptr, L"EDIT", nullptr);
    REQUIRE(edit);
    fixture.loader.queries.clear();
    const auto type = [&](const wchar_t* value) {
        ::SetWindowTextW(edit, value);
        fixture.window.RouteControlNotification(edit, EN_CHANGE);
    };
    type(L"a");
    tick += 35;
    type(L"abc");
    REQUIRE(wait == 52);
    QueueSearchTimer(hwnd);
    tick += 35;
    type(L"abcd");
    tick += wait - 1;
    QueueSearchTimer(hwnd);
    PumpWindowMessages(hwnd);
    CHECK(applied == 0);
    CHECK(fixture.loader.queries.empty());

    SUBCASE("two wakes can commit only once") {
        ++tick;
        QueueSearchTimer(hwnd);
        QueueSearchTimer(hwnd);
        PumpWindowMessages(hwnd);
        CHECK(applied == 1);
        CHECK(fixture.loader.queries == std::vector<std::wstring>{L"abcd"});
    }
    SUBCASE("restoring the original text disarms both wakes") {
        type(L"");
        tick += 200;
        QueueSearchTimer(hwnd);
        PumpWindowMessages(hwnd);
        CHECK(applied == 0);
        CHECK(fixture.loader.queries.empty());
    }
    SUBCASE("a new broad prefix still waits for its entire quiet period") {
        type(L"x");
        REQUIRE(wait == 120);
        tick += 119;
        QueueSearchTimer(hwnd);
        PumpWindowMessages(hwnd);
        CHECK(applied == 0);
        ++tick;
        QueueSearchTimer(hwnd);
        PumpWindowMessages(hwnd);
        CHECK(applied == 1);
        CHECK(fixture.loader.queries == std::vector<std::wstring>{L"x"});
    }
}

TEST_CASE("destroying a window with a pending search cannot publish to the next window") {
    int applied = 0;
    for (int round = 0; round < 4; ++round) {
        MainWindowPlatformHooks hooks;
        hooks.onSearchApplying = [&](const std::wstring&) { ++applied; };
        HiddenWindow fixture(std::move(hooks));
        const auto hwnd = fixture.window.Handle();
        const auto edit = ::FindWindowExW(hwnd, nullptr, L"EDIT", nullptr);
        REQUIRE(edit);
        for (auto text : {L"x", L"xy", L"xyz", L"xyzz"}) {
            ::SetWindowTextW(edit, text);
            fixture.window.RouteControlNotification(edit, EN_CHANGE);
        }
        QueueSearchTimer(hwnd);
    }
    HiddenWindow next;
    next.loader.queries.clear();
    PumpWindowMessages(next.window.Handle());
    CHECK(applied == 0);
    CHECK(next.model.Search().empty());
    CHECK(next.loader.queries.empty());
}

TEST_CASE("a queued isolated search serves appended input without rearming a debounce") {
    ULONGLONG tick = 1000;
    UINT armed = 0;
    auto hooks = WithSearchClock(tick);
    hooks.onSearchScheduled = [&](const std::wstring&, UINT delay) { armed = delay; };
    HiddenWindow fixture(std::move(hooks));
    const auto hwnd = fixture.window.Handle();
    const auto edit = ::FindWindowExW(hwnd, nullptr, L"EDIT", nullptr);
    REQUIRE(edit);
    fixture.loader.queries.clear();
    const auto type = [&](const wchar_t* text, UINT gap = 0) {
        tick += gap;
        ::SetWindowTextW(edit, text);
        fixture.window.RouteControlNotification(edit, EN_CHANGE);
    };
    type(L"c"); type(L"co", 35); type(L"con", 35);
    type(L"conn", 150); // Isolated edit after a stalled pump. Its next-turn wake is still queued.
    REQUIRE(armed == 0);
    SUBCASE("queued suffix is visible next turn with exactly one posted wake and one query") {
        type(L"conne"); type(L"connec"); type(L"connect");
        CHECK(armed == 0);
        fixture.window.DispatchScheduledSearch(true); // A stale timer may not publish anything.
        REQUIRE(fixture.loader.queries.empty());
        MSG message{};
        int posts = 0;
        while (::PeekMessageW(&message, hwnd, WM_APP, 0xbfff, PM_REMOVE)) {
            ++posts;
            ::DispatchMessageW(&message);
        }
        CHECK(posts == 1);
        CHECK(fixture.loader.queries == std::vector<std::wstring>{L"connect"});
    }
    SUBCASE("unrelated replacement does not take the queued fast path") {
        type(L"other");
        CHECK(armed == 50);
        PumpWindowMessages(hwnd);
        CHECK(fixture.loader.queries.empty());
        tick += armed;
        fixture.window.DispatchScheduledSearch(true);
        CHECK(fixture.loader.queries == std::vector<std::wstring>{L"other"});
    }
}

TEST_CASE("queued debounce timers distinguish a stalled pump from paused typing") {
    ULONGLONG tick = 1000;
    HiddenWindow fixture(WithSearchClock(tick));
    const auto hwnd = fixture.window.Handle();
    const auto edit = ::FindWindowExW(hwnd, nullptr, L"EDIT", nullptr);
    REQUIRE(edit);
    fixture.loader.queries.clear();
    const auto type = [&](const wchar_t* text) {
        ::SetWindowTextW(edit, text);
        fixture.window.RouteControlNotification(edit, EN_CHANGE);
    };
    type(L"c");
    tick += 120;
    QueueSearchTimer(hwnd);
    tick += 180; // The wakeup is queued, but the UI has not dispatched it yet.
    SUBCASE("a newer edit reaches the control before the stale timer is delivered") {
        type(L"co");
        tick += 119;
        PumpWindowMessages(hwnd);
        REQUIRE(fixture.loader.queries.empty());
        ++tick;
        QueueSearchTimer(hwnd);
        PumpWindowMessages(hwnd);
        CHECK(fixture.loader.queries == std::vector<std::wstring>{L"co"});
    }
    SUBCASE("slow typing submits paused prefixes and posts the next isolated edit") {
        PumpWindowMessages(hwnd);
        REQUIRE(fixture.loader.queries == std::vector<std::wstring>{L"c"});
        type(L"co");
        tick += 180;
        QueueSearchTimer(hwnd);
        PumpWindowMessages(hwnd);
        REQUIRE((fixture.loader.queries == std::vector<std::wstring>{L"c", L"co"}));
        type(L"con");
        PumpWindowMessages(hwnd); // No timer needed after a genuine pause.
        CHECK((fixture.loader.queries == std::vector<std::wstring>{L"c", L"co", L"con"}));
    }
}

TEST_CASE("pending short search does not paste or delete the previous selection") {
    HiddenWindow fixture;
    const auto edit = ::FindWindowExW(fixture.window.Handle(), nullptr, L"EDIT", nullptr);
    REQUIRE(edit);
    ::SetWindowTextW(edit, L"c");
    fixture.window.RouteControlNotification(edit, EN_CHANGE);
    CHECK_FALSE(fixture.window.DeleteSelectedHistoryItem());
    CHECK_FALSE(fixture.window.ExecuteSelectedItem(false, 1));
    CHECK(fixture.window.RouteKeyDown(VK_RETURN, false, 1));
    CHECK(fixture.model.Search() == L"c");
    CHECK(fixture.loader.writes == 0);
}

TEST_CASE("search typing is debounced and returning to the original query cancels pending work") {
    HiddenWindow fixture;
    const auto edit = ::FindWindowExW(fixture.window.Handle(), nullptr, L"EDIT", nullptr);
    REQUIRE(edit != nullptr);
    fixture.loader.queries.clear();
    for (const auto* query : {L"n", L"ne", L"needle"}) {
        ::SetWindowTextW(edit, query);
        fixture.window.RouteControlNotification(edit, EN_CHANGE);
    }
    CHECK(fixture.model.Search().empty());
    CHECK(fixture.loader.queries.empty());
    PumpUntil(::GetTickCount64() + 180);
    CHECK(fixture.model.Search() == L"needle");
    REQUIRE(!fixture.loader.queries.empty());
    for (const auto& query : fixture.loader.queries) CHECK(query == L"needle");
    fixture.loader.queries.clear();
    ::SetWindowTextW(edit, L"other");
    fixture.window.RouteControlNotification(edit, EN_CHANGE);
    ::SetWindowTextW(edit, L"needle");
    fixture.window.RouteControlNotification(edit, EN_CHANGE);
    fixture.window.ApplyPendingSearch();
    CHECK(fixture.loader.queries.empty());
    CHECK(fixture.model.Search() == L"needle");
}

TEST_CASE("stale posted search and timer cannot dispatch a superseded edit") {
    HiddenWindow fixture;
    const auto edit = ::FindWindowExW(fixture.window.Handle(), nullptr, L"EDIT", nullptr);
    REQUIRE(edit);
    fixture.window.SetSearch(L"original");
    fixture.loader.queries.clear();
    const auto type = [&](const wchar_t* text) {
        ::SetWindowTextW(edit, text);
        fixture.window.RouteControlNotification(edit, EN_CHANGE);
    };
    type(L"isolated"); // Posts an immediate dispatch.
    type(L"x");        // Replaces the post with a short-prefix timer.
    fixture.window.DispatchScheduledSearch(false);
    CHECK(fixture.model.Search() == L"original");
    type(L"");         // Clear should not wait for the old timer.
    fixture.window.DispatchScheduledSearch(true);
    CHECK(fixture.loader.queries.empty());
    fixture.window.DispatchScheduledSearch(false);
    CHECK(fixture.model.Search().empty());
    CHECK(fixture.loader.queries == std::vector<std::wstring>{L""});
}

TEST_CASE("search updates retain list columns and bound displayed text without truncating the model") {
    HiddenWindow fixture;
    fixture.loader.text.assign(100000, L'x');
    fixture.window.SetSearch(L"long");
    wchar_t title[] = L"column identity";
    LVCOLUMNW column{}; column.mask = LVCF_TEXT; column.pszText = title;
    REQUIRE(ListView_SetColumn(fixture.list, 0, &column));
    fixture.window.SetSearch(L"other");
    wchar_t storedTitle[64]{};
    column.pszText = storedTitle; column.cchTextMax = 64;
    REQUIRE(ListView_GetColumn(fixture.list, 0, &column));
    CHECK(std::wstring(storedTitle) == L"column identity");
    wchar_t display[1024]{};
    NMLVDISPINFOW info{};
    info.hdr.hwndFrom = fixture.list; info.hdr.code = LVN_GETDISPINFO;
    info.item.mask = LVIF_TEXT; info.item.iItem = 0;
    info.item.pszText = display; info.item.cchTextMax = 1024;
    REQUIRE(fixture.window.HandleListDataNotification(reinterpret_cast<LPARAM>(&info)));
    CHECK(std::wstring(display).size() <= 512);
    REQUIRE(fixture.model.ActivePageItemAt(0));
    CHECK(fixture.model.ActivePageItemAt(0)->textContent.size() == 100000);
}

TEST_CASE("data maintenance disables row mutations and database contention stays inside action handlers") {
    HiddenWindow fixture;
    fixture.window.SetDataActionsEnabled(false);
    CHECK_FALSE(fixture.window.DeleteSelectedHistoryItem());
    CHECK_FALSE(fixture.window.ExecuteSelectedItem(false, 1));
    CHECK_FALSE(fixture.window.ToggleFavoriteOnSelectedHistoryItem(1).has_value());
    CHECK(fixture.loader.writes == 0);
    fixture.window.SetSearch(L"still searchable");
    CHECK(fixture.model.Search() == L"still searchable");
    fixture.window.SetDataActionsEnabled(true);
    fixture.loader.failWrites = true;
    CHECK_FALSE(fixture.window.DeleteSelectedHistoryItem());
    CHECK_FALSE(fixture.window.ExecuteSelectedItem(false, 1));
    CHECK_FALSE(fixture.window.ToggleFavoriteOnSelectedHistoryItem(1).has_value());
    CHECK(fixture.loader.writes == 3);
    CHECK(fixture.window.ActivityText() == UiText(L"Clipboard data is busy. Please try again.", L"剪贴板数据正在处理中，请稍后重试。"));
}

TEST_CASE("image cache returns immediately deduplicates pending work and enforces its byte budget") {
    DecodeGate gate;
    AsyncImageCache cache(32, [&gate](const ImageDecodeRequest& request) { return gate.Decode(request); });
    ImageDecodeRequest first{L"first"};
    CHECK(cache.Request(first, nullptr, 0) == nullptr);
    for (int index = 0; index < 100; ++index) CHECK(cache.Request(first, nullptr, 0) == nullptr);
    gate.Release();
    cache.WaitForIdle();
    REQUIRE(cache.Request(first, nullptr, 0));
    CHECK(gate.calls == 1);
    cache.Request({L"second"}, nullptr, 0); cache.WaitForIdle();
    cache.Request({L"third"}, nullptr, 0); cache.WaitForIdle();
    CHECK(cache.ResidentBytes() <= 32);
    CHECK(cache.Request(first, nullptr, 0) == nullptr);
    cache.WaitForIdle();
}

TEST_CASE("image cache suppresses repeated failures and cancels completion posts before window destruction") {
    std::atomic<int> failures{0};
    AsyncImageCache failed(32, [&failures](const ImageDecodeRequest&) -> std::shared_ptr<DecodedImage> { ++failures; return {}; });
    failed.Request({L"missing"}, nullptr, 0); failed.WaitForIdle();
    for (int index = 0; index < 100; ++index) failed.Request({L"missing"}, nullptr, 0);
    failed.WaitForIdle();
    CHECK(failures == 1);

    DecodeGate gate;
    AsyncImageCache cache(32, [&gate](const ImageDecodeRequest& request) { return gate.Decode(request); });
    const auto window = ::CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr,
                                           ::GetModuleHandleW(nullptr), nullptr);
    REQUIRE(window != nullptr);
    const auto client = AsyncImageCache::NewClientId();
    cache.Request({L"cancelled"}, window, client);
    cache.Cancel(client);
    gate.Release(); cache.WaitForIdle();
    MSG message{};
    CHECK(::PeekMessageW(&message, window, kAsyncImageReadyMessage, kAsyncImageReadyMessage, PM_REMOVE) == FALSE);
    ::DestroyWindow(window);
}

TEST_CASE("image decoding falls back asynchronously and retains only scaled pixels without an open file") {
    const auto path = std::filesystem::temp_directory_path() /
        (L"winclipboardx-cache-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
         std::to_wstring(AsyncImageCache::NewClientId()) + L".bmp");
    BITMAPFILEHEADER fileHeader{};
    fileHeader.bfType = 0x4d42;
    fileHeader.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    fileHeader.bfSize = fileHeader.bfOffBits + 16;
    BITMAPINFOHEADER bitmapHeader{};
    bitmapHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmapHeader.biWidth = 2; bitmapHeader.biHeight = 2;
    bitmapHeader.biPlanes = 1; bitmapHeader.biBitCount = 32;
    bitmapHeader.biCompression = BI_RGB;
    const std::uint32_t pixels[4]{0x00ff0000, 0x00ff0000, 0x00ff0000, 0x00ff0000};
    {
        std::ofstream stream(path, std::ios::binary);
        stream.write(reinterpret_cast<const char*>(&fileHeader), sizeof(fileHeader));
        stream.write(reinterpret_cast<const char*>(&bitmapHeader), sizeof(bitmapHeader));
        stream.write(reinterpret_cast<const char*>(pixels), sizeof(pixels));
    }
    AsyncImageCache cache;
    const ImageDecodeRequest request{path.wstring() + L".missing", path.wstring(), L"", 1, 1};
    CHECK(cache.Request(request, nullptr, 0) == nullptr);
    cache.WaitForIdle();
    const auto decoded = cache.Request(request, nullptr, 0);
    REQUIRE(decoded != nullptr);
    CHECK(decoded->sourceWidth == 2);
    CHECK(decoded->sourceHeight == 2);
    CHECK(decoded->width == 1);
    CHECK(decoded->height == 1);
    CHECK(decoded->pixels.size() == 1);
    CHECK((decoded->pixels.front() & 0x00ffffff) == 0x00ff0000);
    std::error_code error;
    CHECK(std::filesystem::remove(path, error));
    CHECK_FALSE(error);
    CHECK(cache.Request(request, nullptr, 0) == decoded);
}

TEST_CASE("prefix count priming runs on the worker without publishing a page") {
    struct CountingLoader : SyntheticLoader {
        std::promise<ClipboardPageRequest>& first;
        std::promise<ClipboardPageRequest>& second;
        CountingLoader(std::promise<ClipboardPageRequest>& a, std::promise<ClipboardPageRequest>& b) : first(a), second(b) {}
        HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& r) const override {
            (r.query == L"conn" ? first : second).set_value(r);
            return {r, 40, {}};
        }
    };
    std::promise<ClipboardPageRequest> first, second;
    auto a = first.get_future(), b = second.get_future();
    std::atomic<int> notifications{0};
    SyntheticLoader actions;
    MainWindowContentModel model(actions);
    model.EnableAsync([&] { return std::make_unique<CountingLoader>(first, second); }, [&] { ++notifications; });
    model.PrimeSearchCount(L"conn");
    REQUIRE(a.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto hint = a.get();
    CHECK(hint.limit == 0);
    CHECK(hint.primeHistoryRows == ClipboardPageRequest{}.limit);
    model.PrimeSearchCount(L"next");
    REQUIRE(b.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(b.get().limit == 0);
    model.DrainAsyncResults();
    CHECK(notifications == 0);
    CHECK(model.RowCount() == 0);
    CHECK(model.Search().empty());
}

TEST_CASE("prefix count priming can finish only the same count or a matching first hit for the next search") {
    struct Gate {
        std::promise<void> entered, release, published;
        std::promise<bool> cancelled;
        std::wstring hit = L"Connection here, connector later";
    } gate;
    struct GatedLoader : SyntheticLoader {
        Gate& gate;
        std::function<bool()> cancelled;
        explicit GatedLoader(Gate& gate) : gate(gate) {}
        void SetCancellationCheck(std::function<bool()> check) override { cancelled = std::move(check); }
        HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& r) const override {
            if (r.limit) return SyntheticLoader::LoadHistoryPage(r);
            if (!gate.hit.empty() && r.primeHandoff) {
                r.primeHandoff->CountReady();
                r.primeHandoff->NoteHit(gate.hit);
            }
            gate.entered.set_value();
            if (gate.release.get_future().wait_for(std::chrono::seconds(3)) == std::future_status::ready)
                gate.cancelled.set_value(cancelled());
            return {r, 99, {}}; // A hint must never publish this count, even after a handoff.
        }
    };
    std::wstring next = L"ConNECT";
    enum class FollowUp { None, Replace, Refresh, SwitchTab, Hide } followUp = FollowUp::None;
    bool keep = false;
    SUBCASE("matching extension") { keep = true; }
    SUBCASE("unchanged word") { next = L"conn"; keep = true; }
    SUBCASE("still counting a shorter prefix") { gate.hit.clear(); }
    SUBCASE("still counting the identical word") { gate.hit.clear(); next = L"conn"; keep = true; }
    SUBCASE("still counting an unrelated word of the same length") { gate.hit.clear(); next = L"test"; }
    SUBCASE("identical count then another dispatch") { gate.hit.clear(); next = L"conn"; followUp = FollowUp::Replace; }
    SUBCASE("identical count then refresh") { gate.hit.clear(); next = L"conn"; followUp = FollowUp::Refresh; }
    SUBCASE("identical count then hide") { gate.hit.clear(); next = L"conn"; followUp = FollowUp::Hide; }
    SUBCASE("shorter prefix") { next = L"con"; }
    SUBCASE("different word") { next = L"test"; }
    SUBCASE("same prefix but a later hit") { next = L"connector"; }
    SUBCASE("not a single word") { next = L"connection here"; }
    SUBCASE("last eligible word length") { gate.hit = next = L"conn" + std::wstring(60, L'2'); keep = true; }
    SUBCASE("over the literal limit") { gate.hit = next = L"conn" + std::wstring(61, L'2'); }
    SUBCASE("a second matching dispatch") { followUp = FollowUp::Replace; }
    SUBCASE("ordinary refresh") { followUp = FollowUp::Refresh; }
    SUBCASE("switch tab") { followUp = FollowUp::SwitchTab; }
    SUBCASE("hide") { followUp = FollowUp::Hide; }

    SyntheticLoader actions;
    std::atomic<int> publications{0};
    MainWindowContentModel model(actions);
    model.EnableAsync([&] { return std::make_unique<GatedLoader>(gate); }, [&] {
        if (++publications == 1) gate.published.set_value();
    });
    const auto timeout = std::chrono::seconds(2);
    model.PrimeSearchCount(L"conn");
    REQUIRE(gate.entered.get_future().wait_for(timeout) == std::future_status::ready);
    model.SetSearch(next);
    model.ClearTextPreview(); // Preview-only cancellation must not revoke a handoff.
    if (followUp == FollowUp::Replace) model.SetSearch(next = L"connection");
    if (followUp == FollowUp::Refresh) model.Refresh();
    if (followUp == FollowUp::SwitchTab) model.SwitchTab(PopupTab::Favorites);
    const bool hide = followUp == FollowUp::Hide;
    if (hide) model.SetVisible(false);
    CHECK(publications == 0);
    gate.release.set_value();
    auto cancelled = gate.cancelled.get_future();
    REQUIRE(cancelled.wait_for(timeout) == std::future_status::ready);
    CHECK(cancelled.get() == !keep);
    if (!hide) REQUIRE(gate.published.get_future().wait_for(timeout) == std::future_status::ready);
    model.DrainAsyncResults();
    CHECK_FALSE(model.IsLoading());
    CHECK(publications == (hide ? 0 : 1));
    const bool visibleHistory = !hide && followUp != FollowUp::SwitchTab;
    CHECK(model.RowCount() == (visibleHistory ? 1 : 0));
    if (visibleHistory) CHECK(model.HistoryPage().request.query == next);
}
