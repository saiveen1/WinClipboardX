#include <doctest/doctest.h>
#include "storage/DataMaintenance.h"
#include "storage/HistoryRepository.h"
#include "storage/FavoritesRepository.h"
#include <stdexcept>

using namespace winclipboardx;
namespace {
long long ScalarDedup(Database& db, const wchar_t* sql) {
    auto statement = db.Prepare(sql);
    REQUIRE(statement.Step());
    return statement.ColumnInt64(0);
}
}

TEST_CASE("exact history merge preserves unique bodies metadata provenance and favorite edits") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    FavoritesRepository favorites(*db);
    const auto first = history.InsertText(L"same body 糖果", L"", true, 100);
    const auto second = history.InsertText(L"same body 糖果", L"", false, 200);
    const auto different = history.InsertText(L"same body 糖果\n", L"", false, 300);
    const auto collision = history.InsertText(L"different content", L"", false, 400);
    const auto image = history.InsertImage(L"original.png", L"thumbnail.png", L"image", false, 500);
    auto update = db->Prepare(L"UPDATE history_items SET paste_count=3,imported_legacy_id=77,imported_legacy_uuid='uuid-old',source_app='Old source' WHERE id=?");
    update.Bind(1, second); update.Execute();
    db->Execute("UPDATE history_items SET paste_count=2 WHERE is_pinned=1");
    auto spoof = db->Prepare(L"UPDATE history_items SET dedup_key=(SELECT dedup_key FROM history_items WHERE id=?) WHERE id=?");
    spoof.Bind(1,first);spoof.Bind(2,collision);spoof.Execute();
    favorites.ToggleFromHistory(history, second, 250);
    const auto favoriteId = L"history-" + std::to_wstring(second);
    favorites.UpdateTitleAndNote(favoriteId,L"Custom title",L"Personal note",L"custom favorite body",L"Custom group");
    const auto result = DataMaintenanceService(*db).MergeExactTextHistory();
    CHECK(result.removedRows == 1);
    CHECK(result.mergedGroups == 1);
    CHECK(result.relinkedFavorites == 1);
    REQUIRE(history.GetById(first));
    CHECK_FALSE(history.GetById(second));
    CHECK(history.GetById(first)->pinned);
    CHECK(history.GetById(first)->pasteCount == 5);
    CHECK(history.GetById(first)->createdAt == 100);
    CHECK(history.GetById(first)->updatedAt == 200);
    CHECK(history.GetById(first)->sourceApp.empty());
    {
        auto provenance = db->Prepare(L"SELECT source_app FROM history_duplicate_origins");
        REQUIRE(provenance.Step());
        CHECK(provenance.ColumnText(0) == L"Old source");
    }
    CHECK(history.GetById(different)->textContent == L"same body 糖果\n");
    CHECK(history.GetById(collision)->textContent == L"different content");
    CHECK(history.GetById(image)->kind == ItemKind::Image);
    REQUIRE(favorites.GetById(favoriteId));
    CHECK(favorites.GetById(favoriteId)->sourceHistoryId == first);
    CHECK(favorites.GetById(favoriteId)->title == L"Custom title");
    CHECK(favorites.GetById(favoriteId)->note == L"Personal note");
    CHECK(favorites.GetById(favoriteId)->textContent == L"custom favorite body");
    CHECK(favorites.GetById(favoriteId)->groupName == L"Custom group");
    CHECK(favorites.GetBySourceHistoryId(first)->id == favoriteId);
    CHECK(ScalarDedup(*db,L"SELECT imported_legacy_id FROM history_duplicate_origins") == 77);
    CHECK(ScalarDedup(*db,L"SELECT paste_count FROM history_duplicate_origins") == 3);
    CHECK(DataMaintenanceService(*db).MergeExactTextHistory().removedRows == 0);
    CHECK(history.GetById(first)->pasteCount == 5);
    CHECK(history.ListPage(0,50,L"糖果").totalCount == 2);
    favorites.ToggleFromHistory(history, first, 600);
    CHECK_FALSE(favorites.GetById(favoriteId));
    history.DeleteById(first);
    CHECK(ScalarDedup(*db,L"SELECT count(*) FROM history_duplicate_origins") == 0);
}

TEST_CASE("text duplicate maintenance rolls back metadata and links when deletion fails") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    history.InsertText(L"same",L"",false,100);
    history.InsertText(L"same",L"",false,200);
    db->Execute("CREATE TRIGGER deny_dedup_delete BEFORE DELETE ON history_items BEGIN SELECT RAISE(ABORT,'test failure'); END");
    CHECK_THROWS(DataMaintenanceService(*db).MergeExactTextHistory());
    CHECK(db->IsAutocommit());
    CHECK(history.ListPage(0,10,L"").totalCount == 2);
    CHECK(ScalarDedup(*db,L"SELECT count(*) FROM sqlite_master WHERE name='history_duplicate_origins'") == 0);
    db->Execute("DROP TRIGGER deny_dedup_delete");
    CHECK(DataMaintenanceService(*db).MergeExactTextHistory().removedRows == 1);
}

TEST_CASE("text dedup maintenance cancellation leaves history untouched") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    history.InsertText(L"same",L"",false,100);
    history.InsertText(L"same",L"",false,200);
    db->SetCancellationCheck([] { return true; });
    CHECK_THROWS(DataMaintenanceService(*db).MergeExactTextHistory());
    db->SetCancellationCheck({});
    CHECK(history.ListPage(0,10,L"").totalCount == 2);
    CHECK(db->IsAutocommit());
}
