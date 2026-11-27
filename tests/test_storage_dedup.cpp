#include <doctest/doctest.h>

#include "LegacySchemaFixture.h"
#include "core/ContentFingerprint.h"
#include "storage/Database.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryRepository.h"
#include "storage/Schema.h"

#include <string>
#include <stdexcept>
#include <vector>

using namespace winclipboardx;

namespace {
long long ReadScalar(const Database& db, const std::wstring& sql) {
    auto statement = db.Prepare(sql);
    if (!statement.Step()) throw std::runtime_error("Missing scalar result");
    return statement.ColumnInt64(0);
}
}

TEST_CASE("history text keys are bounded exact fingerprints independent of caller keys") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    const auto id = history.InsertText(std::wstring(100000, L'糖'), L"arbitrary legacy key", false, 1);
    const auto stored = history.GetById(id);
    REQUIRE(stored);
    CHECK(stored->dedupKey == ContentFingerprint::ForText(stored->textContent));
    CHECK(stored->dedupKey.size() == 76);
    const auto same = history.InsertText(stored->textContent, L"other key", false, 2);
    CHECK(same != id);
    CHECK(history.ListPage(0, 10, L"").totalCount == 2);
    CHECK(history.GetById(same)->dedupKey == stored->dedupKey);
}

TEST_CASE("exact text lookup distinguishes whitespace case newlines Unicode and embedded NUL") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    const std::vector<std::wstring> texts{
        L"Sugar", L"sugar", L" Sugar", L"Sugar ", L"Su gar", L"Su  gar", L"Su\tgar",
        L"Su\ngar", L"Su\r\ngar", L"Ｓｕｇａｒ", L"é", L"e\u0301",
        std::wstring(L"Sugar\0a", 7), std::wstring(L"Sugar\0b", 7), L"糖果", L"糖 果",
    };
    std::vector<long long> ids;
    for (size_t index = 0; index < texts.size(); ++index) {
        ids.push_back(history.InsertText(texts[index], L"same caller key", false, static_cast<long long>(index)));
    }
    for (size_t index = 0; index < texts.size(); ++index) {
        const auto found = history.FindExactText(texts[index]);
        REQUIRE(found);
        CHECK(found->id == ids[index]);
        CHECK(found->textContent == texts[index]);
    }
    CHECK_FALSE(history.FindExactText(L"SUGAR"));
    CHECK_FALSE(history.FindExactText(L"Sugar\n"));
}

TEST_CASE("fingerprint candidates require binary original text confirmation") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    const auto wrong = history.InsertText(L"other text", L"", true, 100);
    auto poison = db->Prepare(L"UPDATE history_items SET dedup_key=? WHERE id=?");
    poison.Bind(1, ContentFingerprint::ForText(L"target"));
    poison.Bind(2, wrong);
    poison.Execute();
    CHECK_FALSE(history.FindExactText(L"target"));
    const auto target = history.InsertText(L"target", L"", false, 1);
    REQUIRE(history.FindExactText(L"target"));
    CHECK(history.FindExactText(L"target")->id == target);
}

TEST_CASE("recaptured exact text retains pin counts provenance identity and favorite references") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    FavoritesRepository favorites(*db);
    const auto id = history.InsertText(L"糖果", L"", true, 1);
    history.IncrementPasteCount(id, 2);
    db->Execute("UPDATE history_items SET imported_legacy_id=77, imported_legacy_uuid='legacy-uuid',"
        " source_app='source.exe',legacy_content_type='plain' WHERE item_kind='text'");
    favorites.ToggleFromHistory(history, id, 3);
    const auto before = ReadScalar(*db, L"SELECT total_changes()");
    history.RefreshCapturedText(id, 100);
    CHECK(ReadScalar(*db, L"SELECT total_changes()") == before + 1);
    const auto stored = history.GetById(id);
    REQUIRE(stored);
    CHECK(stored->pinned);
    CHECK(stored->pasteCount == 1);
    CHECK(stored->createdAt == 1);
    CHECK(stored->updatedAt == 100);
    CHECK(stored->orderRank == 100);
    CHECK(stored->importedLegacyId == 77);
    CHECK(stored->importedLegacyUuid == L"legacy-uuid");
    CHECK(stored->sourceApp == L"source.exe");
    CHECK(stored->legacyContentType == L"plain");
    CHECK(history.ListPage(0, 10, L"").size() == 1);
    const auto favorite = favorites.SearchPage(0, 10, L"");
    REQUIRE(favorite.size() == 1);
    CHECK(favorite.front().sourceHistoryId == id);
}

