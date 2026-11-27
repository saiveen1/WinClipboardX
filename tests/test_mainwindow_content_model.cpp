#include <doctest/doctest.h>

#include "core/PopupState.h"
#include "ui/MainWindowContentModel.h"
#include "ui/MainWindow.h"
#include "app/ClipboardController.h"

#include <utility>
#include <tuple>
#include <vector>

namespace {

struct FakeClipboardPageLoader : winclipboardx::ClipboardPageLoader {
    std::vector<winclipboardx::ClipboardPageRequest> historyRequests;
    std::vector<winclipboardx::ClipboardPageRequest> imageRequests;
    std::vector<winclipboardx::ClipboardPageRequest> favoriteRequests;
    std::vector<long long> deletedHistoryIds;
    std::vector<std::tuple<long long, bool, long long>> pasteRequests;
    std::vector<std::pair<long long, long long>> toggleRequests;
    winclipboardx::HistoryPageResult nextHistoryPage{};
    winclipboardx::HistoryPageResult nextImagePage{};
    winclipboardx::FavoritesPageResult nextFavoritesPage{};
    bool nextDeleteHistoryResult = false;
    bool nextPasteResult = false;
    winclipboardx::FavoriteToggleResult nextToggleResult{};
    std::optional<winclipboardx::HistoryItem> nextPinnedHistory{};

    winclipboardx::HistoryPageResult LoadHistoryPage(
        const winclipboardx::ClipboardPageRequest& request) const override {
        auto* self = const_cast<FakeClipboardPageLoader*>(this);
        self->historyRequests.push_back(request);
        auto result = nextHistoryPage;
        result.request = request;
        return result;
    }

    winclipboardx::HistoryPageResult LoadImagePage(
        const winclipboardx::ClipboardPageRequest& request) const override {
        auto* self = const_cast<FakeClipboardPageLoader*>(this);
        self->imageRequests.push_back(request);
        auto result = nextImagePage;
        result.request = request;
        return result;
    }

    winclipboardx::FavoritesPageResult LoadFavoritesPage(
        const winclipboardx::ClipboardPageRequest& request) const override {
        auto* self = const_cast<FakeClipboardPageLoader*>(this);
        self->favoriteRequests.push_back(request);
        auto result = nextFavoritesPage;
        result.request = request;
        return result;
    }

    bool DeleteHistoryItem(long long historyId) override {
        deletedHistoryIds.push_back(historyId);
        return nextDeleteHistoryResult;
    }

    bool PasteHistoryItem(long long id, bool moveToTop, long long now) override {
        pasteRequests.emplace_back(id, moveToTop, now);
        return nextPasteResult;
    }

    winclipboardx::FavoriteToggleResult ToggleFavoriteFromHistory(long long historyId, long long now) override {
        toggleRequests.emplace_back(historyId, now);
        return nextToggleResult;
    }

    std::optional<winclipboardx::HistoryItem> TogglePinnedHistoryItem(long long, long long) override {
        return nextPinnedHistory;
    }
};

winclipboardx::HistoryItem MakeHistoryItem(const long long id, std::wstring text) {
    winclipboardx::HistoryItem item;
    item.id = id;
    item.textContent = std::move(text);
    return item;
}

winclipboardx::FavoriteItem MakeFavoriteItem(std::wstring id, std::wstring title) {
    winclipboardx::FavoriteItem item;
    item.id = std::move(id);
    item.title = std::move(title);
    return item;
}

}  // namespace

TEST_CASE("main window content model refreshes history content for the active tab") {
    FakeClipboardPageLoader controller;
    controller.nextHistoryPage.items.push_back(MakeHistoryItem(41, L"alpha"));

    winclipboardx::MainWindowContentModel model(controller);

    model.Refresh();

    CHECK(model.ActiveTab() == winclipboardx::PopupTab::History);
    CHECK(model.Search() == L"");
    REQUIRE(controller.historyRequests.size() == 1);
    CHECK(controller.historyRequests[0].offset == 0);
    CHECK(controller.historyRequests[0].limit == 50);
    CHECK(controller.historyRequests[0].query == L"");
    CHECK(controller.favoriteRequests.empty());
    REQUIRE(model.HistoryPage().items.size() == 1);
    CHECK(model.HistoryPage().items[0].id == 41);
    CHECK(model.HistoryPage().items[0].textContent == L"alpha");
    CHECK(model.RowCount() == 1);
}

