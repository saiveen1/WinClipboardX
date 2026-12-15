#include <doctest/doctest.h>

#include "ui/MainWindow.h"

#include <algorithm>
#include <memory>
#include <string>

namespace {
using namespace winclipboardx;

class GeometryLoader final : public ClipboardPageLoader {
public:
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
        HistoryPageResult page;
        page.request = request;
        if (!request.query.empty() && request.query != L"short") return page;
        page.totalCount = request.query.empty() ? 17000 : 2;
        for (int index = request.offset; index < std::min(page.totalCount, request.offset + request.limit); ++index) {
            HistoryItem item;
            item.id = index + 1;
            item.textContent = L"Complete first row title " + std::to_wstring(index);
            page.items.push_back(std::move(item));
        }
        return page;
    }
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override {
        return LoadHistoryPage(request);
    }
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest& request) const override {
        FavoritesPageResult page;
        page.request = request;
        if (!request.query.empty()) return page;
        page.totalCount = 400;
        for (int index = request.offset; index < std::min(page.totalCount, request.offset + request.limit); ++index) {
            FavoriteItem item;
            item.id = L"synthetic-favorite-" + std::to_wstring(index);
            item.title = L"Complete favorite title " + std::to_wstring(index);
            item.note = L"Second line must remain inside the card";
            item.textContent = L"synthetic text";
            page.items.push_back(std::move(item));
        }
        return page;
    }
    bool PasteHistoryItem(long long, bool, long long) override { return false; }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override { return {}; }
};

struct GeometryWindow {
    GeometryLoader commands;
    MainWindowContentModel model{commands, ClipboardPageRequest{0, 50}};
    MainWindow window;
    HWND list = nullptr;
    HWND search = nullptr;
    HDC dc = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ oldBitmap = nullptr;

