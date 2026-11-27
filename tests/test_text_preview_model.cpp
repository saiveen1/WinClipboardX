#include <doctest/doctest.h>
#include "ui/MainWindowContentModel.h"
#include "ui/MainWindow.h"
#include "ui/PreviewWindow.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <vector>

using namespace winclipboardx;
namespace {
struct PreviewState {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool release = false;
    int notifications = 0;
    std::atomic<int> historyCalls{0};
    std::atomic<int> favoriteCalls{0};
    std::atomic<bool> failHistory{false};
};

class PreviewLoader : public ClipboardPageLoader {
public:
    explicit PreviewLoader(std::shared_ptr<PreviewState> state) : state_(std::move(state)) {}
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override { return {request, 0, {}}; }
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override { return {request, 0, {}}; }
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest& request) const override { return {request, 0, {}, {}}; }
    std::optional<HistoryItem> GetHistoryItemById(long long id) const override {
        ++state_->historyCalls;
        if (state_->failHistory) throw std::runtime_error("Synthetic text lookup failure");
        if (id == 1) {
            std::unique_lock<std::mutex> lock(state_->mutex);
            state_->entered = true;
            state_->changed.notify_all();
            state_->changed.wait_for(lock, std::chrono::seconds(3), [&] { return state_->release; });
        }
        HistoryItem item;
        item.id = id;
        item.textContent = id == 1 ? L"stale" : id == 2 ? L"full history body" : L"replacement body";
        return item;
    }
    std::optional<FavoriteItem> GetFavoriteItemById(const std::wstring& id) const override {
        ++state_->favoriteCalls;
        FavoriteItem item;
        item.id = id;
        item.textContent = L"full favorite body";
        return item;
    }
    bool PasteHistoryItem(long long, bool, long long) override { return false; }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override { return {}; }
private:
    std::shared_ptr<PreviewState> state_;
};

bool WaitNotifications(const std::shared_ptr<PreviewState>& state, int count) {
    std::unique_lock<std::mutex> lock(state->mutex);
    return state->changed.wait_for(lock, std::chrono::seconds(3), [&] { return state->notifications >= count; });
}

// Isolated P11 coordination; no database or real clipboard data is involved.
struct P11Gate {
    bool entered = false;
    bool released = false;
    bool timedOut = false;
    bool hasCheck = false;
    bool before = false;
    bool sampled = false;
    bool after = false;
};

struct P11State : PreviewState {
    P11Gate first, second, neighbor, count;
    std::atomic<int> firstCalls{0}, secondCalls{0};
    std::atomic<int> firstSuccesses{0}, secondSuccesses{0};
    std::atomic<int> pageCalls{0}, countCalls{0}, countSuccesses{0};

    template<class Predicate> bool Wait(Predicate ready) {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(3), ready);
    }
    void Release(P11Gate& gate) {
        { std::lock_guard<std::mutex> lock(mutex); gate.released = true; }
        changed.notify_all();
    }
    void ReleaseAll() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            first.released = second.released = neighbor.released = count.released = true;
        }
        changed.notify_all();
    }
    P11Gate Snapshot(const P11Gate& gate) {
        std::lock_guard<std::mutex> lock(mutex);
        return gate;
    }
    int Notifications() {
        std::lock_guard<std::mutex> lock(mutex);
        return notifications;
    }
    void Notify() {
        { std::lock_guard<std::mutex> lock(mutex); ++notifications; }
        changed.notify_all();
    }
};