TEST_CASE("main window content model refreshes favorites content when switching tabs") {
    FakeClipboardPageLoader controller;
    controller.nextFavoritesPage.items.push_back(MakeFavoriteItem(L"fav-2", L"OTP"));

    winclipboardx::MainWindowContentModel model(controller);

    model.SwitchTab(winclipboardx::PopupTab::Favorites);

    CHECK(model.ActiveTab() == winclipboardx::PopupTab::Favorites);
    CHECK(controller.historyRequests.empty());
    REQUIRE(controller.favoriteRequests.size() == 1);
    CHECK(controller.favoriteRequests[0].offset == 0);
    CHECK(controller.favoriteRequests[0].limit == 50);
    CHECK(controller.favoriteRequests[0].query == L"");
    REQUIRE(model.FavoritesPage().items.size() == 1);
    CHECK(model.FavoritesPage().items[0].id == L"fav-2");
    CHECK(model.FavoritesPage().items[0].title == L"OTP");
    CHECK(model.RowCount() == 1);
}

TEST_CASE("main window content model refreshes image-only content when switching to the images tab") {
    FakeClipboardPageLoader controller;
    controller.nextImagePage.items.push_back(MakeHistoryItem(88, L""));
    controller.nextImagePage.items[0].kind = winclipboardx::ItemKind::Image;
    controller.nextImagePage.items[0].imageRelPath = L"images\\original\\cat-shot.png";

    winclipboardx::MainWindowContentModel model(controller);

    model.SwitchTab(winclipboardx::PopupTab::Images);

    CHECK(model.ActiveTab() == winclipboardx::PopupTab::Images);
    CHECK(controller.historyRequests.empty());
    REQUIRE(controller.imageRequests.size() == 1);
    CHECK(controller.imageRequests[0].query == L"");
    REQUIRE(model.HistoryPage().items.size() == 1);
    CHECK(model.HistoryPage().items[0].kind == winclipboardx::ItemKind::Image);
    CHECK(model.HistoryPage().items[0].imageRelPath == L"images\\original\\cat-shot.png");
    CHECK(model.RowCount() == 1);
}

TEST_CASE("main window content model refreshes the active tab when the search changes") {
    FakeClipboardPageLoader controller;
    controller.nextFavoritesPage.items.push_back(MakeFavoriteItem(L"fav-7", L"Two factor"));

    winclipboardx::MainWindowContentModel model(controller, {25, 10, L"ignored"});
    model.SwitchTab(winclipboardx::PopupTab::Favorites);

    controller.nextFavoritesPage.items.clear();
    controller.nextFavoritesPage.items.push_back(MakeFavoriteItem(L"fav-8", L"Bank code"));

    model.SetSearch(L"bank");

    REQUIRE(controller.favoriteRequests.size() == 2);
    CHECK(controller.favoriteRequests[0].offset == 0);
    CHECK(controller.favoriteRequests[0].limit == 10);
    CHECK(controller.favoriteRequests[0].query == L"ignored");
    CHECK(controller.favoriteRequests[1].offset == 0);
    CHECK(controller.favoriteRequests[1].limit == 10);
    CHECK(controller.favoriteRequests[1].query == L"bank");
    CHECK(model.Search() == L"bank");
    REQUIRE(model.FavoritesPage().items.size() == 1);
    CHECK(model.FavoritesPage().items[0].id == L"fav-8");
    CHECK(model.RowCount() == 1);
}

TEST_CASE("main window content model reloads favorites from the first page when the group filter changes") {
    FakeClipboardPageLoader controller;
    controller.nextFavoritesPage.items.push_back(MakeFavoriteItem(L"fav-1", L"One"));
    controller.nextFavoritesPage.availableGroups = {L"Personal", L"Work"};

    winclipboardx::MainWindowContentModel model(controller, {50, 10, L"", L"", winclipboardx::FavoriteSortMode::RecentUpdated});
    model.SwitchTab(winclipboardx::PopupTab::Favorites);
    const auto& groups = model.AvailableFavoriteGroups();

    controller.nextFavoritesPage.items.clear();
    controller.nextFavoritesPage.items.push_back(MakeFavoriteItem(L"fav-2", L"Two"));
    model.SetFavoriteGroupFilter(L"Work");

    REQUIRE(controller.favoriteRequests.size() == 2);
    CHECK(controller.favoriteRequests[0].offset == 0);
    CHECK(controller.favoriteRequests[0].groupFilter.empty());
    CHECK(controller.favoriteRequests[1].offset == 0);
    CHECK(controller.favoriteRequests[1].groupFilter == L"Work");
    CHECK(model.FavoriteGroupFilter() == L"Work");
    REQUIRE(&groups == &model.AvailableFavoriteGroups());
    CHECK(groups == std::vector<std::wstring>{L"Personal", L"Work"});

    controller.nextFavoritesPage.items.clear();
    controller.nextFavoritesPage.availableGroups = {L"Other"};
    model.Refresh();
    REQUIRE(&groups == &model.AvailableFavoriteGroups());
    CHECK(groups == std::vector<std::wstring>{L"Other"});
    CHECK(model.FavoritesPage().items.empty());
    CHECK_FALSE(model.ActivePageItemAt(0).has_value());
}

