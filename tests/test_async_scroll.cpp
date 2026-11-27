#include <doctest/doctest.h>

#include "ui/MainWindow.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {
using namespace winclipboardx;
constexpr int kSyntheticRowCount = 17000;
constexpr UINT kResponsivePing = WM_APP + 0x6A1;

struct ScrollQueryLog {
    std::atomic<int> calls{0};
    std::mutex mutex;
    std::vector<int> offsets;
};

class ScrollLoader final : public ClipboardPageLoader {
public:
    explicit ScrollLoader(std::shared_ptr<ScrollQueryLog> log) : log_(std::move(log)) {}
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
        ++log_->calls;
        {
            std::lock_guard<std::mutex> lock(log_->mutex);
            log_->offsets.push_back(request.offset);
        }
        // A small delay makes completion/paint ordering deterministic without
        // requiring a real database or depending on the machine's disk cache.
        ::Sleep(1);
        HistoryPageResult page;
        page.request = request;
        if (!request.query.empty()) return page;
        page.totalCount = kSyntheticRowCount;
        for (int index = request.offset;
             index < std::min(kSyntheticRowCount, request.offset + request.limit); ++index) {
            HistoryItem item;
            item.id = index + 1;
            item.textContent = L"Synthetic scroll row " + std::to_wstring(index);
            page.items.push_back(std::move(item));
        }
        return page;
    }
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override {
        return LoadHistoryPage(request);
    }
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest&) const override { return {}; }
    bool PasteHistoryItem(long long, bool, long long) override { return false; }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override { return {}; }
private:
    std::shared_ptr<ScrollQueryLog> log_;
};

struct ScrollCounters {
    int queries = 0;
    int repaintRequests = 0;
    int paints = 0;
    int dispatchedMessages = 0;
};

// The HWND and owner-data ListView are native, but remain hidden. WM_PRINTCLIENT
// paints each requested frame into memory; no window is shown or activated.
// Both the message count and elapsed-time budgets are checked on EVERY pump
// iteration, so a self-sustaining notification/paint loop cannot hang this test.
struct HiddenAsyncScrollWindow {
    std::shared_ptr<ScrollQueryLog> log = std::make_shared<ScrollQueryLog>();
    ScrollLoader commands{log};
    MainWindowContentModel model{commands, ClipboardPageRequest{0, 50}};
    int repaintRequests = 0;
    int paintedRequest = 0;
    int paints = 0;
    int dispatchedMessages = 0;
    int responsivePings = 0;
    MainWindow window{{}, MakeHooks()};
    HWND list = nullptr;
    HDC memoryDc = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ previousBitmap = nullptr;

    MainWindowPlatformHooks MakeHooks() {
        MainWindowPlatformHooks hooks;
        hooks.repaintListControl = [this](HWND) { ++repaintRequests; };
        return hooks;
    }

    static LRESULT CALLBACK ObserveMessages(HWND hwnd, UINT message, WPARAM wParam,
        LPARAM lParam, UINT_PTR, DWORD_PTR data) {
        auto* fixture = reinterpret_cast<HiddenAsyncScrollWindow*>(data);
        if (message == kResponsivePing) {
            ++fixture->responsivePings;
            return 0;
        }
        return ::DefSubclassProc(hwnd, message, wParam, lParam);
    }

