#include <doctest/doctest.h>

#include "app/ClipboardController.h"
#include "core/PasteService.h"
#include "core/SearchNormalizer.h"
#include "platform/ClipboardWatcher.h"
#include "storage/Database.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryRepository.h"

#include <memory>
#include <stdexcept>
#include <vector>

namespace {

struct ControllerFixture {
    ControllerFixture()
        : db(winclipboardx::Database::OpenInMemory()),
          history(*db),
          favorites(*db),
          pasteService(
              history,
              watcher,
              [this](const winclipboardx::HistoryItem& item) {
                  writtenTexts.push_back(item.textContent);
                  return true;
              },
              [this]() {
                  ++pasteInvocations;
                  return true;
              }),
          controller(history, favorites, pasteService) {}

    std::unique_ptr<winclipboardx::Database> db;
    winclipboardx::HistoryRepository history;
    winclipboardx::FavoritesRepository favorites;
    winclipboardx::ClipboardWatcher watcher;
    std::vector<std::wstring> writtenTexts;
    int pasteInvocations = 0;
    winclipboardx::PasteService pasteService;
    winclipboardx::ClipboardController controller;
};

}  // namespace

TEST_CASE("clipboard controller loads a history page from repositories into a UI-facing result") {
    ControllerFixture fixture;
    fixture.history.InsertText(L"first", L"first", false, 100);
    fixture.history.InsertText(L"second", L"second", false, 200);

    const auto page = fixture.controller.LoadHistoryPage({0, 1, L"sec"});

    CHECK(page.request.offset == 0);
    CHECK(page.request.limit == 1);
    CHECK(page.request.query == L"sec");
    REQUIRE(page.items.size() == 1);
    CHECK(page.items[0].textContent == L"second");
}

TEST_CASE("clipboard controller loads a favorites page from repositories into a UI-facing result") {
    ControllerFixture fixture;
    fixture.favorites.InsertText(L"fav-1", L"Address", L"Shipping", L"alpha", L"All", 100);
    fixture.favorites.InsertText(L"fav-2", L"Bank code", L"OTP", L"123456", L"All", 200);

    const auto page = fixture.controller.LoadFavoritesPage({0, 10, L"bank"});

    CHECK(page.request.offset == 0);
    CHECK(page.request.limit == 10);
    CHECK(page.request.query == L"bank");
    REQUIRE(page.items.size() == 1);
    CHECK(page.items[0].id == L"fav-2");
    CHECK(page.items[0].note == L"OTP");
}

TEST_CASE("clipboard controller loads an image-only history page from repositories into a UI-facing result") {
    ControllerFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    fixture.history.InsertImage(L"images\\original\\cat-shot.png", L"images\\thumbs\\cat-shot.png", L"image:cat", false, 200);
    fixture.history.InsertImage(L"images\\original\\dog-shot.png", L"images\\thumbs\\dog-shot.png", L"image:dog", false, 300);

    const auto page = fixture.controller.LoadImagePage({0, 10, L"dog"});

    CHECK(page.request.offset == 0);
    CHECK(page.request.limit == 10);
    CHECK(page.request.query == L"dog");
    REQUIRE(page.items.size() == 1);
    CHECK(page.items[0].kind == winclipboardx::ItemKind::Image);
    CHECK(page.items[0].imageRelPath == L"images\\original\\dog-shot.png");
}

TEST_CASE("clipboard controller gets a history item by id") {
    ControllerFixture fixture;
    const auto id = fixture.history.InsertText(L"lookup", L"lookup", false, 123);

    const auto item = fixture.controller.GetHistoryItemById(id);
    const auto missing = fixture.controller.GetHistoryItemById(999);

    REQUIRE(item.has_value());
    CHECK(item->id == id);
    CHECK(item->textContent == L"lookup");
    CHECK(missing.has_value() == false);
}

TEST_CASE("clipboard controller pastes a history item via paste service") {
    ControllerFixture fixture;
    const auto firstId = fixture.history.InsertText(L"first", L"first", false, 100);
    fixture.history.InsertText(L"second", L"second", false, 200);

    CHECK(fixture.controller.PasteHistoryItem(firstId, true, 300) == true);

    const auto page = fixture.controller.LoadHistoryPage({0, 10, L""});
    REQUIRE(page.items.size() == 2);
    CHECK(page.items[0].id == firstId);
    CHECK(fixture.writtenTexts == std::vector<std::wstring>{L"first"});
    CHECK(fixture.pasteInvocations == 1);
}