class P11CooperativeLoader final : public PreviewLoader {
public:
    explicit P11CooperativeLoader(std::shared_ptr<P11State> state)
        : PreviewLoader(state), state_(std::move(state)) {}
    void SetCancellationCheck(std::function<bool()> check) override { canceled_ = std::move(check); }
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
        if (request.limit == 0) {
            ++state_->countCalls;
            CheckGate(state_->count);
            ++state_->countSuccesses;
            return {request, 2, {}};
        }
        ++state_->pageCalls;
        if (request.offset == 1) CheckGate(state_->neighbor);
        else Check();
        HistoryPageResult result{request, 2, {}};
        HistoryItem item;
        item.id = request.offset + 1;
        item.textContent = std::wstring(512, request.offset == 0 ? L'a' : L'b');
        result.items.push_back(std::move(item));
        if (request.offset != 1) Check();
        return result;
    }
    std::shared_ptr<const std::wstring> LoadSharedHistoryPreviewText(long long id) const override {
        if (id != 1 && id != 2) throw std::runtime_error("Unexpected isolated preview id");
        ++state_->historyCalls;
        const bool first = id == 1;
        const int calls = first ? ++state_->firstCalls : ++state_->secondCalls;
        if (calls == 1) CheckGate(first ? state_->first : state_->second);
        else Check();
        auto text = std::make_shared<const std::wstring>(900, first ? L'a' : L'b');
        if (first) ++state_->firstSuccesses;
        else ++state_->secondSuccesses;
        return text;
    }
private:
    void Check() const {
        if (canceled_ && canceled_()) throw std::runtime_error("Isolated cooperative cancellation");
    }
    void CheckGate(P11Gate& gate) const {
        // Never hold the test mutex while invoking the model's cancellation check.
        const bool hasCheck = static_cast<bool>(canceled_);
        const bool before = hasCheck && canceled_();
        {
            std::unique_lock<std::mutex> lock(state_->mutex);
            gate.hasCheck = hasCheck;
            gate.before = before;
            gate.entered = true;
            state_->changed.notify_all();
            if (before) throw std::runtime_error("Isolated cancellation before gate");
            if (!state_->changed.wait_for(lock, std::chrono::seconds(5), [&] { return gate.released; })) {
                gate.timedOut = true;
                state_->changed.notify_all();
                throw std::runtime_error("Isolated gate timed out");
            }
        }
        const bool after = hasCheck && canceled_();
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            gate.after = after;
            gate.sampled = true;
        }
        state_->changed.notify_all();
        if (after) throw std::runtime_error("Isolated cooperative cancellation");
    }
    std::shared_ptr<P11State> state_;
    std::function<bool()> canceled_;
};

struct P11Fixture {
    std::shared_ptr<P11State> state = std::make_shared<P11State>();
    PreviewLoader actions{state};
    MainWindowContentModel model{actions, ClipboardPageRequest{0, 1}};
    ActivePageItemMetadata first, second;
    int previewRefreshes = 0;
    bool observedError = false;

    P11Fixture() {
        first.historyId = 1;
        first.textContent = std::wstring(512, L'a');
        second = first;
        second.historyId = 2;
        second.textContent = std::wstring(512, L'b');
        model.EnableAsync([state = state] { return std::make_unique<P11CooperativeLoader>(state); },
                          [state = state] { state->Notify(); });
        model.SetRefreshObserver([this] {
            observedError |= model.TextPreviewFailed() || !model.LastError().empty();
        }, [this] {
            ++previewRefreshes;
            observedError |= model.TextPreviewFailed() || !model.LastError().empty();
        });
    }
    ~P11Fixture() { state->ReleaseAll(); model.StopAsync(); }