TEST_CASE("main window content model toggles favorite sort and refreshes the current favorites page") {
    FakeClipboardPageLoader controller;
    controller.nextFavoritesPage.items.push_back(MakeFavoriteItem(L"fav-1", L"One"));

    winclipboardx::MainWindowContentModel model(controller);
    model.SwitchTab(winclipboardx::PopupTab::Favorites);

    model.ToggleFavoriteSortMode();

    REQUIRE(controller.favoriteRequests.size() == 2);
    CHECK(controller.favoriteRequests[0].favoriteSortMode == winclipboardx::FavoriteSortMode::RecentUpdated);
    CHECK(controller.favoriteRequests[1].favoriteSortMode == winclipboardx::FavoriteSortMode::RecentlyUsed);
    CHECK(model.FavoriteSortModeSelection() == winclipboardx::FavoriteSortMode::RecentlyUsed);
}

TEST_CASE("main window content model exposes active history item metadata by index") {
    FakeClipboardPageLoader controller;
    controller.nextHistoryPage.items.push_back(MakeHistoryItem(41, L"alpha"));

    winclipboardx::MainWindowContentModel model(controller);

    model.Refresh();

    const auto selected = model.ActivePageItemAt(0);
    const auto missing = model.ActivePageItemAt(1);

    REQUIRE(selected.has_value());
    CHECK(selected->tab == winclipboardx::PopupTab::History);
    REQUIRE(selected->historyId.has_value());
    CHECK(*selected->historyId == 41);
    CHECK(selected->favoriteId.has_value() == false);
    CHECK(selected->title == L"");
    CHECK(selected->note == L"");
    CHECK(selected->textContent == L"alpha");
    CHECK(selected->kind == winclipboardx::ItemKind::Text);
    CHECK(missing.has_value() == false);
}

TEST_CASE("main window content model exposes active favorite item metadata by index") {
    FakeClipboardPageLoader controller;
    controller.nextFavoritesPage.items.push_back(MakeFavoriteItem(L"fav-2", L"OTP"));
    controller.nextFavoritesPage.items[0].note = L"Bank";
    controller.nextFavoritesPage.items[0].textContent = L"123456";

    winclipboardx::MainWindowContentModel model(controller);

    model.SwitchTab(winclipboardx::PopupTab::Favorites);

    const auto selected = model.ActivePageItemAt(0);

    REQUIRE(selected.has_value());
    CHECK(selected->tab == winclipboardx::PopupTab::Favorites);
    CHECK(selected->historyId.has_value() == false);
    REQUIRE(selected->favoriteId.has_value());
    CHECK(*selected->favoriteId == L"fav-2");
    CHECK(selected->title == L"OTP");
    CHECK(selected->note == L"Bank");
    CHECK(selected->textContent == L"123456");
    CHECK(selected->kind == winclipboardx::ItemKind::Text);
}

TEST_CASE("main window attaches a content model and refreshes row counts on show tab and search changes") {
    FakeClipboardPageLoader controller;
    controller.nextHistoryPage.items.push_back(MakeHistoryItem(1, L"one"));
    controller.nextHistoryPage.items.push_back(MakeHistoryItem(2, L"two"));
    controller.nextFavoritesPage.items.push_back(MakeFavoriteItem(L"fav-1", L"alpha"));

    winclipboardx::MainWindowContentModel model(controller);
    winclipboardx::MainWindow window;

    REQUIRE(window.Create(nullptr) == true);
    window.AttachContentModel(&model);

    CHECK(window.ContentModel() == &model);
    CHECK(window.ListAdapter().RowCount() == 2);
    CHECK(window.State().SelectedIndex() == 0);

    window.SwitchTab(winclipboardx::PopupTab::Favorites);
    CHECK(model.ActiveTab() == winclipboardx::PopupTab::Favorites);
    CHECK(window.ListAdapter().RowCount() == 1);

    controller.nextFavoritesPage.items.push_back(MakeFavoriteItem(L"fav-2", L"beta"));
    window.SetSearch(L"fav");
    CHECK(model.Search() == L"fav");
    CHECK(window.ListAdapter().RowCount() == 2);
}

TEST_CASE("main window refreshes attached row content when the content model reloads externally") {
    FakeClipboardPageLoader controller;
    controller.nextHistoryPage.items.push_back(MakeHistoryItem(1, L"one"));

    winclipboardx::MainWindowContentModel model(controller);
    winclipboardx::MainWindow window;

    REQUIRE(window.Create(nullptr) == true);
    window.AttachContentModel(&model);

    REQUIRE(window.ListAdapter().RowTexts() == std::vector<std::wstring>{L"one"});

    controller.nextHistoryPage.items.push_back(MakeHistoryItem(2, L"two"));
    model.Refresh();

    CHECK(window.ListAdapter().RowTexts() == std::vector<std::wstring>{L"one", L"two"});
    CHECK(window.ListAdapter().RowCount() == 2);
}