TEST_CASE("clipboard controller pastes a favorite item via paste service") {
    ControllerFixture fixture;
    fixture.favorites.InsertText(L"fav-1", L"Address", L"Shipping", L"123 Main", L"All", 100);

    CHECK(fixture.controller.PasteFavoriteItem(L"fav-1") == true);
    CHECK(fixture.writtenTexts == std::vector<std::wstring>{L"123 Main"});
    CHECK(fixture.pasteInvocations == 1);
}

TEST_CASE("clipboard controller toggles a favorite from history and reports the current state") {
    ControllerFixture fixture;
    const auto historyId = fixture.history.InsertText(L"hello", L"hello", false, 100);

    const auto added = fixture.controller.ToggleFavoriteFromHistory(historyId, 200);
    const auto removed = fixture.controller.ToggleFavoriteFromHistory(historyId, 300);

    CHECK(added.isFavorite == true);
    REQUIRE(added.favorite.has_value());
    CHECK(added.favorite->title == L"hello");
    CHECK(added.favorite->textContent == L"hello");
    CHECK(removed.isFavorite == false);
    CHECK(removed.favorite.has_value() == false);
    CHECK(fixture.favorites.SearchPage(0, 10, L"hello").empty());
}

TEST_CASE("clipboard controller toggles pinned state on a history item and returns the refreshed row") {
    ControllerFixture fixture;
    fixture.history.InsertText(L"alpha", L"alpha", false, 100);
    const auto historyId = fixture.history.InsertText(L"beta", L"beta", false, 200);

    const auto pinned = fixture.controller.TogglePinnedHistoryItem(historyId, 300);

    REQUIRE(pinned.has_value());
    CHECK(pinned->id == historyId);
    CHECK(pinned->pinned == true);

    auto rawPinnedStatement = fixture.db->Prepare(L"SELECT is_pinned FROM history_items WHERE id = ?");
    rawPinnedStatement.Bind(1, historyId);
    REQUIRE(rawPinnedStatement.Step() == true);
    CHECK(rawPinnedStatement.ColumnInt(0) == 1);

    const auto afterPinned = fixture.controller.LoadHistoryPage({0, 10, L""});
    REQUIRE(afterPinned.items.size() == 2);
    CHECK(afterPinned.items[0].id == historyId);
    CHECK(afterPinned.items[0].pinned == true);

    const auto unpinned = fixture.controller.TogglePinnedHistoryItem(historyId, 400);

    REQUIRE(unpinned.has_value());
    CHECK(unpinned->id == historyId);
    CHECK(unpinned->pinned == false);

    const auto afterUnpinned = fixture.controller.LoadHistoryPage({0, 10, L""});
    REQUIRE(afterUnpinned.items.size() == 2);
    CHECK(afterUnpinned.items[0].id == historyId);
    CHECK(afterUnpinned.items[0].pinned == false);
}

TEST_CASE("clipboard controller pin toggle preserves full row and ordering") {
    ControllerFixture fixture;
    const std::wstring body(100000, L'x');
    const auto id = fixture.history.InsertText(body, L"ignored", false, 100);
    const auto other = fixture.history.InsertText(L"other", L"other", false, 200);
    CHECK_FALSE(fixture.controller.TogglePinnedHistoryItem(-1, 300).has_value());

    const auto pinned = fixture.controller.TogglePinnedHistoryItem(id, 300);
    REQUIRE(pinned);
    CHECK(pinned->pinned);
    CHECK(pinned->textContent == body);
    CHECK(pinned->createdAt == 100);
    CHECK(pinned->orderRank == 300);
    CHECK(pinned->updatedAt == 300);
    auto page = fixture.controller.LoadHistoryPage({0, 10, L""});
    REQUIRE(page.items.size() == 2);
    CHECK(page.items[0].id == id);

    const auto unpinned = fixture.controller.TogglePinnedHistoryItem(id, 150);
    REQUIRE(unpinned);
    CHECK_FALSE(unpinned->pinned);
    CHECK(unpinned->textContent == body);
    CHECK(unpinned->createdAt == 100);
    CHECK(unpinned->orderRank == 150);
    CHECK(unpinned->updatedAt == 150);
    page = fixture.controller.LoadHistoryPage({0, 10, L""});
    REQUIRE(page.items.size() == 2);
    CHECK(page.items[0].id == other);
}