    void ReplacePreview(bool clearFirst = false) {
        CHECK_FALSE(model.PreviewTextFor(first).get());
        REQUIRE(state->Wait([&] { return state->first.entered; }));
        auto sample = state->Snapshot(state->first);
        REQUIRE(sample.hasCheck);
        REQUIRE_FALSE(sample.before);
        CHECK_FALSE(model.PreviewTextFor(first).get()); // An in-flight selection is deduplicated.
        if (clearFirst) model.ClearTextPreview();
        else { CHECK_FALSE(model.PreviewTextFor(second).get()); }
        CHECK_FALSE(model.TextPreviewFailed());
        state->Release(state->first);
        REQUIRE(state->Wait([&] { return state->first.sampled; }));
        sample = state->Snapshot(state->first);
        CHECK_FALSE(sample.timedOut);
        CHECK(sample.after); // The old implementation deterministically observes false here.

        if (clearFirst) { CHECK_FALSE(model.PreviewTextFor(second).get()); }
        REQUIRE(state->Wait([&] { return state->second.entered; }));
        sample = state->Snapshot(state->second);
        REQUIRE(sample.hasCheck);
        REQUIRE_FALSE(sample.before);
        CHECK(state->firstCalls == 1);
        CHECK(state->firstSuccesses == 0);
        CHECK(state->secondCalls == 1);
        // B is still blocked, so any old result is drained separately from B's success.
        model.DrainAsyncResults();
        CHECK_FALSE(model.TextPreviewFailed());
        CHECK(model.LastError().empty());
        CHECK_FALSE(observedError);
        CHECK(previewRefreshes == 0);
        CHECK_FALSE(model.PreviewTextFor(second).get());

        const int notification = state->Notifications() + 1;
        state->Release(state->second);
        REQUIRE(WaitNotifications(state, notification));
        sample = state->Snapshot(state->second);
        CHECK(sample.sampled);
        CHECK_FALSE(sample.timedOut);
        CHECK_FALSE(sample.after);
        model.DrainAsyncResults();
        const auto full = model.PreviewTextFor(second);
        REQUIRE(full.get());
        CHECK(*full == std::wstring(900, L'b'));
        CHECK(model.PreviewTextFor(second).get() == full.get());
        CHECK(state->secondCalls == 1);
        CHECK(state->secondSuccesses == 1);
        CHECK(previewRefreshes == 1);
        CHECK_FALSE(model.TextPreviewFailed());
        CHECK(model.LastError().empty());
        CHECK_FALSE(observedError);
    }
    void CheckNeighbor(bool clear) {
        model.PrimeVisibleRange(0, 0);
        REQUIRE(state->Wait([&] { return state->neighbor.entered; }));
        auto sample = state->Snapshot(state->neighbor);
        REQUIRE(sample.hasCheck);
        REQUIRE_FALSE(sample.before);
        CHECK(model.IsLoading());
        const int notification = state->Notifications() + 1;
        if (clear) model.ClearTextPreview();
        else {
            // Switch to an already available short preview: no extra worker result can mask the page.
            auto shortFirst = first;
            shortFirst.textContent = L"short selection";
            const auto shortText = model.PreviewTextFor(shortFirst);
            REQUIRE(shortText.get());
            CHECK(*shortText == L"short selection");
        }
        CHECK(model.IsLoading());
        state->Release(state->neighbor);
        REQUIRE(state->Wait([&] { return state->neighbor.sampled; }));
        sample = state->Snapshot(state->neighbor);
        CHECK_FALSE(sample.timedOut);
        CHECK_FALSE(sample.after);
        REQUIRE(WaitNotifications(state, notification));
        model.DrainAsyncResults();
        CHECK_FALSE(model.IsLoading());
        CHECK(model.LastError().empty());
        CHECK_FALSE(model.TextPreviewFailed());
        CHECK_FALSE(observedError);
        CHECK(state->pageCalls == 2);
        REQUIRE(model.ActivePageItemAt(1));
        CHECK(model.ActivePageItemAt(1)->historyId == 2);
        CHECK(model.ActivePageItemAt(1)->textContent == std::wstring(512, L'b'));
    }
};
}

TEST_CASE("text preview caches synchronous and short projected bodies") {
    auto state = std::make_shared<PreviewState>();
    PreviewLoader loader(state);
    MainWindowContentModel model(loader);
    ActivePageItemMetadata item;
    item.textContent = std::wstring(900, L'x');
    REQUIRE(model.PreviewTextFor(item).get());
    CHECK(*model.PreviewTextFor(item) == item.textContent);
    model.EnableAsync([state] { return std::make_unique<PreviewLoader>(state); }, [] {});
    item.historyId = 2;
    item.textContent = L"short";
    REQUIRE(model.PreviewTextFor(item).get());
    CHECK(*model.PreviewTextFor(item) == item.textContent);
    CHECK(state->historyCalls == 0);
    item.kind = ItemKind::Image;
    CHECK_FALSE(model.PreviewTextFor(item).get());
}

