#include <doctest/doctest.h>

#include "core/SearchNormalizer.h"
#include "storage/Database.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryRepository.h"
#include "storage/DataMaintenance.h"
#include "storage/Schema.h"
#include "LegacySchemaFixture.h"
#include "ui/FavoriteEditDialog.h"

TEST_CASE("favorite repository updates title note and text while keeping editable fields searchable") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::FavoritesRepository favorites(*db);

    favorites.InsertText(L"fav-1", L"常用验证码", L"银行卡短信", L"123456", L"全部", 10);
    favorites.UpdateTitleAndNote(L"fav-1", L"登录码", L"银行验证码", std::wstring(L"654321"));

    const auto byTitle = favorites.SearchPage(0, 10, L"登录");
    const auto byNote = favorites.SearchPage(0, 10, L"银行");
    const auto byText = favorites.SearchPage(0, 10, L"654321");
    const auto favorite = favorites.GetById(L"fav-1");

    REQUIRE(favorite.has_value());
    CHECK(favorite->title == L"登录码");
    CHECK(favorite->note == L"银行验证码");
    CHECK(favorite->textContent == L"654321");

    REQUIRE(byTitle.size() == 1);
    CHECK(byTitle[0].id == L"fav-1");
    REQUIRE(byNote.size() == 1);
    CHECK(byNote[0].id == L"fav-1");
    REQUIRE(byText.size() == 1);
    CHECK(byText[0].id == L"fav-1");
}

TEST_CASE("favorite pins precede both sort modes and do not survive deletion") {
    using namespace winclipboardx;
    auto db = Database::OpenInMemory();
    FavoritesRepository favorites(*db);
    favorites.InsertText(L"old", L"clip", L"", L"", L"Group", 10);
    favorites.InsertText(L"new", L"clip", L"", L"", L"Group", 20);
    favorites.IncrementPasteCount(L"new", 30);
    REQUIRE(favorites.SetPinned(L"old", true));
    FavoritesRepository reader(*db);
    for (const auto mode : {FavoriteSortMode::RecentUpdated, FavoriteSortMode::RecentlyUsed}) {
        const auto page = reader.SearchPage(0, 1, L"clip", L"Group", mode);
        REQUIRE(page.size() == 1);
        CHECK(page[0].id == L"old");
        CHECK(page[0].pinned);
    }
    REQUIRE(favorites.SetPinned(L"old", false));
    REQUIRE(reader.SearchPage(0, 1, L"").front().id == L"new");
    REQUIRE(favorites.SetPinned(L"old", true));
    REQUIRE(favorites.DeleteById(L"old"));
    favorites.InsertText(L"old", L"replacement", L"", L"", L"", 40);
    CHECK_FALSE(reader.GetById(L"old")->pinned);
}

TEST_CASE("toggle favorite copies history text into favorites and removes it on the next toggle") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::FavoritesRepository favorites(*db);

    const auto historyId = history.InsertText(L"hello", L"hello", false, 100);

    favorites.ToggleFromHistory(history, historyId, 200);

    const auto firstPage = favorites.SearchPage(0, 10, L"hello");
    REQUIRE(firstPage.size() == 1);
    CHECK(firstPage[0].title == L"hello");
    CHECK(firstPage[0].textContent == L"hello");

    const auto favoriteId = firstPage[0].id;
    {
        auto terms = db->Prepare(L"SELECT search_terms FROM favorites WHERE id = ?");
        terms.Bind(1, favoriteId);
        REQUIRE(terms.Step());
        CHECK(terms.ColumnText(0) == winclipboardx::SearchNormalizer::BuildCombinedIndexTerms(L"hello", L"", L"hello"));
    }
    const auto stored = favorites.GetById(favoriteId);
    REQUIRE(stored.has_value());
    CHECK(stored->sourceHistoryId == historyId);

    favorites.ToggleFromHistory(history, historyId, 300);

    CHECK(favorites.GetById(favoriteId).has_value() == false);
    CHECK(favorites.SearchPage(0, 10, L"hello").empty());
}