    HiddenAsyncScrollWindow() {
        INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES};
        ::InitCommonControlsEx(&controls);
        window.SetImagePreviewEnabled(false);
        window.SetAutoHideOnFocusLoss(false);
        REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
        REQUIRE(::SetWindowSubclass(window.Handle(), ObserveMessages, 0x6A1,
            reinterpret_cast<DWORD_PTR>(this)));
        list = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
        REQUIRE(list != nullptr);
        memoryDc = ::CreateCompatibleDC(nullptr);
        const auto screen = ::GetDC(nullptr);
        bitmap = ::CreateCompatibleBitmap(screen, 800, 800);
        ::ReleaseDC(nullptr, screen);
        REQUIRE(memoryDc != nullptr);
        REQUIRE(bitmap != nullptr);
        previousBitmap = ::SelectObject(memoryDc, bitmap);
        model.EnableAsync([queries = log] { return std::make_unique<ScrollLoader>(queries); },
            [hwnd = window.Handle()] { ::PostMessageW(hwnd, MainWindow::kContentReadyMessage, 0, 0); });
        window.AttachContentModel(&model);
        ++repaintRequests;
    }

    ~HiddenAsyncScrollWindow() {
        model.StopAsync();
        window.AttachContentModel(nullptr);
        ::RemoveWindowSubclass(window.Handle(), ObserveMessages, 0x6A1);
        ::DestroyWindow(window.Handle());
        ::SelectObject(memoryDc, previousBitmap);
        ::DeleteObject(bitmap);
        ::DeleteDC(memoryDc);
    }

    ScrollCounters Counters() const {
        return {log->calls.load(), repaintRequests, paints, dispatchedMessages};
    }

    void PumpFor(const DWORD durationMs) {
        const auto deadline = ::GetTickCount64() + durationMs;
        constexpr int messageBudget = 10000;
        int handled = 0;
        do {
            MSG message{};
            if (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                if (message.message != WM_QUIT) {
                    ::TranslateMessage(&message);
                    ::DispatchMessageW(&message);
                }
                ++handled;
                ++dispatchedMessages;
            }
            if (paintedRequest != repaintRequests) {
                paintedRequest = repaintRequests;
                ++paints;
                ::SendMessageW(list, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(memoryDc),
                    PRF_CLIENT | PRF_ERASEBKGND);
            }
            if (!::GetQueueStatus(QS_ALLINPUT)) ::Sleep(1);
        } while (::GetTickCount64() < deadline && handled < messageBudget);
        INFO("messages dispatched during bounded pump: " << handled);
        CHECK(handled < messageBudget);
    }

    void ScrollTopTo(const int index) {
        REQUIRE(ListView_GetItemCount(list) == kSyntheticRowCount);
        REQUIRE(ListView_EnsureVisible(list, index, FALSE));
        RECT row{};
        REQUIRE(ListView_GetItemRect(list, index, &row, LVIR_BOUNDS));
        const int height = row.bottom - row.top;
        REQUIRE(height > 0);
        const int top = ListView_GetTopIndex(list);
        ListView_Scroll(list, 0, (index - top) * height);
        ::SendMessageW(list, WM_VSCROLL, SB_ENDSCROLL, 0);
        ++repaintRequests;
        CHECK(ListView_GetTopIndex(list) == index);
    }

    void CheckSettled(const char* phase) {
        PumpFor(300);
        const auto before = Counters();
        const auto previousPings = responsivePings;
        REQUIRE(::PostMessageW(window.Handle(), kResponsivePing, 0, 0));
        PumpFor(300);
        const auto after = Counters();
        INFO("phase=" << std::string(phase) << " top=" << ListView_GetTopIndex(list)
             << " queries=" << before.queries << "->" << after.queries
             << " repaint_requests=" << before.repaintRequests << "->" << after.repaintRequests
             << " painted_frames=" << before.paints << "->" << after.paints);
        CHECK(after.queries == before.queries);
        CHECK(after.repaintRequests == before.repaintRequests);
        CHECK(after.paints == before.paints);
        CHECK(responsivePings == previousPings + 1);
        CHECK_FALSE(model.IsLoading());
    }
};
}  // namespace

TEST_CASE("native async list stops requesting pages after scrolling across fifty-row boundaries") {
    HiddenAsyncScrollWindow fixture;
    fixture.PumpFor(200);
    REQUIRE(fixture.model.RowCount() == kSyntheticRowCount);
    CHECK_FALSE(::IsWindowVisible(fixture.window.Handle()));
    fixture.ScrollTopTo(47);
    fixture.CheckSettled("boundary 47");
    fixture.ScrollTopTo(547);
    fixture.CheckSettled("distant boundary 547");
    fixture.ScrollTopTo(16047);
    fixture.CheckSettled("far boundary 16047");
    std::vector<int> queriedOffsets;
    {
        std::lock_guard<std::mutex> lock(fixture.log->mutex);
        queriedOffsets = fixture.log->offsets;
    }
    for (const int expected : {0, 50, 500, 550, 16000, 16050}) {
        CHECK(std::find(queriedOffsets.begin(), queriedOffsets.end(), expected) != queriedOffsets.end());
    }
}

TEST_CASE("native async list remains responsive after empty search clear and rapid scrollbar movement") {
    HiddenAsyncScrollWindow fixture;
    fixture.PumpFor(200);
    fixture.window.SetSearch(L"synthetic missing query");
    fixture.PumpFor(200);
    REQUIRE(fixture.model.RowCount() == 0);
    REQUIRE(ListView_GetItemCount(fixture.list) == 0);
    fixture.window.SetSearch(L"");
    fixture.PumpFor(200);
    REQUIRE(fixture.model.RowCount() == kSyntheticRowCount);
    for (const int top : {47, 1047, 547, 12047, 1547, 16047, 47, 547}) {
        fixture.ScrollTopTo(top);
        fixture.PumpFor(10);
    }
    fixture.CheckSettled("cleared search and stopped dragging at 547");
}
