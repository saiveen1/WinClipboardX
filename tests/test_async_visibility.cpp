#include <doctest/doctest.h>

#include "ui/MainWindowContentModel.h"
#include "ui/MainWindow.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>

namespace {
using namespace winclipboardx;

struct VisibilityState {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool release = false;
    bool canceled = false;
    int calls = 0;
    int notifications = 0;

    template<class Predicate> bool Wait(Predicate ready) {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(2), ready);
    }
    int Calls() {
        std::lock_guard<std::mutex> lock(mutex);
        return calls;
    }
    void Release() {
        { std::lock_guard<std::mutex> lock(mutex); release = true; }
        changed.notify_all();
    }
    void Notify() {
        { std::lock_guard<std::mutex> lock(mutex); ++notifications; }
        changed.notify_all();
    }
};

class VisibilityLoader final : public ClipboardPageLoader {
public:
    explicit VisibilityLoader(std::shared_ptr<VisibilityState> state) : state_(std::move(state)) {}
    void SetCancellationCheck(std::function<bool()> check) override { canceled_ = std::move(check); }
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
        std::unique_lock<std::mutex> lock(state_->mutex);
        ++state_->calls;
        if (request.query == L"slow") {
            state_->entered = true;
            state_->changed.notify_all();
            if (!state_->changed.wait_for(lock, std::chrono::seconds(2), [&] { return state_->release; }))
                throw std::runtime_error("Visibility test did not release its query");
        }
        if (canceled_ && canceled_()) {
            state_->canceled = true;
            state_->changed.notify_all();
            throw std::runtime_error("Canceled hidden query");
        }
        HistoryPageResult page;
        page.request = request;
        page.totalCount = 1;
        HistoryItem item;
        item.id = 1;
        item.textContent = request.query;
        page.items.push_back(std::move(item));
        return page;
    }
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override { return LoadHistoryPage(request); }
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest&) const override { return {}; }
    bool PasteHistoryItem(long long, bool, long long) override { return false; }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override { return {}; }
private:
    std::shared_ptr<VisibilityState> state_;
    std::function<bool()> canceled_;
};

struct VisibilityFixture {
    std::shared_ptr<VisibilityState> state = std::make_shared<VisibilityState>();
    VisibilityLoader actions{state};
    MainWindowContentModel model{actions};
    VisibilityFixture() {
        model.EnableAsync([state = state] { return std::make_unique<VisibilityLoader>(state); },
                          [state = state] { state->Notify(); });
    }
    ~VisibilityFixture() { state->Release(); model.StopAsync(); }
    void Drain(int notifications) {
        REQUIRE(state->Wait([&] { return state->notifications >= notifications; }));
        model.DrainAsyncResults();
        REQUIRE_FALSE(model.IsLoading());
    }
};
}

TEST_CASE("hiding a popup cancels active queries and defers the latest query until reopening") {
    VisibilityFixture fixture;
    auto& model = fixture.model;
    model.SetSearch(L"slow");
    REQUIRE(fixture.state->Wait([&] { return fixture.state->entered; }));
    model.SetVisible(false);
    CHECK_FALSE(model.IsLoading());
    fixture.state->Release();
    REQUIRE(fixture.state->Wait([&] { return fixture.state->canceled; }));
    model.SetSearch(L"latest");
    model.Refresh();
    model.EnsureFresh();
    CHECK_FALSE(model.IsLoading());
    CHECK(fixture.state->Calls() == 1);
    model.DrainAsyncResults();
    CHECK(model.LastError().empty());
    CHECK(model.RowCount() == 0);

    model.SetVisible(true);
    model.EnsureFresh();
    fixture.Drain(1);
    CHECK(fixture.state->Calls() == 2);
    REQUIRE(model.ActivePageItemAt(0));
    CHECK(model.ActivePageItemAt(0)->textContent == L"latest");
}

TEST_CASE("a hidden settled popup keeps cached rows and combines deferred refreshes") {
    VisibilityFixture fixture;
    auto& model = fixture.model;
    model.SetSearch(L"cached");
    fixture.Drain(1);
    model.SetVisible(false);

    SUBCASE("unchanged history needs no reload") {
        model.SetVisible(true);
        model.EnsureFresh();
        CHECK_FALSE(model.IsLoading());
        CHECK(fixture.state->Calls() == 1);
    }
    SUBCASE("explicit hidden refreshes do not start background queries") {
        for (int index = 0; index < 10; ++index) {
            model.Refresh();
            model.MarkDirty();
            model.PrimeVisibleRange(0, 50);
        }
        CHECK_FALSE(model.IsLoading());
        CHECK(fixture.state->Calls() == 1);
        REQUIRE(model.ActivePageItemAt(0));
        CHECK(model.ActivePageItemAt(0)->textContent == L"cached");
        model.SetVisible(true);
        model.EnsureFresh();
        fixture.Drain(2);
        CHECK(fixture.state->Calls() == 2);
    }
}

TEST_CASE("focusing search reopens and resumes a query canceled when the popup was hidden") {
    VisibilityFixture fixture;
    fixture.model.SetVisible(false);
    MainWindow window;
    REQUIRE(window.Create(nullptr));
    window.AttachContentModel(&fixture.model);
    window.SetSearch(L"slow");
    CHECK(fixture.state->Calls() == 0);
    window.ShowPopup();
    REQUIRE(fixture.state->Wait([&] { return fixture.state->entered; }));
    window.HidePopup();
    fixture.state->Release();
    REQUIRE(fixture.state->Wait([&] { return fixture.state->canceled; }));
    REQUIRE(window.RouteCommand(MainWindowCommand::FocusSearch));
    fixture.Drain(1);
    CHECK(window.State().IsVisible());
    CHECK(window.State().FocusTarget() == PopupFocusTarget::Search);
    CHECK(fixture.state->Calls() == 2);
    REQUIRE(fixture.model.ActivePageItemAt(0));
    CHECK(fixture.model.ActivePageItemAt(0)->textContent == L"slow");
    window.AttachContentModel(nullptr);
}