    GeometryWindow() {
        INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES};
        ::InitCommonControlsEx(&controls);
        window.SetImagePreviewEnabled(false);
        window.SetAutoHideOnFocusLoss(false);
        REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
        list = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
        search = ::FindWindowExW(window.Handle(), nullptr, L"EDIT", nullptr);
        REQUIRE(list != nullptr);
        REQUIRE(search != nullptr);
        dc = ::CreateCompatibleDC(nullptr);
        const auto screen = ::GetDC(nullptr);
        bitmap = ::CreateCompatibleBitmap(screen, 900, 900);
        ::ReleaseDC(nullptr, screen);
        REQUIRE(dc != nullptr);
        REQUIRE(bitmap != nullptr);
        oldBitmap = ::SelectObject(dc, bitmap);
        model.EnableAsync([] { return std::make_unique<GeometryLoader>(); },
            [hwnd = window.Handle()] { ::PostMessageW(hwnd, MainWindow::kContentReadyMessage, 0, 0); });
        window.AttachContentModel(&model);
    }

    ~GeometryWindow() {
        model.StopAsync();
        window.AttachContentModel(nullptr);
        ::DestroyWindow(window.Handle());
        ::SelectObject(dc, oldBitmap);
        ::DeleteObject(bitmap);
        ::DeleteDC(dc);
    }

    void Pump(const DWORD milliseconds = 100) {
        const auto deadline = ::GetTickCount64() + milliseconds;
        int processed = 0;
        do {
            MSG message{};
            if (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                if (message.message != WM_QUIT) {
                    ::TranslateMessage(&message);
                    ::DispatchMessageW(&message);
                }
                ++processed;
            } else ::Sleep(1);
        } while (::GetTickCount64() < deadline && processed < 10000);
        CHECK(processed < 10000);
    }

    void CheckControlsSeparated() {
        RECT searchBounds{}, listBounds{}, overlap{};
        REQUIRE(::GetWindowRect(search, &searchBounds));
        REQUIRE(::GetWindowRect(list, &listBounds));
        INFO("search bottom=" << searchBounds.bottom << " list top=" << listBounds.top);
        CHECK(searchBounds.bottom < listBounds.top);
        CHECK_FALSE(::IntersectRect(&overlap, &searchBounds, &listBounds));
    }

    void CheckFittedControls() {
        RECT parent{}, searchBounds{}, listBounds{};
        REQUIRE(::GetClientRect(window.Handle(), &parent));
        REQUIRE(::GetWindowRect(search, &searchBounds));
        REQUIRE(::GetWindowRect(list, &listBounds));
        ::MapWindowPoints(nullptr, window.Handle(), reinterpret_cast<POINT*>(&searchBounds), 2);
        ::MapWindowPoints(nullptr, window.Handle(), reinterpret_cast<POINT*>(&listBounds), 2);
        INFO("parent=" << parent.right << "x" << parent.bottom << " search right=" << searchBounds.right
             << " list=" << listBounds.left << "," << listBounds.top << "," << listBounds.right << "," << listBounds.bottom);
        CHECK(listBounds.top - searchBounds.bottom >= 12);
        CHECK(searchBounds.left == 24);
        CHECK(listBounds.left == 14);
        CHECK(parent.right - searchBounds.right == 24);
        CHECK(parent.right - listBounds.right == 14);
        CHECK(parent.bottom - listBounds.bottom == 14);
        CHECK((::GetWindowLongPtrW(list, GWL_STYLE) & WS_HSCROLL) == 0);
    }

    void CheckPreservedViewport(const int expectedTop) {
        Pump();
        const int actualTop = ListView_GetTopIndex(list);
        RECT row{};
        REQUIRE(ListView_GetItemRect(list, actualTop, &row, LVIR_BOUNDS));
        INFO("expected viewport=" << expectedTop << " actual=" << actualTop << " top offset=" << row.top);
        CHECK(actualTop == expectedTop);
        CHECK(row.top >= 0);
        CHECK(row.top <= 4);
    }

    void CheckCompleteFirstRow(const char* phase) {
        // Painting requests the newly visible async page after a scroll jump.
        ::SendMessageW(list, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT | PRF_ERASEBKGND);
        Pump();
        REQUIRE(model.RowCount() > 0);
        RECT row{}, second{}, client{};
        REQUIRE(::GetClientRect(list, &client));
        REQUIRE(ListView_GetItemRect(list, 0, &row, LVIR_BOUNDS));
        REQUIRE(ListView_GetItemRect(list, 1, &second, LVIR_BOUNDS));
        SCROLLINFO scroll{sizeof(scroll), SIF_POS | SIF_RANGE};
        ::GetScrollInfo(list, SB_VERT, &scroll);
        INFO("phase=" << std::string(phase) << " first row=" << row.top << "," << row.bottom
             << " second top=" << second.top << " topIndex=" << ListView_GetTopIndex(list)
             << " scrollbar=" << scroll.nPos << "/" << scroll.nMin);
        CHECK(ListView_GetTopIndex(list) == 0);
        CHECK(row.top >= client.top);
        CHECK(row.top <= client.top + 4);
        CHECK(row.bottom <= client.bottom);
        CHECK(second.top >= row.bottom);
        CheckControlsSeparated();

        const auto marker = ::CreateSolidBrush(RGB(255, 0, 255));
        ::FillRect(dc, &client, marker);
        ::DeleteObject(marker);
        ::SendMessageW(list, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT | PRF_ERASEBKGND);
        // Verify both the top margin and the lower edge, rather than sampling
        // only the middle of a row which may be partially outside the viewport.
        CHECK(::GetPixel(dc, 24, client.top + 1) == RGB(240, 244, 249));
        const auto cardInterior = ::GetPixel(dc, client.right - 30, row.top + 10);
        CHECK(cardInterior != RGB(240, 244, 249));
        CHECK(cardInterior != RGB(255, 0, 255));
        CHECK(::GetPixel(dc, 24, row.bottom - 1) == RGB(240, 244, 249));
    }
};
}  // namespace

TEST_CASE("async first list row is fully inside the viewport before any selection resync") {
    GeometryWindow fixture;
    fixture.CheckCompleteFirstRow("initial async history");
    fixture.CheckFittedControls();
    CHECK_FALSE(::IsWindowVisible(fixture.window.Handle()));
}