TEST_CASE("clipboard controller pin toggle matches stored integer interpretation") {
    ControllerFixture fixture;
    const auto id = fixture.history.InsertText(L"body", L"body", false, 100);
    for (const auto value : {"2", "-1", "4294967296", "'nonnumeric'", "0.5"}) {
        const auto sql = std::string("UPDATE history_items SET is_pinned = ") + value;
        fixture.db->Execute(sql.c_str());
        const auto before = fixture.history.GetById(id);
        REQUIRE(before);
        const auto after = fixture.controller.TogglePinnedHistoryItem(id, 200);
        REQUIRE(after);
        CHECK(after->pinned == !before->pinned);
    }
}

TEST_CASE("clipboard controller pin toggle handles ignored and aborted updates and caller transactions") {
    ControllerFixture fixture;
    const auto id = fixture.history.InsertText(L"body", L"body", false, 100);
    SUBCASE("ignored update returns no row") {
        fixture.db->Execute("CREATE TRIGGER block_pin BEFORE UPDATE ON history_items BEGIN SELECT RAISE(IGNORE); END;");
        CHECK_FALSE(fixture.controller.TogglePinnedHistoryItem(id, 200).has_value());
        const auto row = fixture.history.GetById(id);
        REQUIRE(row);
        CHECK_FALSE(row->pinned);
        CHECK(row->updatedAt == 100);
    }
    SUBCASE("aborted update propagates and leaves caller transaction usable") {
        fixture.db->Execute("CREATE TRIGGER block_pin BEFORE UPDATE ON history_items BEGIN SELECT RAISE(ABORT, 'blocked'); END;");
        fixture.db->Execute("BEGIN");
        CHECK_THROWS_AS(fixture.controller.TogglePinnedHistoryItem(id, 200), std::runtime_error);
        CHECK_FALSE(fixture.db->IsAutocommit());
        fixture.db->Execute("ROLLBACK");
        const auto row = fixture.history.GetById(id);
        REQUIRE(row);
        CHECK_FALSE(row->pinned);
        CHECK(row->updatedAt == 100);
    }
    SUBCASE("caller rollback undoes the toggle") {
        fixture.db->Execute("BEGIN");
        const auto row = fixture.controller.TogglePinnedHistoryItem(id, 200);
        REQUIRE(row);
        CHECK(row->pinned);
        CHECK_FALSE(fixture.db->IsAutocommit());
        fixture.db->Execute("ROLLBACK");
        const auto restored = fixture.history.GetById(id);
        REQUIRE(restored);
        CHECK_FALSE(restored->pinned);
        CHECK(restored->orderRank == 100);
        CHECK(restored->updatedAt == 100);
    }
    SUBCASE("readback includes trigger changes") {
        fixture.db->Execute("CREATE TRIGGER change_source AFTER UPDATE OF is_pinned ON history_items "
                            "BEGIN UPDATE history_items SET source_app = 'trigger' WHERE id = NEW.id; END;");
        const auto row = fixture.controller.TogglePinnedHistoryItem(id, 200);
        REQUIRE(row);
        CHECK(row->sourceApp == L"trigger");
    }
}

TEST_CASE("clipboard controller updates favorite title note and text and returns the refreshed favorite") {
    ControllerFixture fixture;
    const auto historyId = fixture.history.InsertText(L"hello", L"hello", false, 100);
    const auto added = fixture.controller.ToggleFavoriteFromHistory(historyId, 200);
    REQUIRE(added.favorite.has_value());

    const auto updated =
        fixture.controller.UpdateFavoriteTitleAndNote(
            added.favorite->id,
            L"Login code",
            L"Bank OTP",
            std::wstring(L"654321"));

    REQUIRE(updated.has_value());
    CHECK(updated->id == added.favorite->id);
    CHECK(updated->title == L"Login code");
    CHECK(updated->note == L"Bank OTP");
    CHECK(updated->textContent == L"654321");

    const auto stored = fixture.favorites.GetById(added.favorite->id);
    REQUIRE(stored.has_value());
    CHECK(stored->title == L"Login code");
    CHECK(stored->note == L"Bank OTP");
    CHECK(stored->textContent == L"654321");
}