TEST_CASE("exact text lookup prefers pinned then recently updated then newest identity") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    const auto pinned = history.InsertText(L"same", L"", true, 1);
    const auto recent = history.InsertText(L"same", L"", false, 20);
    const auto newest = history.InsertText(L"same", L"", false, 20);
    REQUIRE(history.FindExactText(L"same"));
    CHECK(history.FindExactText(L"same")->id == pinned);
    history.DeleteById(pinned);
    CHECK(history.FindExactText(L"same")->id == newest);
    history.RefreshCapturedText(recent, 30);
    CHECK(history.FindExactText(L"same")->id == recent);
}

TEST_CASE("exact text candidates use the small partial hash index") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    history.InsertText(L"same first line\nactual sugar content", L"", false, 1);
    history.InsertText(L"same first line\nentirely different content", L"", false, 2);
    const auto first = history.FindExactText(L"same first line\nactual sugar content");
    const auto second = history.FindExactText(L"same first line\nentirely different content");
    REQUIRE(first);
    REQUIRE(second);
    CHECK(first->id != second->id);
    auto plan = db->Prepare(
        L"EXPLAIN QUERY PLAN SELECT id FROM history_items "
        L"WHERE item_kind='text' AND dedup_key=? AND text_content=? COLLATE BINARY "
        L"ORDER BY is_pinned DESC,updated_at DESC,id DESC LIMIT 1");
    plan.Bind(1, ContentFingerprint::ForText(first->textContent));
    plan.Bind(2, first->textContent);
    bool usesHashIndex = false;
    while (plan.Step()) {
        usesHashIndex = usesHashIndex || plan.ColumnText(3).find(L"idx_history_text_dedup") != std::wstring::npos;
    }
    CHECK(usesHashIndex);
}

