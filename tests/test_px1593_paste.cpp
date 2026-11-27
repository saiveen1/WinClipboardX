#include <doctest/doctest.h>

#include "app/ClipboardController.h"
#include "core/PasteService.h"
#include "storage/Database.h"
#include "storage/FavoritesRepository.h"

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

struct PasteFixture {
    std::unique_ptr<winclipboardx::Database> db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history{*db};
    winclipboardx::FavoritesRepository favorites{*db};
    winclipboardx::ClipboardWatcher watcher;
    bool writeSucceeds = true;
    bool sendSucceeds = true;
    int writes = 0;
    int sends = 0;
    winclipboardx::PasteService service{
        history, watcher,
        [this](const winclipboardx::HistoryItem&) { ++writes; return writeSucceeds; },
        [this] { ++sends; return sendSucceeds; }};
    winclipboardx::ClipboardController controller{history, favorites, service};
};

}  // namespace

TEST_CASE("px1593 history paste stays successful when its statistics update fails") {
    PasteFixture fixture;
    const auto id = fixture.history.InsertText(L"history text", L"history text", false, 100);
    bool moveToTop = true;
    SUBCASE("move to top") {}
    SUBCASE("preserve list order") { moveToTop = false; }

    fixture.db->Execute("CREATE TEMP TRIGGER reject_paste_count BEFORE UPDATE OF paste_count ON history_items "
                        "BEGIN SELECT RAISE(ABORT, 'injected paste statistics failure'); END");

    REQUIRE(fixture.controller.PasteHistoryItem(id, moveToTop, 200));
    CHECK(fixture.writes == 1);
    CHECK(fixture.sends == 1);
    const auto failedUpdate = fixture.history.GetById(id);
    REQUIRE(failedUpdate.has_value());
    CHECK(failedUpdate->pasteCount == 0);
    CHECK(failedUpdate->orderRank == 100);
    CHECK(failedUpdate->updatedAt == 100);

    fixture.db->Execute("DROP TRIGGER reject_paste_count");
    REQUIRE(fixture.controller.PasteHistoryItem(id, moveToTop, 300));
    CHECK(fixture.writes == 2);
    CHECK(fixture.sends == 2);
    const auto updated = fixture.history.GetById(id);
    REQUIRE(updated.has_value());
    CHECK(updated->pasteCount == 1);
    CHECK(updated->orderRank == (moveToTop ? 300 : 100));
    CHECK(updated->updatedAt == 300);
}

TEST_CASE("px1593 moved favorite passes its original text buffer to the writer") {
    PasteFixture fixture;
    const std::wstring expected(64 * 1024, L'x');
    winclipboardx::FavoriteItem favorite;
    favorite.textContent = expected;
    const void* originalBuffer = favorite.textContent.data();
    int writes = 0;
    int sends = 0;
    winclipboardx::PasteService service(fixture.history, fixture.watcher,
        [&](const winclipboardx::HistoryItem& item) {
            ++writes;
            CHECK(static_cast<const void*>(item.textContent.data()) == originalBuffer);
            CHECK(item.textContent == expected);
            return true;
        },
        [&] { ++sends; return true; });

    REQUIRE(service.PasteFavoriteItem(std::move(favorite)));
    CHECK(writes == 1);
    CHECK(sends == 1);
}

TEST_CASE("px1593 favorite paste stays successful when its statistics update fails") {
    PasteFixture fixture;
    fixture.favorites.InsertText(L"favorite", L"Title", L"", L"favorite text", L"", 100);
    fixture.db->Execute("CREATE TEMP TRIGGER reject_paste_count BEFORE UPDATE OF paste_count ON favorites "
                        "BEGIN SELECT RAISE(ABORT, 'injected paste statistics failure'); END");

    REQUIRE(fixture.controller.PasteFavoriteItem(L"favorite"));
    CHECK(fixture.writes == 1);
    CHECK(fixture.sends == 1);
    const auto failedUpdate = fixture.favorites.GetById(L"favorite");
    REQUIRE(failedUpdate.has_value());
    CHECK(failedUpdate->pasteCount == 0);
    CHECK(failedUpdate->updatedAt == 100);

    fixture.db->Execute("DROP TRIGGER reject_paste_count");
    REQUIRE(fixture.controller.PasteFavoriteItem(L"favorite"));
    CHECK(fixture.writes == 2);
    CHECK(fixture.sends == 2);
    const auto updated = fixture.favorites.GetById(L"favorite");
    REQUIRE(updated.has_value());
    CHECK(updated->pasteCount == 1);
    CHECK(updated->updatedAt > 100);
}