TEST_CASE("text preview deduplicates full loads and rejects stale selections") {
    auto state = std::make_shared<PreviewState>();
    PreviewLoader loader(state);
    MainWindowContentModel model(loader);
    model.EnableAsync([state] { return std::make_unique<PreviewLoader>(state); }, [state] {
        std::lock_guard<std::mutex> lock(state->mutex);
        ++state->notifications;
        state->changed.notify_all();
    });
    ActivePageItemMetadata first;
    first.historyId = 1;
    first.textContent = std::wstring(512, L'a');
    CHECK_FALSE(model.PreviewTextFor(first).get());
    {
        std::unique_lock<std::mutex> lock(state->mutex);
        REQUIRE(state->changed.wait_for(lock, std::chrono::seconds(3), [&] { return state->entered; }));
    }
    CHECK_FALSE(model.PreviewTextFor(first).get());
    ActivePageItemMetadata second = first;
    second.historyId = 2;
    CHECK_FALSE(model.PreviewTextFor(second).get());
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->release = true;
    }
    state->changed.notify_all();
    REQUIRE(WaitNotifications(state, 1));
    // Both results can share one wakeup; draining the first permits another wakeup.
    model.DrainAsyncResults();
    if (!model.PreviewTextFor(second)) {
        REQUIRE(WaitNotifications(state, 2));
        model.DrainAsyncResults();
    }
    const auto full = model.PreviewTextFor(second);
    REQUIRE(full.get());
    CHECK(*full == L"full history body");
    CHECK(model.PreviewTextFor(second).get() == full.get());
    CHECK(state->historyCalls == 2);
    int nextNotification;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        nextNotification = state->notifications + 1;
    }
    model.SetVisible(false);
    CHECK_FALSE(model.PreviewTextFor(second).get());
    model.SetVisible(true);
    CHECK_FALSE(model.PreviewTextFor(second).get());
    REQUIRE(WaitNotifications(state, nextNotification));
    model.DrainAsyncResults();
    REQUIRE(model.PreviewTextFor(second).get());
    CHECK(state->historyCalls == 3);
}

TEST_CASE("text preview loads favorites by stable id") {
    auto state = std::make_shared<PreviewState>();
    PreviewLoader loader(state);
    MainWindowContentModel model(loader);
    model.EnableAsync([state] { return std::make_unique<PreviewLoader>(state); }, [state] {
        std::lock_guard<std::mutex> lock(state->mutex);
        ++state->notifications;
        state->changed.notify_all();
    });
    model.SwitchTab(PopupTab::Favorites);
    REQUIRE(WaitNotifications(state, 1));
    model.DrainAsyncResults();
    ActivePageItemMetadata item;
    item.tab = PopupTab::Favorites;
    item.favoriteId = L"synthetic";
    item.textContent = std::wstring(512, L'f');
    CHECK_FALSE(model.PreviewTextFor(item).get());
    REQUIRE(WaitNotifications(state, 2));
    model.DrainAsyncResults();
    REQUIRE(model.PreviewTextFor(item).get());
    CHECK(*model.PreviewTextFor(item) == L"full favorite body");
    CHECK(state->favoriteCalls == 1);
    model.ClearTextPreview();
    CHECK_FALSE(model.PreviewTextFor(item).get());
}

