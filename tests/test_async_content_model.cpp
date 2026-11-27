#include <doctest/doctest.h>
#include "ui/MainWindowContentModel.h"
#include "app/BackgroundPageLoader.h"
#include "storage/Database.h"
#include "storage/HistoryRepository.h"
#include "storage/FavoritesRepository.h"
#include "core/PasteService.h"
#include "platform/ClipboardWatcher.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <stdexcept>
#include <filesystem>

using namespace winclipboardx;
namespace {
struct QueryState {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool release = false;
    std::atomic<int> calls{0};
    std::atomic<bool> canceled{false};
    std::atomic<bool> blockAll{false};
    bool fail = false;
};
class ControlledLoader : public ClipboardPageLoader {
public:
    explicit ControlledLoader(std::shared_ptr<QueryState> state) : state_(std::move(state)) {}
    void SetCancellationCheck(std::function<bool()> check) override { canceled_ = std::move(check); }
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
        ++state_->calls;
        if (request.query == L"slow" || state_->blockAll) {
            std::unique_lock<std::mutex> lock(state_->mutex);
            state_->entered = true;
            state_->changed.notify_all();
            state_->changed.wait_for(lock, std::chrono::seconds(3), [&] { return state_->release; });
        }
        if (canceled_ && canceled_()) {
            state_->canceled = true;
            throw std::runtime_error("canceled");
        }
        if (state_->fail) throw std::runtime_error("failed");
        HistoryPageResult result;
        result.request = request;
        result.totalCount = 1;
        if (request.offset == 0) {
            HistoryItem item;
            item.id = request.query == L"latest" ? 2 : 1;
            item.textContent = request.query;
            result.items.push_back(item);
        }
        return result;
    }
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override { return LoadHistoryPage(request); }
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest& request) const override {
        FavoritesPageResult result;
        result.request = request;
        result.totalCount = 1;
        ++state_->calls;
        if (request.offset == 0) { FavoriteItem item; item.id = L"favorite"; result.items.push_back(item); }
        return result;
    }
    bool PasteHistoryItem(long long, bool, long long) override { return false; }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override { return {}; }
private:
    std::shared_ptr<QueryState> state_;
    std::function<bool()> canceled_;
};
bool Finish(MainWindowContentModel& model) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (model.IsLoading() && std::chrono::steady_clock::now() < deadline) {
        model.DrainAsyncResults();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    model.DrainAsyncResults();
    return !model.IsLoading();
}
}

TEST_CASE("async search returns while blocked and only publishes the latest generation") {
    auto state = std::make_shared<QueryState>();
    ControlledLoader actions(state);
    MainWindowContentModel model(actions);
    std::atomic<int> notifications{0};
    model.EnableAsync([state] { return std::make_unique<ControlledLoader>(state); }, [&] { ++notifications; });
    const auto uiThread = std::this_thread::get_id();
    model.SetRefreshObserver([&] { CHECK((std::this_thread::get_id() == uiThread)); });
    model.SetSearch(L"slow");
    {
        std::unique_lock<std::mutex> lock(state->mutex);
        REQUIRE(state->changed.wait_for(lock, std::chrono::seconds(3), [&] { return state->entered; }));
    }
    CHECK(model.IsLoading());
    model.SetSearch(L"latest");
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->release = true;
    }
    state->changed.notify_all();
    REQUIRE(Finish(model));
    REQUIRE(model.ActivePageItemAt(0));
    CHECK(model.ActivePageItemAt(0)->historyId == 2);
    CHECK(state->canceled.load());
    CHECK(notifications.load() >= 1);
}

TEST_CASE("prefetch never invents rows beyond the end in history and favorites") {
    auto state = std::make_shared<QueryState>();
    ControlledLoader actions(state);
    MainWindowContentModel model(actions);
    for (const auto tab : {PopupTab::History, PopupTab::Favorites}) {
        model.SwitchTab(tab);
        const auto before = state->calls.load();
        model.PrimeVisibleRange(0, 500);
        CHECK(model.RowCount() == 1);
        CHECK(state->calls.load() == before);
        CHECK_FALSE(model.ActivePageItemAt(1));
    }
}