TEST_CASE("toggle favorite keeps image paths without indexing a text body") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::FavoritesRepository favorites(*db);
    const auto id = history.InsertImage(L"image.png", L"thumb.png", L"image-key", false, 100);
    db->Execute("UPDATE history_items SET text_content = 'not image content'");

    favorites.ToggleFromHistory(history, id, 200);

    const auto image = favorites.GetBySourceHistoryId(id);
    REQUIRE(image);
    CHECK(image->kind == winclipboardx::ItemKind::Image);
    CHECK(image->title.empty());
    CHECK(image->note.empty());
    CHECK(image->imageRelPath == L"image.png");
    CHECK(image->thumbRelPath == L"thumb.png");
    auto row = db->Prepare(L"SELECT text_content IS NULL, search_terms FROM favorites WHERE id = ?");
    row.Bind(1, image->id);
    REQUIRE(row.Step());
    CHECK(row.ColumnInt(0) == 1);
    CHECK(row.ColumnText(1) == winclipboardx::SearchNormalizer::BuildCombinedIndexTerms(L"", L"", L""));
}

TEST_CASE("toggle favorite removes duplicate sources in canonical then updated then id order") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::FavoritesRepository favorites(*db);
    const auto id = history.InsertText(L"body", L"", false, 100);
    favorites.ToggleFromHistory(history, id, 200);
    const auto canonical = L"history-" + std::to_wstring(id);
    favorites.InsertText(L"a-older", L"", L"", L"", L"", 300);
    favorites.InsertText(L"c-newer", L"", L"", L"", L"", 400);
    favorites.InsertText(L"b-newer", L"", L"", L"", L"", 400);
    auto link = db->Prepare(L"UPDATE favorites SET source_history_id = ? WHERE source_history_id IS NULL");
    link.Bind(1, id);
    link.Execute();

    for (const auto* expected : {canonical.c_str(), L"b-newer", L"c-newer", L"a-older"}) {
        const auto chosen = favorites.GetBySourceHistoryId(id);
        REQUIRE(chosen);
        REQUIRE(chosen->id == expected);
        favorites.ToggleFromHistory(history, id, 500);
        CHECK_FALSE(favorites.GetById(expected));
    }
    CHECK_FALSE(favorites.GetBySourceHistoryId(id));
}

TEST_CASE("toggle favorite ignores missing history rows") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::FavoritesRepository favorites(*db);

    favorites.ToggleFromHistory(history, 999, 200);

    CHECK(favorites.SearchPage(0, 10, L"").empty());

    favorites.InsertText(L"saved", L"", L"", L"saved body", L"", 100);
    db->Execute("UPDATE favorites SET source_history_id = 999 WHERE id = 'saved'");
    favorites.ToggleFromHistory(history, 999, 300);
    const auto saved = favorites.GetBySourceHistoryId(999);
    REQUIRE(saved);
    CHECK(saved->id == L"saved");
    CHECK(saved->textContent == L"saved body");
}

TEST_CASE("reusing a deleted history id preserves its existing favorite") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::FavoritesRepository favorites(*db);
    const auto oldId = history.InsertText(L"old body", L"", false, 100);
    favorites.ToggleFromHistory(history, oldId, 200);
    const auto oldFavoriteId = favorites.GetBySourceHistoryId(oldId)->id;
    favorites.UpdateTitleAndNote(oldFavoriteId, L"saved title", L"saved note", L"edited old body", L"saved group");

    SUBCASE("deleting one history row") { history.DeleteById(oldId); }
    SUBCASE("clearing all history") {
        REQUIRE(winclipboardx::DataMaintenanceService(*db).ClearHistory(winclipboardx::HistoryClearScope::All).success);
    }
    SUBCASE("clearing text history") {
        REQUIRE(winclipboardx::DataMaintenanceService(*db).ClearHistory(winclipboardx::HistoryClearScope::TextOnly).success);
    }
    REQUIRE(favorites.GetById(oldFavoriteId));
    CHECK_FALSE(favorites.GetById(oldFavoriteId)->sourceHistoryId);
    favorites.ToggleFromHistory(history, oldId, 250);
    CHECK(favorites.GetById(oldFavoriteId).has_value());

    const auto reusedId = history.InsertText(L"new unrelated body", L"", false, 300);
    REQUIRE(reusedId == oldId);
    favorites.ToggleFromHistory(history, reusedId, 400);
    const auto newFavorite = favorites.GetBySourceHistoryId(reusedId);
    REQUIRE(newFavorite);
    CHECK(newFavorite->id != oldFavoriteId);
    CHECK(newFavorite->textContent == L"new unrelated body");
    CHECK(favorites.SearchPage(0, 10, L"").totalCount == 2);
    const auto oldFavorite = favorites.GetById(oldFavoriteId);
    REQUIRE(oldFavorite);
    CHECK(oldFavorite->title == L"saved title");
    CHECK(oldFavorite->note == L"saved note");
    CHECK(oldFavorite->textContent == L"edited old body");
    CHECK(oldFavorite->groupName == L"saved group");
    favorites.ToggleFromHistory(history, reusedId, 500);
    CHECK_FALSE(favorites.GetBySourceHistoryId(reusedId));
    CHECK(favorites.GetById(oldFavoriteId).has_value());
}