TEST_CASE("px1593 text preview exposes a failed load without retrying on paint and refreshes the same item") {
    auto state = std::make_shared<PreviewState>();
    PreviewLoader loader(state);
    MainWindowContentModel model(loader);
    model.EnableAsync([state] { return std::make_unique<PreviewLoader>(state); }, [state] {
        std::lock_guard<std::mutex> lock(state->mutex);
        ++state->notifications;
        state->changed.notify_all();
    });
    int listRefreshes = 0, previewRefreshes = 0;
    model.SetRefreshObserver([&] { ++listRefreshes; }, [&] { ++previewRefreshes; });
    ActivePageItemMetadata item;
    item.historyId = 2;
    item.textContent = std::wstring(512, L'x');
    CHECK_FALSE(model.PreviewTextFor(item).get());
    REQUIRE(WaitNotifications(state, 1));
    model.DrainAsyncResults();
    REQUIRE(model.PreviewTextFor(item).get());
    CHECK(*model.PreviewTextFor(item) == L"full history body");

    state->failHistory = true;
    item.historyId = 3;
    CHECK_FALSE(model.PreviewTextFor(item).get());
    CHECK_FALSE(model.TextPreviewFailed());
    REQUIRE(WaitNotifications(state, 2));
    model.DrainAsyncResults();
    REQUIRE(model.TextPreviewFailed());
    CHECK(model.LastError().empty());
    CHECK(listRefreshes == 0);
    CHECK(previewRefreshes == 2); // Both success and failure reach the preview, not the list.
    for (int paint = 0; paint < 20; ++paint) CHECK_FALSE(model.PreviewTextFor(item).get());
    CHECK(state->historyCalls == 2);

    state->failHistory = false;
    model.Refresh(); // The same refresh used by F5.
    CHECK_FALSE(model.TextPreviewFailed());
    REQUIRE(WaitNotifications(state, 3));
    model.DrainAsyncResults();
    CHECK_FALSE(model.PreviewTextFor(item).get());
    REQUIRE(WaitNotifications(state, 4));
    model.DrainAsyncResults();
    REQUIRE(model.PreviewTextFor(item).get());
    CHECK(*model.PreviewTextFor(item) == L"replacement body");
    CHECK(state->historyCalls == 3);
    CHECK_FALSE(model.TextPreviewFailed());
    CHECK(listRefreshes == 2); // F5 and its page result.
    CHECK(previewRefreshes == 3);
}

TEST_CASE("px1593 first-page selection queues the full preview before reentrant cache hints") {
    auto state = std::make_shared<PreviewState>();
    std::vector<int> order; // Read only after joining the sole loader thread.
    class OrderedLoader final : public PreviewLoader {
    public:
        OrderedLoader(std::shared_ptr<PreviewState> state, std::vector<int>& order)
            : PreviewLoader(std::move(state)), order_(order) {}
        HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& r) const override {
            order_.push_back(r.offset);
            HistoryPageResult result{r, 51, {}};
            for (int i = r.offset; i < 51 && i < r.offset + r.limit; ++i) {
                HistoryItem item;
                item.id = i + 2;
                item.textContent = std::wstring(512, L'x');
                result.items.push_back(std::move(item));
            }
            return result;
        }
        std::optional<HistoryItem> GetHistoryItemById(long long id) const override {
            order_.push_back(-1);
            return PreviewLoader::GetHistoryItemById(id);
        }
    private:
        std::vector<int>& order_;
    };
    PreviewLoader actions(state);
    MainWindowContentModel model(actions, ClipboardPageRequest{0, 50});
    PreviewWindow preview;
    REQUIRE(preview.Create(nullptr));
    bool hinted = false;
    MainWindowPlatformHooks hooks;
    hooks.syncListContent = [&](const MainWindowListControlUpdate& r) {
        ListView_SetItemCountEx(r.control, r.content.rowCount, 0);
        if (!r.content.rowCount) return;
        NMLVCACHEHINT hint{};
        hint.hdr.hwndFrom = r.control;
        hint.hdr.code = LVN_ODCACHEHINT;
        ::SendMessageW(::GetParent(r.control), WM_NOTIFY, 0, reinterpret_cast<LPARAM>(&hint));
        hinted = true;
        CHECK_FALSE(model.IsLoading()); // No neighbour scheduled inside native list sync.
    };
    MainWindow window({}, std::move(hooks));
    window.ShowPopup(); // Set popup state before creating its hidden HWND; no desktop activation.
    REQUIRE(window.Create(::GetModuleHandleW(nullptr)));
    window.AttachPreviewWindow(&preview);
    model.EnableAsync([&] { return std::make_unique<OrderedLoader>(state, order); }, [state] {
        std::lock_guard<std::mutex> lock(state->mutex);
        ++state->notifications;
        state->changed.notify_all();
    });
    window.AttachContentModel(&model);
    REQUIRE(WaitNotifications(state, 1));
    model.DrainAsyncResults();
    REQUIRE(hinted);
    REQUIRE(model.IsLoading()); // The stable viewport still prefetches the next page.
    REQUIRE(WaitNotifications(state, 2));
    model.DrainAsyncResults();
    if (model.IsLoading() || !preview.IsVisible()) {
        REQUIRE(WaitNotifications(state, 3));
        model.DrainAsyncResults();
    }
    CHECK_FALSE(model.IsLoading());
    const auto selected = model.ActivePageItemAt(0);
    REQUIRE(selected.has_value());
    CHECK(preview.Content().textBody.get() == model.PreviewTextFor(*selected).get());
    model.StopAsync();
    CHECK(preview.Content().Body() == L"full history body");
    CHECK(order == std::vector<int>{0, -1, 50});
}