TEST_CASE("native single selection preserves focus and skips an already aligned scroll origin") {
    struct Calls {
        int clearAll = 0;
        int forceTop = 0;
        static LRESULT CALLBACK Observe(HWND list, UINT message, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR data) {
            auto& calls = *reinterpret_cast<Calls*>(data);
            if (message == LVM_SETITEMSTATE && w == static_cast<WPARAM>(-1)) ++calls.clearAll;
            if (message == WM_VSCROLL && LOWORD(w) == SB_TOP) ++calls.forceTop;
            return ::DefSubclassProc(list, message, w, l);
        }
    } calls;
    GeometryWindow fixture;
    fixture.Pump();
    const auto list = fixture.list;
    REQUIRE((::GetWindowLongPtrW(list, GWL_STYLE) & LVS_SINGLESEL) != 0);
    REQUIRE(::SetWindowSubclass(list, Calls::Observe, 1, reinterpret_cast<DWORD_PTR>(&calls)));
    const auto select = [&](int index, bool preserve = false) {
        fixture.window.SetSelectedIndex(index, preserve);
        CHECK(fixture.window.State().SelectedIndex() == index);
        CHECK(ListView_GetSelectedCount(list) == 1);
        CHECK(ListView_GetNextItem(list, -1, LVNI_SELECTED) == index);
        CHECK(ListView_GetNextItem(list, -1, LVNI_FOCUSED) == index);
    };
    select(1);
    select(0);
    select(2);
    CHECK(calls.clearAll == 0);
    CHECK(calls.forceTop == 0);
    CHECK(ListView_GetTopIndex(list) == 0);
    select(120);
    const int scrolled = ListView_GetTopIndex(list);
    REQUIRE(scrolled > 0);
    select(0, true);
    CHECK(ListView_GetTopIndex(list) == scrolled);
    select(1);
    select(0);
    fixture.CheckCompleteFirstRow("selection returned to origin");
    const int beforeHome = calls.forceTop;
    ::SendMessageW(list, WM_KEYDOWN, VK_HOME, 0);
    CHECK(calls.forceTop > beforeHome);
    CHECK(::RemoveWindowSubclass(list, Calls::Observe, 1));
}

TEST_CASE("empty search then clear restores complete first row and separated search bounds") {
    GeometryWindow fixture;
    fixture.Pump();
    REQUIRE(ListView_EnsureVisible(fixture.list, 150, FALSE));
    fixture.window.SetSearch(L"missing synthetic content");
    fixture.Pump();
    REQUIRE(fixture.model.RowCount() == 0);
    fixture.CheckControlsSeparated();
    fixture.window.SetSearch(L"");
    fixture.CheckCompleteFirstRow("search cleared");
}