TEST_CASE("clipboard controller reports only the first deletion of a history item or favorite") {
    ControllerFixture fixture;
    const auto id = fixture.history.InsertText(L"body", L"body", false, 100);
    fixture.favorites.InsertText(L"fav", L"title", L"note", L"body", L"group", 100);

    CHECK(fixture.controller.DeleteHistoryItem(id));
    CHECK_FALSE(fixture.controller.DeleteHistoryItem(id));
    CHECK(fixture.controller.DeleteFavoriteItem(L"fav"));
    CHECK_FALSE(fixture.controller.DeleteFavoriteItem(L"fav"));
}

TEST_CASE("clipboard controller distinguishes ignored mutations from aborted mutations") {
    ControllerFixture fixture;
    const auto id = fixture.history.InsertText(L"body", L"body", false, 100);
    fixture.favorites.InsertText(L"fav", L"title", L"note", L"body", L"group", 100);

    SUBCASE("ignored rows are not hits") {
        fixture.db->Execute(
            "CREATE TRIGGER h BEFORE DELETE ON history_items BEGIN SELECT RAISE(IGNORE); END;"
            "CREATE TRIGGER f BEFORE DELETE ON favorites BEGIN SELECT RAISE(IGNORE); END;"
            "CREATE TRIGGER u BEFORE UPDATE ON favorites BEGIN SELECT RAISE(IGNORE); END;");
        CHECK_FALSE(fixture.controller.DeleteHistoryItem(id));
        CHECK_FALSE(fixture.controller.DeleteFavoriteItem(L"fav"));
        CHECK_FALSE(fixture.controller.UpdateFavoriteTitleAndNote(L"fav", L"new", L"note").has_value());
    }

    SUBCASE("aborted statements propagate SQLite errors") {
        fixture.db->Execute(
            "CREATE TRIGGER h BEFORE DELETE ON history_items BEGIN SELECT RAISE(ABORT, 'blocked'); END;"
            "CREATE TRIGGER f BEFORE DELETE ON favorites BEGIN SELECT RAISE(ABORT, 'blocked'); END;"
            "CREATE TRIGGER u BEFORE UPDATE ON favorites BEGIN SELECT RAISE(ABORT, 'blocked'); END;");
        CHECK_THROWS_AS(fixture.controller.DeleteHistoryItem(id), std::runtime_error);
        CHECK_THROWS_AS(fixture.controller.DeleteFavoriteItem(L"fav"), std::runtime_error);
        CHECK_THROWS_AS(fixture.controller.UpdateFavoriteTitleAndNote(L"fav", L"new", L"note"), std::runtime_error);
    }
}

TEST_CASE("clipboard controller favorite edits distinguish omitted and empty values and rebuild search terms") {
    ControllerFixture fixture;
    CHECK_FALSE(fixture.controller.UpdateFavoriteTitleAndNote(L"missing", L"title", L"note").has_value());
    CHECK_FALSE(fixture.controller.UpdateFavoriteTitleAndNote(L"missing", L"title", L"note", L"body").has_value());
    fixture.favorites.InsertText(L"fav", L"old", L"old note", L"body", L"group", 100);

    const auto checkTerms = [&](const std::wstring& body) {
        auto terms = fixture.db->Prepare(L"SELECT search_terms FROM favorites WHERE id = 'fav'");
        REQUIRE(terms.Step());
        CHECK(terms.ColumnText(0) == winclipboardx::SearchNormalizer::BuildCombinedIndexTerms(L"title", L"note", body));
    };
    const auto kept = fixture.controller.UpdateFavoriteTitleAndNote(L"fav", L"title", L"note");
    REQUIRE(kept.has_value());
    CHECK(kept->textContent == L"body");
    CHECK(kept->groupName == L"group");
    CHECK(kept->createdAt == 100);
    checkTerms(L"body");

    const auto cleared = fixture.controller.UpdateFavoriteTitleAndNote(L"fav", L"title", L"note", L"", L"");
    REQUIRE(cleared.has_value());
    CHECK(cleared->textContent.empty());
    CHECK(cleared->groupName.empty());
    checkTerms(L"");

    fixture.db->Execute("UPDATE favorites SET text_content = NULL WHERE id = 'fav'");
    REQUIRE(fixture.controller.UpdateFavoriteTitleAndNote(L"fav", L"title", L"note").has_value());
    auto stored = fixture.db->Prepare(L"SELECT text_content = '' FROM favorites WHERE id = 'fav'");
    REQUIRE(stored.Step());
    CHECK(stored.ColumnInt(0) == 1);
}
