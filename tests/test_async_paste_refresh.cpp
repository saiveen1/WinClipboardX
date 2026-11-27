#include <doctest/doctest.h>

#include "app/BackgroundPageLoader.h"
#include "core/PasteService.h"
#include "platform/ClipboardWatcher.h"
#include "storage/FavoritesRepository.h"
#include "ui/MainWindowContentModel.h"

#include <atomic>
#include <chrono>
#include <filesystem>

namespace {
using namespace winclipboardx;

struct PasteDirectory {
    std::filesystem::path root = std::filesystem::temp_directory_path() /
        (L"winclipboardx-paste-refresh-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
         std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()));
    ~PasteDirectory() { std::error_code error; std::filesystem::remove_all(root, error); }
};

class CountingLoader final : public ClipboardPageLoader {
public:
    CountingLoader(const std::wstring& path, std::shared_ptr<std::atomic<int>> calls)
        : loader_(CreateBackgroundPageLoader(path)), calls_(std::move(calls)) {}
    void SetCancellationCheck(std::function<bool()> check) override { loader_->SetCancellationCheck(std::move(check)); }
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& request) const override {
        ++*calls_; return loader_->LoadHistoryPage(request);
    }
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& request) const override {
        ++*calls_; return loader_->LoadImagePage(request);
    }
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest& request) const override {
        ++*calls_; return loader_->LoadFavoritesPage(request);
    }
    bool PasteHistoryItem(long long, bool, long long) override { return false; }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override { return {}; }
private:
    std::unique_ptr<ClipboardPageLoader> loader_;
    std::shared_ptr<std::atomic<int>> calls_;
};

struct PasteFixture {
    PasteDirectory directory;
    std::unique_ptr<Database> db = Database::OpenFile((directory.root / L"synthetic.db").wstring());
    HistoryRepository history{*db};
    FavoritesRepository favorites{*db};
    ClipboardWatcher watcher;
    bool canWrite = true;
    int writes = 0;
    int pasteInputs = 0;
    PasteService paste{history, watcher,
        [this](const HistoryItem&) { ++writes; return canWrite; },
        [this] { ++pasteInputs; return true; }};
    ClipboardController controller{history, favorites, paste};
    MainWindowContentModel model{controller, ClipboardPageRequest{0, 50}};
    std::shared_ptr<std::atomic<int>> calls = std::make_shared<std::atomic<int>>(0);
    HANDLE ready = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    long long older = history.InsertText(L"older synthetic clip", L"", false, 100);
    long long newer = history.InsertText(L"newer synthetic clip", L"", false, 200);

    PasteFixture() {
        favorites.InsertText(L"older", L"Older", L"", L"older saved clip", L"", 100);
        favorites.InsertText(L"newer", L"Newer", L"", L"newer saved clip", L"", 200);
        model.EnableAsync([path = db->ConnectionLocation(), calls = calls] {
            return std::make_unique<CountingLoader>(path, calls);
        }, [this] { ::SetEvent(ready); });
    }
    ~PasteFixture() { model.StopAsync(); ::CloseHandle(ready); }
    void Drain() {
        const auto deadline = ::GetTickCount64() + 2000;
        while (model.IsLoading()) {
            model.DrainAsyncResults();
            if (!model.IsLoading()) break;
            const auto now = ::GetTickCount64();
            REQUIRE(now < deadline);
            REQUIRE(::WaitForSingleObject(ready, static_cast<DWORD>(deadline - now)) == WAIT_OBJECT_0);
        }
        REQUIRE(model.LastError().empty());
    }
};
}

TEST_CASE("hidden history paste refreshes cached order and use count only when reopened") {
    for (const bool moveToTop : {false, true}) {
        PasteFixture fixture;
        auto& model = fixture.model;
        model.Refresh(); fixture.Drain();
        REQUIRE(model.ActivePageItemAt(1));
        REQUIRE(model.ActivePageItemAt(1)->historyId == fixture.older);
        const int before = fixture.calls->load();
        model.SetVisible(false);
        REQUIRE(model.ExecuteHistoryItemAt(1, moveToTop, 300));
        CHECK(fixture.history.GetById(fixture.older)->pasteCount == 1);
        model.EnsureFresh();
        CHECK_FALSE(model.IsLoading());
        CHECK(fixture.calls->load() == before);
        CHECK(model.ActivePageItemAt(1)->pasteCount == 0);
        model.SetVisible(true); model.EnsureFresh(); fixture.Drain();
        CHECK(fixture.calls->load() == before + 1);
        REQUIRE(model.ActivePageItemAt(moveToTop ? 0 : 1));
        CHECK(model.ActivePageItemAt(moveToTop ? 0 : 1)->historyId == fixture.older);
        CHECK(model.ActivePageItemAt(moveToTop ? 0 : 1)->pasteCount == 1);
        CHECK(fixture.writes == 1);
        CHECK(fixture.pasteInputs == 1);
    }
}

TEST_CASE("hidden favorite paste refreshes recently used order without querying while hidden") {
    PasteFixture fixture;
    auto& model = fixture.model;
    model.SetFavoriteSortMode(FavoriteSortMode::RecentlyUsed);
    model.SwitchTab(PopupTab::Favorites); fixture.Drain();
    REQUIRE(model.ActivePageItemAt(1));
    REQUIRE(model.ActivePageItemAt(1)->favoriteId == L"older");
    const int before = fixture.calls->load();
    model.SetVisible(false);
    REQUIRE(model.ExecuteItemAt(1, false, 300));
    CHECK(fixture.favorites.GetById(L"older")->pasteCount == 1);
    model.EnsureFresh();
    CHECK_FALSE(model.IsLoading());
    CHECK(fixture.calls->load() == before);
    model.SetVisible(true); model.EnsureFresh(); fixture.Drain();
    CHECK(fixture.calls->load() == before + 1);
    REQUIRE(model.ActivePageItemAt(0));
    CHECK(model.ActivePageItemAt(0)->favoriteId == L"older");
    CHECK(model.ActivePageItemAt(0)->pasteCount == 1);
}

TEST_CASE("failed clipboard writes keep settled async caches and visible successes refresh once") {
    for (const bool favorite : {false, true}) {
        PasteFixture fixture;
        auto& model = fixture.model;
        model.SwitchTab(favorite ? PopupTab::Favorites : PopupTab::History); fixture.Drain();
        const int before = fixture.calls->load();
        fixture.canWrite = false;
        model.SetVisible(false);
        CHECK_FALSE(model.ExecuteItemAt(0, false, 300));
        model.SetVisible(true); model.EnsureFresh();
        CHECK_FALSE(model.IsLoading());
        CHECK(fixture.calls->load() == before);
        CHECK(fixture.pasteInputs == 0);
        fixture.canWrite = true;
        REQUIRE(model.ExecuteItemAt(0, false, 300));
        model.EnsureFresh(); fixture.Drain();
        CHECK(fixture.calls->load() == before + 1);
        REQUIRE(model.ActivePageItemAt(0));
        CHECK(model.ActivePageItemAt(0)->pasteCount == 1);
    }
}