TEST_CASE("version two fingerprint migration retains duplicate rows and metadata without rebuilding FTS") {
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    test::CreateLegacyV5Fixture(*db);
    HistoryRepository history(*db);
    FavoritesRepository favorites(*db);
    const auto first = history.InsertText(L"Sugar", L"", true, 1);
    const auto second = history.InsertText(L"Sugar", L"", false, 2);
    const auto embedded = history.InsertText(std::wstring(L"a\0b", 3), L"", false, 3);
    const auto image = history.InsertImage(L"same.png", L"thumb.png", L"image:original-key", false, 4);
    favorites.ToggleFromHistory(history, first, 5);
    db->Execute("UPDATE history_items SET dedup_key='old caller key', imported_legacy_id=id,"
        " imported_legacy_uuid='legacy',paste_count=9 WHERE item_kind='text'");
    db->Execute("DROP INDEX idx_history_text_dedup");
    db->Execute("PRAGMA user_version=2");
    db->Execute("CREATE TABLE migration_audit(kind TEXT NOT NULL)");
    db->Execute("CREATE TRIGGER audit_key AFTER UPDATE OF dedup_key ON history_items "
        "WHEN old.dedup_key IS NOT new.dedup_key BEGIN INSERT INTO migration_audit VALUES('key'); END");
    db->Execute("CREATE TRIGGER audit_terms AFTER UPDATE OF search_terms ON history_items "
        "WHEN old.search_terms IS NOT new.search_terms BEGIN INSERT INTO migration_audit VALUES('terms'); END");
    db->Execute("CREATE TRIGGER audit_delete AFTER DELETE ON history_items BEGIN INSERT INTO migration_audit VALUES('delete'); END");
    db->Execute("CREATE TRIGGER audit_favorite AFTER UPDATE OF source_history_id,title,note,item_kind,image_rel_path,thumb_rel_path,group_name,search_terms,order_rank,paste_count,created_at,updated_at ON favorites "
        "WHEN old.source_history_id IS NOT new.source_history_id OR old.title IS NOT new.title OR old.note IS NOT new.note "
        "OR old.item_kind IS NOT new.item_kind OR old.image_rel_path IS NOT new.image_rel_path OR old.thumb_rel_path IS NOT new.thumb_rel_path "
        "OR old.group_name IS NOT new.group_name OR old.search_terms IS NOT new.search_terms OR old.order_rank IS NOT new.order_rank "
        "OR old.paste_count IS NOT new.paste_count OR old.created_at IS NOT new.created_at OR old.updated_at IS NOT new.updated_at "
        "BEGIN INSERT INTO migration_audit VALUES('favorite'); END");
    EnsureSchema(*db);
    CHECK(ReadScalar(*db, L"SELECT COUNT(*) FROM migration_audit WHERE kind='key'") == 3);
    CHECK(ReadScalar(*db, L"SELECT COUNT(*) FROM migration_audit WHERE kind IN ('terms','delete','favorite')") == 0);
    CHECK(ReadScalar(*db, L"SELECT count(*) FROM sqlite_master WHERE type='trigger' AND tbl_name='favorites' "
                          L"AND name='audit_favorite'") == 1);
    CHECK(ReadScalar(*db, L"PRAGMA user_version") == kCurrentSchemaVersion);
    CHECK(ReadScalar(*db, L"SELECT COUNT(*) FROM history_items") == 4);
    CHECK(history.GetById(first)->dedupKey == ContentFingerprint::ForText(L"Sugar"));
    CHECK(history.GetById(second)->dedupKey == ContentFingerprint::ForText(L"Sugar"));
    CHECK(history.GetById(embedded)->dedupKey == ContentFingerprint::ForText(std::wstring(L"a\0b", 3)));
    CHECK(history.GetById(image)->dedupKey == L"image:original-key");
    CHECK(history.GetById(first)->pinned);
    CHECK(history.GetById(first)->pasteCount == 9);
    CHECK(history.GetById(first)->importedLegacyId == first);
    CHECK(history.GetById(second)->importedLegacyId == second);
    CHECK(history.GetById(first)->importedLegacyUuid == L"legacy");
    CHECK(favorites.SearchPage(0, 10, L"").front().sourceHistoryId == first);
    CHECK(ReadScalar(*db, L"SELECT COUNT(*) FROM history_fts WHERE history_fts MATCH 'sugar'") == 2);
    const auto after = ReadScalar(*db, L"SELECT total_changes()");
    EnsureSchema(*db);
    CHECK(ReadScalar(*db, L"SELECT total_changes()") == after);
}

TEST_CASE("cancelled fingerprint migration preserves old version and keys then retries atomically") {
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    test::CreateLegacyV5Fixture(*db);
    db->Execute(
        "WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<600) "
        "INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'text','synthetic '||x,'legacy key','synthetic',x,x,x FROM n");
    db->Execute("PRAGMA user_version=2");
    int checks = 0;
    db->SetCancellationCheck([&] { return ++checks >= 5; });
    CHECK_THROWS_AS(EnsureSchema(*db), std::runtime_error);
    db->SetCancellationCheck({});
    CHECK(ReadScalar(*db, L"PRAGMA user_version") == 2);
    CHECK(ReadScalar(*db, L"SELECT COUNT(*) FROM history_items WHERE dedup_key='legacy key'") == 600);
    CHECK(db->IsAutocommit());
    CHECK_NOTHROW(EnsureSchema(*db));
    CHECK(ReadScalar(*db, L"PRAGMA user_version") == kCurrentSchemaVersion);
    CHECK(ReadScalar(*db, L"SELECT COUNT(*) FROM history_items WHERE dedup_key='legacy key'") == 0);
}