TEST_CASE("schema v4 disconnects dangling favorite sources without changing saved content") {
    auto db = winclipboardx::Database::OpenInMemory({winclipboardx::DatabaseOpenMode::ReadWriteCreate, false});
    winclipboardx::test::CreateLegacyV5Fixture(*db);
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::FavoritesRepository favorites(*db);
    const auto id = history.InsertText(L"legacy body", L"", false, 100);
    favorites.ToggleFromHistory(history, id, 200);
    const auto favoriteId = favorites.GetBySourceHistoryId(id)->id;
    db->Execute("DROP TRIGGER history_favorite_source_ad");
    db->Execute("PRAGMA user_version=3");
    history.DeleteById(id);
    REQUIRE(favorites.GetById(favoriteId)->sourceHistoryId == id);
    winclipboardx::EnsureSchema(*db);
    const auto favorite = favorites.GetById(favoriteId);
    REQUIRE(favorite);
    CHECK_FALSE(favorite->sourceHistoryId);
    CHECK(favorite->textContent == L"legacy body");
    const auto nextId = history.InsertText(L"new body", L"", false, 300);
    favorites.ToggleFromHistory(history, nextId, 400);
    CHECK(favorites.SearchPage(0, 10, L"").totalCount == 2);
}

TEST_CASE("favorite toggles honor the callers transaction and deletion rollback") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::FavoritesRepository favorites(*db);
    const auto id = history.InsertText(L"body", L"", false, 100);
    db->Execute("BEGIN IMMEDIATE");
    favorites.ToggleFromHistory(history, id, 200);
    REQUIRE(favorites.GetBySourceHistoryId(id));
    db->Execute("ROLLBACK");
    CHECK_FALSE(favorites.GetBySourceHistoryId(id));
    favorites.ToggleFromHistory(history, id, 300);
    db->Execute("BEGIN IMMEDIATE");
    history.DeleteById(id);
    CHECK_FALSE(favorites.GetBySourceHistoryId(id));
    db->Execute("ROLLBACK");
    CHECK(favorites.GetBySourceHistoryId(id).has_value());
}

TEST_CASE("favorite edit dialog records modal intent without launching a native window") {
    winclipboardx::FavoriteEditDialog dialog;
    const auto ownerWindow = reinterpret_cast<HWND>(0x2026);

    const auto result = dialog.ShowModal(ownerWindow, L"Original title", L"Original note", L"Original body");

    CHECK(result.has_value() == false);
    CHECK(dialog.HasIntent() == true);
    CHECK(dialog.LastIntent().ownerWindow == ownerWindow);
    CHECK(dialog.LastIntent().initialState.title == L"Original title");
    CHECK(dialog.LastIntent().initialState.note == L"Original note");
    CHECK(dialog.LastIntent().initialState.textContent == L"Original body");
}

TEST_CASE("favorite edit dialog returns accepted presenter edits") {
    bool presenterCalled = false;
    const auto ownerWindow = reinterpret_cast<HWND>(0x2030);

    winclipboardx::FavoriteEditDialog dialog(
        [&presenterCalled, ownerWindow](const winclipboardx::FavoriteEditDialogIntent& intent,
                                        winclipboardx::FavoriteEditDialogState& state) {
            presenterCalled = true;
            CHECK(intent.ownerWindow == ownerWindow);
            CHECK(intent.initialState.title == L"Before");
            CHECK(intent.initialState.note == L"Keep me");
            CHECK(intent.initialState.textContent == L"Before body");
            state.title = L"After";
            state.note = L"Edited";
            state.textContent = L"After body";
            return true;
        });

    const auto result = dialog.ShowModal(ownerWindow, L"Before", L"Keep me", L"Before body");

    REQUIRE(result.has_value());
    CHECK(presenterCalled == true);
    CHECK(result->title == L"After");
    CHECK(result->note == L"Edited");
    CHECK(result->textContent == L"After body");
}
