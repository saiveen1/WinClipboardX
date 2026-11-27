#include <doctest/doctest.h>

#include "ui/MainWindowContentModel.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace winclipboardx;

namespace {

struct PageWindowState {
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<int> requestedPages;
    std::set<int> failedPages;
    int blockedPage = -1;
    bool entered = false;
    bool released = false;

    std::vector<int> Requests() {
        std::lock_guard<std::mutex> lock(mutex);
        return requestedPages;
    }

    void Release() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            released = true;
        }
        changed.notify_all();
    }
};

class PageWindowLoader final : public ClipboardPageLoader {
public:
    explicit PageWindowLoader(std::shared_ptr<PageWindowState> state) : state_(std::move(state)) {}

    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
        BeforeLoad(request);
        HistoryPageResult result;
        result.request = request;
        result.totalCount = 17000;
        for (int index = request.offset; index < std::min(17000, request.offset + request.limit); ++index) {
            HistoryItem item;
            item.id = index + 1;
            item.textContent = L"Synthetic row " + std::to_wstring(index);
            result.items.push_back(std::move(item));
        }
        return result;
    }

    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override {
        return LoadHistoryPage(request);
    }

    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest& request) const override {
        BeforeLoad(request);
        FavoritesPageResult result;
        result.request = request;
        result.totalCount = 17000;
        for (int index = request.offset; index < std::min(17000, request.offset + request.limit); ++index) {
            FavoriteItem item;
            item.id = std::to_wstring(index + 1);
            item.title = L"Synthetic favorite " + std::to_wstring(index);
            result.items.push_back(std::move(item));
        }
        return result;
    }

    bool PasteHistoryItem(long long, bool, long long) override { return false; }
    // Observe the cached row used by an action without triggering a refresh.
    std::uintptr_t deleteIdAddress = 0;
    bool DeleteFavoriteItem(const std::wstring& id) override {
        deleteIdAddress = reinterpret_cast<std::uintptr_t>(&id);
        return false;
    }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override { return {}; }

private:
    void BeforeLoad(const ClipboardPageRequest& request) const {
        const auto page = request.offset / request.limit;
        std::unique_lock<std::mutex> lock(state_->mutex);
        state_->requestedPages.push_back(page);
        if (page == state_->blockedPage) {
            state_->entered = true;
            state_->changed.notify_all();
            if (!state_->changed.wait_for(lock, std::chrono::seconds(3), [&] { return state_->released; })) {
                throw std::runtime_error("Timed out waiting for test page release");
            }
        }
        if (state_->failedPages.count(page) != 0) {
            throw std::runtime_error("Synthetic page failure");
        }
    }

    std::shared_ptr<PageWindowState> state_;
};