TEST_CASE("px1593 failed clipboard write or send remains a paste failure without statistics") {
    PasteFixture fixture;
    const auto id = fixture.history.InsertText(L"history text", L"history text", false, 100);
    fixture.favorites.InsertText(L"favorite", L"Title", L"", L"favorite text", L"", 100);
    SUBCASE("clipboard write fails") { fixture.writeSucceeds = false; }
    SUBCASE("paste send fails") { fixture.sendSucceeds = false; }

    CHECK_FALSE(fixture.controller.PasteHistoryItem(id, true, 200));
    CHECK_FALSE(fixture.controller.PasteFavoriteItem(L"favorite"));
    CHECK(fixture.writes == 2);
    CHECK(fixture.sends == (fixture.writeSucceeds ? 2 : 0));
    const auto history = fixture.history.GetById(id);
    const auto favorite = fixture.favorites.GetById(L"favorite");
    REQUIRE(history.has_value());
    REQUIRE(favorite.has_value());
    CHECK(history->pasteCount == 0);
    CHECK(history->orderRank == 100);
    CHECK(favorite->pasteCount == 0);
}

TEST_CASE("px1593 database lookup failures remain distinct from post-send statistics failures") {
    PasteFixture fixture;
    SUBCASE("history lookup") {
        fixture.db->Execute("DROP TABLE history_items");
        CHECK_THROWS_AS(fixture.controller.PasteHistoryItem(1, true, 200), std::runtime_error);
    }
    SUBCASE("favorite lookup") {
        fixture.db->Execute("DROP TABLE favorites");
        CHECK_THROWS_AS(fixture.controller.PasteFavoriteItem(L"favorite"), std::runtime_error);
    }
    CHECK(fixture.writes == 0);
    CHECK(fixture.sends == 0);
}

TEST_CASE("px1593 SendInput prefixes release only pressed keys and count paste from V down") {
    const std::vector<std::vector<WORD>> expectedReleases{{}, {VK_CONTROL}, {'V', VK_CONTROL}, {VK_CONTROL}, {}};
    for (UINT prefix = 0; prefix < expectedReleases.size(); ++prefix) {
        CAPTURE(prefix);
        PasteFixture fixture;
        const auto id = fixture.history.InsertText(L"prefix", L"prefix", false, 100);
        int calls = 0;
        std::vector<WORD> releases;
        winclipboardx::PasteService::PlatformHooks hooks;
        hooks.pasteInput.sendInput = [&](UINT count, const INPUT* inputs, int size) -> UINT {
            CHECK(size == sizeof(INPUT));
            if (++calls == 1) {
                CHECK(count == 4);
                return prefix;
            }
            for (UINT i = 0; i < count; ++i) {
                CHECK(inputs[i].type == INPUT_KEYBOARD);
                CHECK(inputs[i].ki.dwFlags == KEYEVENTF_KEYUP);
                releases.push_back(inputs[i].ki.wVk);
            }
            return 0;  // Even a failed release must not replay the chord or change its outcome.
        };
        winclipboardx::PasteService service(fixture.history, fixture.watcher,
            [](const winclipboardx::HistoryItem&) { return true; }, {}, {}, hooks);
        const bool pasteSent = prefix >= 2;
        CHECK(service.PasteHistoryItem(id, false, 200) == pasteSent);
        CHECK(calls == (expectedReleases[prefix].empty() ? 1 : 2));
        CHECK(releases == expectedReleases[prefix]);
        const auto item = fixture.history.GetById(id);
        REQUIRE(item.has_value());
        CHECK(item->pasteCount == (pasteSent ? 1 : 0));
    }
}