TEST_CASE("p11 isolated in-flight preview cooperatively cancels on selection change and can be retried") {
    P11Fixture fixture;
    fixture.ReplacePreview();
    const int notification = fixture.state->Notifications() + 1;
    CHECK_FALSE(fixture.model.PreviewTextFor(fixture.first).get());
    REQUIRE(WaitNotifications(fixture.state, notification));
    fixture.model.DrainAsyncResults();
    const auto retried = fixture.model.PreviewTextFor(fixture.first);
    REQUIRE(retried.get());
    CHECK(*retried == std::wstring(900, L'a'));
    CHECK(fixture.model.PreviewTextFor(fixture.first).get() == retried.get());
    CHECK(fixture.state->firstCalls == 2);
    CHECK(fixture.state->firstSuccesses == 1);
    CHECK(fixture.state->secondCalls == 1);
    CHECK(fixture.previewRefreshes == 2);
    CHECK_FALSE(fixture.model.TextPreviewFailed());
    CHECK(fixture.model.LastError().empty());
    CHECK_FALSE(fixture.observedError);
}

TEST_CASE("p11 isolated clearing an in-flight selection cooperatively cancels its preview") {
    P11Fixture fixture;
    fixture.ReplacePreview(true); // Sample cancellation after clear, before requesting B.
}

TEST_CASE("p11 isolated selection changes leave same-generation page and count work running") {
    P11Fixture fixture;
    fixture.model.EnsureFresh();
    REQUIRE(WaitNotifications(fixture.state, 1));
    fixture.model.DrainAsyncResults();
    REQUIRE(fixture.model.RowCount() == 2);
    REQUIRE_FALSE(fixture.model.IsLoading());
    fixture.ReplacePreview(); // A was already superseded by B in this generation.

    SUBCASE("clearing selection during neighbor page") {
        fixture.CheckNeighbor(true);
    }
    SUBCASE("switching selection during neighbor page") {
        fixture.CheckNeighbor(false);
    }
    SUBCASE("clearing selection during count priming") {
        fixture.model.PrimeSearchCount(L"isolated p11");
        REQUIRE(fixture.state->Wait([&] { return fixture.state->count.entered; }));
        auto sample = fixture.state->Snapshot(fixture.state->count);
        REQUIRE(sample.hasCheck);
        REQUIRE_FALSE(sample.before);
        fixture.model.ClearTextPreview();
        fixture.state->Release(fixture.state->count);
        REQUIRE(fixture.state->Wait([&] { return fixture.state->count.sampled; }));
        sample = fixture.state->Snapshot(fixture.state->count);
        CHECK_FALSE(sample.timedOut);
        CHECK_FALSE(sample.after);
        // Count priming intentionally posts no result; join to observe its completion.
        fixture.model.StopAsync();
        CHECK(fixture.state->countCalls == 1);
        CHECK(fixture.state->countSuccesses == 1);
        CHECK(fixture.model.LastError().empty());
        CHECK_FALSE(fixture.observedError);
    }
}

TEST_CASE("p11 idle worker stops and reopens after delivering its last page") {
    auto state = std::make_shared<PreviewState>();
    PreviewLoader controller(state);
    MainWindowContentModel model(controller);
    for (int round = 1; round <= 8; ++round) {
        model.EnableAsync([state] { return std::make_unique<PreviewLoader>(state); }, [state] {
            { std::lock_guard lock(state->mutex); ++state->notifications; }
            state->changed.notify_all();
        });
        model.EnsureFresh();
        REQUIRE(WaitNotifications(state, round));
        model.DrainAsyncResults();
        REQUIRE_FALSE(model.IsLoading());
        model.StopAsync();
        CHECK_FALSE(model.IsAsync());
    }
}
