#include <doctest/doctest.h>

#include "LegacySchemaFixture.h"
#include "core/ContentFingerprint.h"
#include "core/SearchNormalizer.h"
#include "storage/Database.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryRepository.h"
#include "storage/Schema.h"

#include <string>
#include <stdexcept>
#include <utility>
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

TEST_CASE("history text inserts rebind the full body, index terms, pin and timestamps") {
    using namespace std::string_literals;
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    struct Input { std::wstring body; bool pinned; long long timestamp; };
    const Input inputs[]{
        {L"plain", false, 10},
        {L"\uFEFFsame\0left"s, true, 4'294'967'301LL},
        {L"\uFEFFsame\0right"s, false, 20},
    };
    for (const auto& [body, pinned, timestamp] : inputs) {
        const auto id = history.InsertText(FingerprintedText(body), pinned, timestamp);
        const auto item = history.FindExactText(body);
        REQUIRE(item);
        CHECK(item->id == id);
        CHECK((item->textContent == body));
        CHECK(item->pinned == pinned);
        CHECK(item->orderRank == timestamp);
        CHECK(item->createdAt == timestamp);
        CHECK(item->updatedAt == timestamp);
        auto terms = db->Prepare(L"SELECT search_terms FROM history_items WHERE id=?");
        terms.Bind(1, id);
        REQUIRE(terms.Step());
        CHECK((terms.ColumnText(0) == SearchNormalizer::BuildIndexTerms(body)));
    }
    CHECK(ReadScalar(*db, L"SELECT count(*) FROM history_items") == 3);
}

TEST_CASE("history text inserts honor a new trigger and retry after rollback") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    history.InsertText(L"first", L"", false, 10);
    db->Execute("CREATE TRIGGER reject_text BEFORE INSERT ON history_items "
                "BEGIN SELECT RAISE(ABORT, 'synthetic failure'); END");
    db->Execute("BEGIN IMMEDIATE");
    REQUIRE_THROWS_AS(history.InsertText(L"retry", L"", true, 20), std::runtime_error);
    REQUIRE_FALSE(db->IsAutocommit());
    db->Execute("ROLLBACK");
    db->Execute("DROP TRIGGER reject_text");
    CHECK_FALSE(history.FindExactText(L"retry"));
    db->Execute("BEGIN IMMEDIATE");
    const auto id = history.InsertText(L"retry", L"", false, 30);
    db->Execute("COMMIT");
    const auto item = history.FindExactText(L"retry");
    REQUIRE(item);
    CHECK(item->id == id);
    CHECK_FALSE(item->pinned);
    CHECK(item->createdAt == 30);
    CHECK(ReadScalar(*db, L"SELECT count(*) FROM history_items") == 2);
}

TEST_CASE("history text inserts follow the current connection after database moves") {
    // Exercise all three idle statements before replacing either handle.
    const auto warm = [](Database& connection, const std::wstring& body, long long time) {
        HistoryRepository rows(connection);
        const FingerprintedText content(body);
        const auto id = rows.InsertText(content, false, time);
        REQUIRE(rows.FindExactTextId(content) == id);
        rows.RefreshCapturedText(id, time + 1);
        const auto refreshed = rows.GetById(id);
        REQUIRE(refreshed);
        CHECK(refreshed->updatedAt == time + 1);
    };
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    warm(*db, L"old", 10);
    auto old = db->Clone(); // Keep the original in-memory store observable after replacement.
    REQUIRE(old);

    auto source = Database::OpenInMemory();
    warm(*source, L"source", 20);
    Database moved(std::move(*source));
    source.reset();
    warm(moved, L"moved", 30);
    *db = std::move(moved);
    const std::wstring replacement = L"replacement";
    const auto id = history.InsertText(replacement, L"", true, 40);
    REQUIRE(history.FindExactTextId(FingerprintedText(replacement)) == id);
    history.RefreshCapturedText(id, 41);

    CHECK(history.FindExactText(L"source"));
    CHECK(history.FindExactText(L"moved"));
    const auto item = history.FindExactText(L"replacement");
    REQUIRE(item);
    CHECK(item->id == id);
    CHECK(item->updatedAt == 41);
    CHECK_FALSE(history.FindExactText(L"old"));
    CHECK(ReadScalar(*db, L"SELECT count(*) FROM history_items") == 3);
    CHECK(ReadScalar(*old, L"SELECT count(*) FROM history_items") == 1);
    CHECK_FALSE(HistoryRepository(*old).FindExactText(L"replacement"));
}

