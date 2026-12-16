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

TEST_CASE("favorite paste reads the current complete body without copying the saved title") {
    using namespace winclipboardx;
    PasteFixture fixture;
    std::wstring original(150000, L'x');
    original[2048] = L'\0';
    original += L"\u4e2d\U0001f642a";
    const auto historyId = fixture.history.InsertText(original, L"", false, 100);
    fixture.favorites.ToggleFromHistory(fixture.history, historyId, 200);
    const auto saved = fixture.favorites.GetBySourceHistoryId(historyId);
    REQUIRE(saved.has_value());
    REQUIRE(bool(saved->title == original));
    REQUIRE(bool(saved->textContent == original));
    const auto& id = saved->id;

    // Keep the old title and the previously read body alive. Only the last
    // code unit changes, beyond both the list prefix and the embedded NUL.
    auto edited = original;
    edited.back() = L'b';
    REQUIRE(fixture.favorites.UpdateTitleAndNote(id, original, L"note", edited, L"group"));
    REQUIRE(fixture.favorites.SetPinned(id, true));
    const auto payload = fixture.favorites.GetForPaste(id);
    REQUIRE(payload.has_value());
    CHECK(payload->id == id);
    CHECK(payload->kind == ItemKind::Text);
    CHECK(bool(payload->textContent == edited));
    CHECK((payload->title.empty() && payload->note.empty() && payload->groupName.empty()));

    PasteService service(fixture.history, fixture.watcher,
        [&](const HistoryItem& item) {
            ++fixture.writes;
            CHECK(item.kind == ItemKind::Text);
            CHECK(bool(item.textContent == edited));
            return true;
        },
        [&] { ++fixture.sends; return true; });
    ClipboardController controller(fixture.history, fixture.favorites, service);
    REQUIRE(controller.PasteFavoriteItem(id));
    const auto full = controller.GetFavoriteItemById(id);
    REQUIRE(full.has_value());
    CHECK(bool(full->title == original));
    CHECK(bool(full->textContent == edited));
    CHECK((full->pinned && full->note == L"note" && full->groupName == L"group"));
    CHECK(full->pasteCount == 1);
    REQUIRE(fixture.favorites.DeleteById(id));
    CHECK_FALSE(controller.PasteFavoriteItem(id));
    CHECK(fixture.writes == 1);
    CHECK(fixture.sends == 1);
}

TEST_CASE("favorite paste rejects a corrupt packed body before writing or sending") {
    PasteFixture fixture;
    fixture.favorites.InsertText(L"bad", L"never paste the title", L"", std::wstring(150000, L'x'), L"", 100);
    auto corrupt = fixture.db->Prepare(L"UPDATE favorites SET text_z=X'01' WHERE id='bad' AND text_content IS NULL");
    REQUIRE(corrupt.ExecuteChanges() == 1);
    CHECK_THROWS_AS(fixture.controller.PasteFavoriteItem(L"bad"), std::runtime_error);
    CHECK(fixture.writes == 0);
    CHECK(fixture.sends == 0);
}

TEST_CASE("favorite paste keeps both image paths and the stored favorite identity") {
    using namespace winclipboardx;
    PasteFixture fixture;
    const auto source = fixture.history.InsertImage(L"image.png", L"thumb.png", L"image-key", false, 100);
    fixture.favorites.ToggleFromHistory(fixture.history, source, 200);
    const auto saved = fixture.favorites.GetBySourceHistoryId(source);
    REQUIRE(saved.has_value());
    const auto payload = fixture.favorites.GetForPaste(saved->id);
    REQUIRE(payload.has_value());
    CHECK(payload->id == saved->id);
    CHECK(payload->kind == ItemKind::Image);
    CHECK(payload->textContent.empty());
    CHECK(payload->imageRelPath == L"image.png");
    CHECK(payload->thumbRelPath == L"thumb.png");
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