TEST_CASE("empty virtual results keep the last column width until populated or resized") {
    GeometryWindow fixture;
    fixture.Pump();
    const auto width = [&] { return ListView_GetColumnWidth(fixture.list, 0); };
    const auto fitted = [&] {
        RECT client{};
        REQUIRE(::GetClientRect(fixture.list, &client));
        return static_cast<int>(client.right - client.left) - 8;
    };
    const auto populated = width();
    REQUIRE(populated > 0);
    REQUIRE(populated == fitted());
    fixture.window.SetSearch(L"missing");
    fixture.Pump();
    REQUIRE(fixture.model.RowCount() == 0);
    CHECK(ListView_GetItemCount(fixture.list) == 0);
    CHECK(width() == populated);
    CHECK(width() <= fitted());
    fixture.CheckFittedControls();
    fixture.window.SetSearch(L"short");
    fixture.CheckCompleteFirstRow("two results after empty");
    REQUIRE(fixture.model.RowCount() == 2);
    CHECK(width() == fitted());
    fixture.window.SetSearch(L"missing");
    fixture.Pump();
    REQUIRE(::SetWindowPos(fixture.window.Handle(), nullptr, 0, 0, 360, 540,
        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
    fixture.Pump();
    CHECK(width() == fitted());
    fixture.CheckFittedControls();
    fixture.window.SetSearch(L"");
    fixture.CheckCompleteFirstRow("full results after empty resize");
    CHECK(width() == fitted());
    fixture.CheckFittedControls();
}

TEST_CASE("favorite compact and detailed metrics keep the first card completely visible") {
    GeometryWindow fixture;
    fixture.window.SwitchTab(PopupTab::Favorites);
    fixture.window.SetListPresentation(false, true);
    fixture.CheckCompleteFirstRow("favorite detailed");
    fixture.window.SetListPresentation(true, false);
    fixture.CheckCompleteFirstRow("favorite compact");
    fixture.window.SetListPresentation(false, true);
    fixture.CheckCompleteFirstRow("favorite detailed restored");
}

TEST_CASE("changing row height after scrolling leaves complete top row across tab changes") {
    GeometryWindow fixture;
    fixture.window.SwitchTab(PopupTab::Favorites);
    fixture.window.SetListPresentation(false, true);
    fixture.Pump();
    REQUIRE(ListView_EnsureVisible(fixture.list, 33, FALSE));
    REQUIRE(ListView_GetTopIndex(fixture.list) > 0);
    const int beforeDetails = ListView_GetTopIndex(fixture.list);
    fixture.window.SetListPresentation(false, false);
    fixture.CheckPreservedViewport(beforeDetails);
    ::SendMessageW(fixture.list, WM_VSCROLL, SB_TOP, 0);
    fixture.CheckCompleteFirstRow("scrolled detailed to no details");

    REQUIRE(ListView_EnsureVisible(fixture.list, 33, FALSE));
    const int beforeCompact = ListView_GetTopIndex(fixture.list);
    fixture.window.SetListPresentation(true, true);
    fixture.CheckPreservedViewport(beforeCompact);
    ::SendMessageW(fixture.list, WM_VSCROLL, SB_TOP, 0);
    fixture.CheckCompleteFirstRow("scrolled no details to compact");

    fixture.window.SwitchTab(PopupTab::History);
    fixture.CheckCompleteFirstRow("history after favorites metric changes");
    fixture.window.SetSearch(L"missing after metric changes");
    fixture.Pump();
    REQUIRE(fixture.model.RowCount() == 0);
    fixture.window.SetSearch(L"");
    fixture.CheckCompleteFirstRow("clear search after metric changes");
}

TEST_CASE("native list and search controls follow popup size without a horizontal scrollbar") {
    GeometryWindow fixture;
    fixture.Pump();
    for (const auto size : {SIZE{420, 640}, SIZE{520, 720}, SIZE{360, 540}}) {
        REQUIRE(::SetWindowPos(fixture.window.Handle(), nullptr, 0, 0, size.cx, size.cy,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
        fixture.Pump();
        fixture.CheckFittedControls();
        fixture.CheckCompleteFirstRow("parent resized");
    }
}

TEST_CASE("wheel scrollbar and keyboard returns to top leave no partially clipped first row") {
    GeometryWindow fixture;
    fixture.Pump();
    REQUIRE(ListView_EnsureVisible(fixture.list, 200, FALSE));
    ::SendMessageW(fixture.list, WM_VSCROLL, SB_TOP, 0);
    ::SendMessageW(fixture.list, WM_VSCROLL, SB_ENDSCROLL, 0);
    fixture.CheckCompleteFirstRow("scrollbar top");
    REQUIRE(ListView_EnsureVisible(fixture.list, 10, FALSE));
    for (int index = 0; index < 12; ++index)
        ::SendMessageW(fixture.list, WM_MOUSEWHEEL, MAKEWPARAM(0, WHEEL_DELTA), 0);
    fixture.CheckCompleteFirstRow("wheel back to top");
    REQUIRE(ListView_EnsureVisible(fixture.list, 200, FALSE));
    ::SendMessageW(fixture.list, WM_KEYDOWN, VK_HOME, 0);
    fixture.CheckCompleteFirstRow("keyboard home");
}