bool DrainUntilIdle(MainWindowContentModel& model) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    do {
        model.DrainAsyncResults();
        if (!model.IsLoading()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

struct PageWindowFixture {
    std::shared_ptr<PageWindowState> state = std::make_shared<PageWindowState>();
    PageWindowLoader actions{state};
    MainWindowContentModel model{actions, ClipboardPageRequest{0, 50}};
    int firstVisible = 0;
    int lastVisible = 5;
    int notifications = 0;

    explicit PageWindowFixture(const PopupTab tab, bool async = true) {
        if (async) model.EnableAsync([state = state] { return std::make_unique<PageWindowLoader>(state); }, [] {});
        model.SwitchTab(tab);
    }

    ~PageWindowFixture() {
        model.SetRefreshObserver({});
        state->Release();
        model.StopAsync();
    }

    void AttachPaintObserver() {
        // Simulates the production page-complete -> paint -> prefetch feedback.
        model.SetRefreshObserver([this] {
            ++notifications;
            model.PrimeVisibleRange(firstVisible, lastVisible);
        });
    }

    void ShowRange(const int first, const int last) {
        firstVisible = first;
        lastVisible = last;
        model.PrimeVisibleRange(first, last);
    }
};

}  // namespace

TEST_CASE("sync and async page adoption moves resident rows and reloads a trimmed latest page") {
    for (const bool async : {false, true}) {
        INFO("async=", async);
        PageWindowFixture fixture(PopupTab::Favorites, async);
        auto& model = fixture.model;
        REQUIRE(DrainUntilIdle(model));
        const auto& latest = model.FavoritesPage();
        REQUIRE_FALSE(latest.items.empty());
        const auto idAddress = reinterpret_cast<std::uintptr_t>(&latest.items.front().id);
        model.DeleteFavoriteAt(0);
        REQUIRE(fixture.actions.deleteIdAddress == idAddress);

        fixture.ShowRange(50, 50); // Cache pages 0..2; page 0 is no longer latest.
        REQUIRE(DrainUntilIdle(model));
        REQUIRE(&latest == &model.FavoritesPage());
        CHECK(latest.request.offset == 100);
        fixture.actions.deleteIdAddress = 0;
        model.DeleteFavoriteAt(0);
        CHECK(fixture.actions.deleteIdAddress == idAddress);

        fixture.ShowRange(0, 0); // Trim page 2 without adopting a new latest page.
        CHECK(latest.request.offset == 100);
        REQUIRE_FALSE(latest.items.empty());
        CHECK(latest.items.front().id == L"101");
        if (async) CHECK_FALSE(model.ActivePageItemAt(100).has_value());
        fixture.ShowRange(50, 50);
        REQUIRE(DrainUntilIdle(model));
        CHECK(fixture.state->Requests() == std::vector<int>{0, 1, 2, 2});
        const auto row = model.ActivePageItemAt(100);
        REQUIRE(row.has_value());
        CHECK(row->favoriteId == L"101");

        const auto& history = model.HistoryPage();
        model.SwitchTab(PopupTab::History);
        REQUIRE(DrainUntilIdle(model));
        REQUIRE(&history == &model.HistoryPage());
        REQUIRE_FALSE(history.items.empty());
        CHECK(history.items.front().id == 1);
        CHECK(latest.items.empty());
    }
}

TEST_CASE("async page boundary prefetch settles for history and favorites without repaint query loops") {
    for (const auto tab : {PopupTab::History, PopupTab::Favorites}) {
        for (const auto first : {49, 99}) {
            INFO("tab=", static_cast<int>(tab), " first visible=", first);
            PageWindowFixture fixture(tab);
            REQUIRE(DrainUntilIdle(fixture.model));
            fixture.AttachPaintObserver();
            fixture.ShowRange(first, first + 6);
            REQUIRE(DrainUntilIdle(fixture.model));
            CHECK(fixture.model.RowCount() == 17000);
            const auto requests = fixture.state->Requests();
            const int expectedPages = first == 49 ? 3 : 4;
            CHECK(requests.size() == static_cast<size_t>(expectedPages));
            for (int page = 0; page < expectedPages; ++page) {
                CHECK(std::count(requests.begin(), requests.end(), page) == 1);
            }
            for (int index = first; index <= first + 6; ++index) {
                const auto item = fixture.model.ActivePageItemAt(index);
                REQUIRE(item.has_value());
                if (tab == PopupTab::Favorites) CHECK(item->favoriteId == std::to_wstring(index + 1));
                else CHECK(item->historyId == index + 1);
            }
            const auto notifications = fixture.notifications;
            for (int paint = 0; paint < 20; ++paint) {
                fixture.model.PrimeVisibleRange(first, first + 6);
                fixture.model.DrainAsyncResults();
                CHECK_FALSE(fixture.model.IsLoading());
            }
            CHECK(fixture.state->Requests() == requests);
            CHECK(fixture.notifications == notifications);
        }
    }
}

TEST_CASE("rapid async viewport jumps discard queued old pages and load new visible pages first") {
    for (const auto tab : {PopupTab::History, PopupTab::Favorites}) {
        INFO("tab=", static_cast<int>(tab));
        PageWindowFixture fixture(tab);
        REQUIRE(DrainUntilIdle(fixture.model));
        {
            std::lock_guard<std::mutex> lock(fixture.state->mutex);
            fixture.state->blockedPage = 2;
        }
        fixture.AttachPaintObserver();
        fixture.ShowRange(99, 105);
        {
            std::unique_lock<std::mutex> lock(fixture.state->mutex);
            REQUIRE(fixture.state->changed.wait_for(lock, std::chrono::seconds(2), [&] {
                return fixture.state->entered;
            }));
        }
        fixture.ShowRange(999, 1005);
        fixture.ShowRange(4999, 5005);
        fixture.state->Release();
        REQUIRE(DrainUntilIdle(fixture.model));
        const auto requests = fixture.state->Requests();
        const std::vector<int> expected{0, 1, 2, 99, 100, 98, 101};
        CHECK(requests == expected);
        for (int index = 4999; index <= 5005; ++index) {
            REQUIRE(fixture.model.ActivePageItemAt(index).has_value());
        }
        const auto notifications = fixture.notifications;
        for (int paint = 0; paint < 20; ++paint) {
            fixture.model.PrimeVisibleRange(4999, 5005);
            fixture.model.DrainAsyncResults();
        }
        CHECK_FALSE(fixture.model.IsLoading());
        CHECK(fixture.state->Requests() == expected);
        CHECK(fixture.notifications == notifications);
    }
}

TEST_CASE("failed async neighbor pages stay failed after successful pages and retry only on refresh") {
    for (const auto tab : {PopupTab::History, PopupTab::Favorites}) {
        INFO("tab=", static_cast<int>(tab));
        PageWindowFixture fixture(tab);
        REQUIRE(DrainUntilIdle(fixture.model));
        {
            std::lock_guard<std::mutex> lock(fixture.state->mutex);
            fixture.state->failedPages.insert(1);
        }
        fixture.AttachPaintObserver();
        fixture.ShowRange(149, 155);
        REQUIRE(DrainUntilIdle(fixture.model));
        const auto requests = fixture.state->Requests();
        // Visible pages 2 and 3 load first, neighbor 1 fails, neighbor 4 then succeeds.
        const std::vector<int> expected{0, 2, 3, 1, 4};
        CHECK(requests == expected);
        CHECK_FALSE(fixture.model.LastError().empty());
        REQUIRE(fixture.model.ActivePageItemAt(149).has_value());
        REQUIRE(fixture.model.ActivePageItemAt(155).has_value());
        const auto notifications = fixture.notifications;
        for (int paint = 0; paint < 20; ++paint) {
            fixture.model.PrimeVisibleRange(149, 155);
            fixture.model.DrainAsyncResults();
        }
        CHECK_FALSE(fixture.model.IsLoading());
        CHECK(fixture.state->Requests() == expected);
        CHECK(fixture.notifications == notifications);
        {
            std::lock_guard<std::mutex> lock(fixture.state->mutex);
            fixture.state->failedPages.clear();
        }
        fixture.model.Refresh();
        REQUIRE(DrainUntilIdle(fixture.model));
        CHECK(fixture.model.LastError().empty());
        const auto recovered = fixture.state->Requests();
        CHECK(std::count(recovered.begin(), recovered.end(), 1) == 2);
    }
}