TEST_CASE("history text refreshes rebind after inserts and recover from a rejected update") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    const auto first = history.InsertText(L"first", L"", false, 10);
    history.RefreshCapturedText(first, 20);
    const auto second = history.InsertText(L"second", L"", false, 30);
    history.RefreshCapturedText(second, 40);

    const auto checkRows = [&](long long firstTime, long long secondTime) {
        const auto page = history.ListPage(0, 3, L"");
        REQUIRE(page.size() == 2);
        const auto& a = page[firstTime > secondTime ? 0 : 1];
        const auto& b = page[firstTime > secondTime ? 1 : 0];
        CHECK(a.id == first);
        CHECK(a.textContent == L"first");
        CHECK(a.createdAt == 10);
        CHECK(a.orderRank == firstTime);
        CHECK(a.updatedAt == firstTime);
        CHECK(b.id == second);
        CHECK(b.textContent == L"second");
        CHECK(b.createdAt == 30);
        CHECK(b.orderRank == secondTime);
        CHECK(b.updatedAt == secondTime);
    };
    checkRows(20, 40);
    db->Execute("CREATE TRIGGER reject_refresh BEFORE UPDATE OF order_rank ON history_items "
                "BEGIN SELECT RAISE(ABORT, 'synthetic failure'); END");
    REQUIRE_THROWS_AS(history.RefreshCapturedText(first, 50), std::runtime_error);
    checkRows(20, 40);
    db->Execute("DROP TRIGGER reject_refresh");
    history.RefreshCapturedText(first, 4'294'967'301LL);
    checkRows(4'294'967'301LL, 40);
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
        CHECK(history.FindExactTextId(FingerprintedText(texts[index])) == ids[index]);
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

TEST_CASE("exact text ID lookup verifies packed collisions and orders multiple candidates") {
    for (size_t length : {4096u, 180000u}) {
        CAPTURE(length);
        auto db = Database::OpenInMemory();
        HistoryRepository history(*db);
        auto body = std::wstring(length, L'x');
        body.front() = 0xfeff;
        body.replace(5, 2, L"\U0001f642");
        body[20] = 0;
        body.back() = L'末';
        const FingerprintedText lookup(body);
        const auto first = history.InsertText(lookup, false, 10);
        REQUIRE(ReadScalar(*db, L"SELECT text_z IS NOT NULL FROM history_items") == 1);
        REQUIRE(ReadScalar(*db, L"SELECT count(*) FROM history_bodies") == (length > 131072 ? 1 : 0));
        CHECK(history.FindExactTextId(lookup) == first);
        const auto roundTrip = history.GetById(first);
        REQUIRE(roundTrip);
        CHECK(bool(roundTrip->textContent == body));

        auto other = body;
        other.back() = L'_';
        const FingerprintedText miss(other);
        CHECK_FALSE(history.FindExactTextId(miss));
        // A forged key is insufficient even when the two bodies only differ after NUL.
        auto poison = db->Prepare(L"UPDATE history_items SET dedup_key=? WHERE id=?");
        poison.Bind(1, miss.key);
        poison.Bind(2, first);
        poison.Execute();
        CHECK_FALSE(history.FindExactTextId(miss));

        const auto newer = history.InsertText(miss, false, 50);
        CHECK(history.FindExactTextId(miss) == newer);
        const auto pinned = history.InsertText(miss, true, 1);
        CHECK(history.FindExactTextId(miss) == pinned);
        history.DeleteById(pinned);
        CHECK(history.FindExactTextId(miss) == newer);
    }
}

TEST_CASE("exact text ID lookup releases candidate reads and sees changes from another connection") {
    auto db = Database::OpenInMemory();
    auto other = db->Clone();
    REQUIRE(other);
    HistoryRepository history(*db), writer(*other);
    const std::wstring body(4096, L'x');
    const FingerprintedText packed(body);
    const auto original = history.InsertText(packed, false, 10);
    REQUIRE(ReadScalar(*db, L"SELECT length(text_z) > 0 FROM history_items") == 1);
    REQUIRE(history.FindExactTextId(packed) == original);
    writer.RefreshCapturedText(original, 20);

    db->Execute("BEGIN IMMEDIATE");
    const auto pinned = history.InsertText(packed, true, 5);
    REQUIRE(pinned != original);
    REQUIRE(history.FindExactTextId(packed) == pinned);
    db->Execute("ROLLBACK");

    // Write before the next lookup can reset a cursor left on the second candidate.
    writer.RefreshCapturedText(original, 30);
    const std::wstring left(L"a\0b", 3), right(L"a\0c", 3);
    const FingerprintedText hit(left), miss(right);
    REQUIRE_FALSE(history.FindExactTextId(hit));
    const auto raw = writer.InsertText(hit, false, 40);
    REQUIRE(history.FindExactTextId(hit) == raw);

    // A stale body binding would accept this forged key despite the different suffix.
    auto change = other->Prepare(L"UPDATE history_items SET dedup_key=? WHERE id=?");
    change.Bind(1, miss.key);
    change.Bind(2, raw);
    REQUIRE(change.ExecuteChanges() == 1);
    REQUIRE_FALSE(history.FindExactTextId(miss));
    REQUIRE(writer.DeleteById(raw));

    REQUIRE(history.FindExactTextId(packed) == original);
    other->Execute("CREATE INDEX candidate_rank ON history_items(order_rank)");
    REQUIRE(history.FindExactTextId(packed) == original);
    REQUIRE(writer.DeleteById(original));
    REQUIRE_FALSE(history.FindExactTextId(packed));
    other->Execute("DROP INDEX candidate_rank");
}

TEST_CASE("exact text ID lookup preserves raw SQLite equality and schema compatibility") {
    for (const auto encoding : {"PRAGMA encoding='UTF-8'", "PRAGMA encoding='UTF-16le'", "PRAGMA encoding='UTF-16be'"}) {
        INFO("encoding=" << std::string(encoding));
        auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
        db->Execute(encoding);
        test::CreateLegacyV5Fixture(*db);
        HistoryRepository history(*db);
        const std::wstring legacy = L"before";
        const auto old = history.InsertText(legacy, L"", false, 1);
        CHECK(history.FindExactTextId(FingerprintedText(legacy)) == old);
        EnsureSchema(*db);
        // Keep otherwise compressible inputs raw on this disposable database.
        db->Execute("DROP TRIGGER history_items_body_ai");
        for (size_t length : {2u, 512u, 513u, 8193u}) {
            CAPTURE(length);
            for (wchar_t prefix : {L'q', wchar_t(0xfeff), wchar_t(0xfffe)}) {
                CAPTURE(static_cast<unsigned>(prefix));
                std::wstring body(length, L'q');
                body.front() = prefix;
                body[length / 2] = 0;
                const FingerprintedText lookup(body);
                const auto id = history.InsertText(lookup, false, 10);
                // SQLite may consume a leading BOM when reading an overflow page
                // in a UTF-16 store. Preserve the native BINARY comparison even there.
                auto native = db->Prepare(L"SELECT id FROM history_items WHERE item_kind='text' AND dedup_key=? "
                                          L"AND text_content=? COLLATE BINARY");
                native.Bind(1, lookup.key);
                native.Bind(2, body);
                const auto match = history.FindExactTextId(lookup);
                if (native.Step()) {
                    CHECK(native.ColumnInt64(0) == id);
                    CHECK(match == id);
                } else {
                    CHECK_FALSE(match);
                    CHECK(prefix != L'q');
                    CHECK(db->HistoryTextByteCount(id) == static_cast<int>(2 * length));
                }
                auto wrong = body;
                wrong.back() = L'X';
                CHECK_FALSE(history.FindExactTextId(FingerprintedText(wrong)));
            }
        }
    }
}

TEST_CASE("exact text ID lookup rejects a missing or corrupt side frame and recovers after rollback") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    const std::wstring body(180000, L'q');
    const FingerprintedText lookup(body);
    const auto id = history.InsertText(lookup, false, 10);
    REQUIRE(ReadScalar(*db, L"SELECT count(*) FROM history_bodies") == 1);
    for (const auto sql : {"DELETE FROM history_bodies", "UPDATE history_bodies SET frame=x'1234'"}) {
        db->Execute("SAVEPOINT damage");
        db->Execute(sql);
        CHECK_THROWS_AS(history.FindExactTextId(lookup), std::runtime_error);
        db->Execute("ROLLBACK TO damage");
        db->Execute("RELEASE damage");
        CHECK(history.FindExactTextId(lookup) == id);
    }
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