TEST_CASE("hidden async model defers changes and reopening without changes reuses the cache") {
    auto state = std::make_shared<QueryState>();
    ControlledLoader actions(state);
    MainWindowContentModel model(actions);
    model.EnableAsync([state] { return std::make_unique<ControlledLoader>(state); }, [] {});
    model.EnsureFresh();
    REQUIRE(Finish(model));
    const auto before = state->calls.load();
    model.EnsureFresh();
    CHECK_FALSE(model.IsLoading());
    CHECK(state->calls.load() == before);
    model.SetVisible(false);
    model.MarkDirty();
    model.MarkDirty();
    CHECK_FALSE(model.IsLoading());
    model.SetVisible(true);
    model.EnsureFresh();
    REQUIRE(Finish(model));
    CHECK(state->calls.load() == before + 1);
}

TEST_CASE("async load failure is visible and a new query can recover") {
    auto state = std::make_shared<QueryState>();
    state->fail = true;
    ControlledLoader actions(state);
    MainWindowContentModel model(actions);
    model.EnableAsync([state] { return std::make_unique<ControlledLoader>(state); }, [] {});
    model.SetSearch(L"fail");
    REQUIRE(Finish(model));
    CHECK_FALSE(model.LastError().empty());
    CHECK(model.RowCount() == 0);
    // No worker is reading fail after Finish; the next enqueue synchronizes it.
    state->fail = false;
    model.SetSearch(L"latest");
    REQUIRE(Finish(model));
    CHECK(model.LastError().empty());
    CHECK(model.RowCount() == 1);
}

TEST_CASE("background refresh preserves displayed rows until a replacement page arrives") {
    auto state = std::make_shared<QueryState>();
    ControlledLoader actions(state);
    MainWindowContentModel model(actions);
    model.EnableAsync([state] { return std::make_unique<ControlledLoader>(state); }, [] {});
    model.EnsureFresh();
    REQUIRE(Finish(model));
    state->blockAll = true;
    model.MarkDirty();
    CHECK(model.IsLoading());
    CHECK(model.RowCount() == 1);
    REQUIRE(model.ActivePageItemAt(0));
    CHECK(model.ActivePageItemAt(0)->historyId == 1);
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->release = true;
    }
    state->changed.notify_all();
    REQUIRE(Finish(model));
    CHECK(model.RowCount() == 1);
}

TEST_CASE("async favorite summaries never truncate edited content or change the edit identity") {
    const auto root = std::filesystem::temp_directory_path() /
        (L"winclipboardx-async-edit-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
         std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct RemoveFixture {
        std::filesystem::path root;
        ~RemoveFixture() { std::error_code error; std::filesystem::remove_all(root, error); }
    } cleanup{root};
    const auto path = root / L"history.db";
    auto database = Database::OpenFile(path.wstring());
    HistoryRepository history(*database);
    FavoritesRepository favorites(*database);
    ClipboardWatcher watcher;
    PasteService paste(history, watcher);
    ClipboardController controller(history, favorites, paste);
    const std::wstring fullText(4000, L'文');
    favorites.InsertText(L"original", L"Title", L"Note", fullText, L"Group", 100);
    MainWindowContentModel model(controller);
    model.EnableAsync([path] { return CreateBackgroundPageLoader(path.wstring()); }, [] {});
    model.SwitchTab(PopupTab::Favorites);
    REQUIRE(Finish(model));
    REQUIRE(model.ActivePageItemAt(0));
    CHECK(model.ActivePageItemAt(0)->textContent.size() == 512);
    const auto edit = model.ActivePageItemForEdit(0);
    REQUIRE(edit);
    CHECK(edit->textContent == fullText);
    // A modal editor pumps messages: a newly inserted favorite may reorder row zero.
    favorites.InsertText(L"newer", L"New item", L"", L"untouched", L"Group", 200);
    model.Refresh();
    REQUIRE(Finish(model));
    CHECK(model.ActivePageItemAt(0)->favoriteId == L"newer");
    REQUIRE(model.UpdateFavoriteById(*edit->favoriteId, L"Edited", edit->note, edit->textContent, edit->groupName));
    CHECK(favorites.GetById(L"original")->textContent == fullText);
    CHECK(favorites.GetById(L"original")->title == L"Edited");
    CHECK(favorites.GetById(L"newer")->textContent == L"untouched");
}
