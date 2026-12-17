#include <doctest/doctest.h>

#include "LegacySchemaFixture.h"
#include "core/HistoryPrimeHandoff.h"
#include "core/OffsetSet.h"
#include "storage/Database.h"
#include "storage/Schema.h"
#include "storage/HistoryRepository.h"
#include "storage/FavoritesRepository.h"
#include "core/SearchNormalizer.h"
#include "core/ContentFingerprint.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {
long long Scalar(const winclipboardx::Database& db, const std::wstring& sql) {
    auto statement = db.Prepare(sql);
    REQUIRE(statement.Step());
    return statement.ColumnInt64(0);
}

void InsertSearchFixture(winclipboardx::Database& db) {
    db.Execute(
        "WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<600) "
        "INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'text','synthetic content','fixture','synthetic content',x,x,x FROM n");
}

std::vector<long long> OriginalHistorySearch(
    const winclipboardx::Database& db, const std::wstring& query,
    const std::optional<winclipboardx::ItemKind> kind) {
    const auto plan = winclipboardx::SearchNormalizer::BuildQueryPlan(query);
    std::wstring sql = L"SELECT id FROM history_items WHERE 1 ";
    if (kind.has_value()) {
        sql += L"AND item_kind = ? ";
    }
    if (!plan.normalizedQuery.empty()) {
        sql += L"AND ((item_kind = 'text' AND (";
        if (!plan.ftsQuery.empty()) {
            sql += L"id IN (SELECT rowid FROM history_fts WHERE history_fts MATCH ?) OR ";
        }
        sql += L"LOWER(COALESCE(text_content,'')) LIKE ?)) "
            L"OR LOWER(COALESCE(image_rel_path,'')) LIKE ? "
            L"OR LOWER(COALESCE(thumb_rel_path,'')) LIKE ?) ";
    }
    sql += L"ORDER BY is_pinned DESC, order_rank DESC, updated_at DESC";
    auto statement = db.Prepare(sql);
    int index = 1;
    if (kind.has_value()) {
        statement.Bind(index++, std::wstring(winclipboardx::ToStorageValue(*kind)));
    }
    if (!plan.normalizedQuery.empty()) {
        if (!plan.ftsQuery.empty()) statement.Bind(index++, plan.ftsQuery);
        statement.Bind(index++, plan.likePattern);
        statement.Bind(index++, plan.likePattern);
        statement.Bind(index++, plan.likePattern);
    }
    std::vector<long long> result;
    while (statement.Step()) result.push_back(statement.ColumnInt64(0));
    return result;
}

std::vector<std::wstring> OriginalFavoriteSearch(
    const winclipboardx::Database& db, const std::wstring& query, const std::wstring& group) {
    const auto plan = winclipboardx::SearchNormalizer::BuildQueryPlan(query);
    std::wstring sql = L"SELECT id FROM favorites WHERE 1 ";
    if (!group.empty()) sql += L"AND COALESCE(group_name,'') = ? ";
    if (!plan.normalizedQuery.empty()) {
        sql += L"AND (";
        if (!plan.ftsQuery.empty()) {
            sql += L"rowid IN (SELECT rowid FROM favorites_fts WHERE favorites_fts MATCH ?) OR ";
        }
        sql += L"LOWER(COALESCE(title,'')) LIKE ? OR LOWER(COALESCE(note,'')) LIKE ? "
            L"OR LOWER(COALESCE(text_content,'')) LIKE ? "
            L"OR LOWER(COALESCE(image_rel_path,'')) LIKE ? "
            L"OR LOWER(COALESCE(thumb_rel_path,'')) LIKE ?) ";
    }
    sql += L"ORDER BY updated_at DESC, order_rank DESC";
    auto statement = db.Prepare(sql);
    int index = 1;
    if (!group.empty()) statement.Bind(index++, group);
    if (!plan.normalizedQuery.empty()) {
        if (!plan.ftsQuery.empty()) statement.Bind(index++, plan.ftsQuery);
        for (int i = 0; i < 5; ++i) statement.Bind(index++, plan.likePattern);
    }
    std::vector<std::wstring> result;
    while (statement.Step()) result.push_back(statement.ColumnText(0));
    return result;
}
}

TEST_CASE("upgraded schema is unchanged on repeat initialization including empty search terms") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::FavoritesRepository favorites(*db);
    const auto image = history.InsertImage(L"image.png", L"thumb.png", L"image-key", false, 1);
    history.InsertText(L"!!!", L"punctuation", false, 2);
    favorites.ToggleFromHistory(history, image, 3);
    const auto changes = Scalar(*db, L"SELECT total_changes()");
    const auto schemaVersion = Scalar(*db, L"PRAGMA schema_version");
    for (int i = 0; i < 3; ++i) {
        winclipboardx::EnsureSchema(*db);
        CHECK(Scalar(*db, L"SELECT total_changes()") == changes);
        CHECK(Scalar(*db, L"PRAGMA schema_version") == schemaVersion);
    }
    CHECK(Scalar(*db, L"PRAGMA user_version") == winclipboardx::kCurrentSchemaVersion);
    auto clone = db->Clone();
    REQUIRE(clone);
    CHECK(Scalar(*clone, L"SELECT total_changes()") == 0);
    CHECK(Scalar(*clone, L"PRAGMA schema_version") == schemaVersion);
}

TEST_CASE("legacy unversioned terms are backfilled once without changing empty text or images") {
    auto db = winclipboardx::Database::OpenInMemory({winclipboardx::DatabaseOpenMode::ReadWriteCreate, false});
    db->Execute(winclipboardx::kSchemaSql);
    InsertSearchFixture(*db);
    db->Execute("UPDATE history_items SET text_content='legacy material',search_terms=''");
    db->Execute(
        "INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "VALUES('text','!!!','punctuation','',0,0,0),('image',NULL,'image','',0,0,0)");
    winclipboardx::EnsureSchema(*db);
    CHECK(Scalar(*db, L"SELECT COUNT(*) FROM history_fts WHERE history_fts MATCH 'legacy'") == 600);
    CHECK(Scalar(*db, L"SELECT COUNT(*) FROM history_items WHERE search_terms=''") == 2);
    const auto changes = Scalar(*db, L"SELECT total_changes()");
    winclipboardx::EnsureSchema(*db);
    CHECK(Scalar(*db, L"SELECT total_changes()") == changes);
}

TEST_CASE("schema migration failures roll back schema and version together") {
    auto db = winclipboardx::Database::OpenInMemory({winclipboardx::DatabaseOpenMode::ReadWriteCreate, false});
    db->Execute("CREATE TABLE history_items(id INTEGER PRIMARY KEY)");
    CHECK_THROWS_AS(winclipboardx::EnsureSchema(*db), std::runtime_error);
    CHECK(Scalar(*db, L"PRAGMA user_version") == 0);
    CHECK(Scalar(*db, L"SELECT COUNT(*) FROM pragma_table_info('history_items')") == 1);
    CHECK(Scalar(*db, L"SELECT COUNT(*) FROM sqlite_master WHERE name='favorites'") == 0);
    db->Execute("PRAGMA user_version=999");
    CHECK_THROWS_AS(db->Clone({winclipboardx::DatabaseOpenMode::ReadWrite, true}), std::runtime_error);
    CHECK_THROWS_AS(winclipboardx::EnsureSchema(*db), std::runtime_error);
    CHECK(Scalar(*db, L"PRAGMA user_version") == 999);
}

TEST_CASE("metadata changes preserve FTS while content changes update it") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::FavoritesRepository favorites(*db);
    const auto id = history.InsertText(L"alpha", L"alpha", false, 1);
    favorites.InsertText(L"favorite", L"alpha", L"", L"alpha", L"group", 1);
    auto changes = Scalar(*db, L"SELECT total_changes()");
    history.MoveToTop(id, 2);
    CHECK(Scalar(*db, L"SELECT total_changes()") == changes + 1);
    changes = Scalar(*db, L"SELECT total_changes()");
    favorites.IncrementPasteCount(L"favorite", 2);
    CHECK(Scalar(*db, L"SELECT total_changes()") == changes + 1);
    changes = Scalar(*db, L"SELECT total_changes()");
    favorites.UpdateTitleAndNote(L"favorite", L"ALPHA", L"");
    CHECK(Scalar(*db, L"SELECT total_changes()") == changes + 1);
    favorites.UpdateTitleAndNote(L"favorite", L"beta", L"", std::wstring(L"beta"));
    CHECK(Scalar(*db, L"SELECT COUNT(*) FROM favorites_fts WHERE favorites_fts MATCH 'alpha'") == 0);
    CHECK(Scalar(*db, L"SELECT COUNT(*) FROM favorites_fts WHERE favorites_fts MATCH 'beta'") == 1);
    db->Execute("UPDATE history_items SET id=100");
    CHECK(Scalar(*db, L"SELECT rowid FROM history_fts WHERE history_fts MATCH 'alpha'") == 100);
}

TEST_CASE("page count caches observe local external and rolled back mutations") {
    auto db = winclipboardx::Database::OpenInMemory();
    auto other = db->Clone();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::HistoryRepository writer(*other);
    history.InsertText(L"alpha", L"1", false, 1);
    CHECK(history.ListPage(0, 1, L"alpha").totalCount == 1);
    history.InsertText(L"alpha", L"2", false, 2);
    CHECK(history.ListPage(1, 1, L"alpha").totalCount == 2);
    writer.InsertText(L"alpha", L"3", false, 3);
    CHECK(history.ListPage(1, 1, L"alpha").totalCount == 3);
    db->Execute("BEGIN");
    history.InsertText(L"alpha", L"4", false, 4);
    CHECK(history.ListPage(0, 1, L"alpha").totalCount == 4);
    db->Execute("ROLLBACK");
    CHECK(history.ListPage(0, 1, L"alpha").totalCount == 3);
    CHECK(history.ListPage(0, 1, L"other").totalCount == 0);
    CHECK(history.ListPage(0, 1, L"alpha", winclipboardx::ItemKind::Image).totalCount == 0);
}

TEST_CASE("favorite counts and groups are invalidated by external writes and transaction rollback") {
    auto db = winclipboardx::Database::OpenInMemory();
    auto other = db->Clone();
    winclipboardx::FavoritesRepository favorites(*db);
    winclipboardx::FavoritesRepository writer(*other);
    favorites.InsertText(L"1", L"alpha", L"", L"alpha", L"first", 1);
    CHECK(favorites.SearchPage(0, 1, L"alpha").totalCount == 1);
    writer.InsertText(L"2", L"alpha", L"", L"alpha", L"second", 2);
    auto page = favorites.SearchPage(1, 1, L"alpha");
    CHECK(page.totalCount == 2);
    CHECK(std::find(page.groupNames.begin(), page.groupNames.end(), L"second") != page.groupNames.end());
    CHECK(favorites.SearchPage(0, 1, L"alpha", L"first").totalCount == 1);
    db->Execute("BEGIN");
    favorites.InsertText(L"3", L"alpha", L"", L"alpha", L"temporary", 3);
    CHECK(favorites.SearchPage(0, 1, L"alpha").totalCount == 3);
    db->Execute("ROLLBACK");
    page = favorites.SearchPage(0, 1, L"alpha");
    CHECK(page.totalCount == 2);
    CHECK(std::find(page.groupNames.begin(), page.groupNames.end(), L"temporary") == page.groupNames.end());
}

TEST_CASE("cached empty searches avoid scanning again and cancelled scans can be retried") {
    auto db = winclipboardx::Database::OpenInMemory();
    InsertSearchFixture(*db);
    winclipboardx::HistoryRepository history(*db);
    CHECK(history.ListPage(0, 50, L"missing").totalCount == 0);
    int progressCalls = 0;
    db->SetCancellationCheck([&] { ++progressCalls; return true; });
    CHECK_NOTHROW(history.ListPage(0, 50, L"missing"));
    CHECK(progressCalls == 0);
    CHECK_THROWS_AS(history.ListPage(0, 50, L"another missing"), std::runtime_error);
    CHECK(progressCalls > 0);
    db->SetCancellationCheck({});
    CHECK(history.ListPage(0, 50, L"another missing").totalCount == 0);
    CHECK(history.ListPage(0, 50, L"synthetic").totalCount == 600);
}

TEST_CASE("list text projections bound copies while full records and substring search remain intact") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::FavoritesRepository favorites(*db);
    const auto text = std::wstring(2000, L'x') + L" insidewordvalue";
    const auto id = history.InsertText(text, text, false, 1);
    auto page = history.ListPage(0, 50, L"wordval", std::nullopt, 512);
    REQUIRE(page.size() == 1);
    CHECK(page.front().textContent.size() == 512);
    CHECK(page.front().dedupKey.empty());
    CHECK(history.GetById(id)->textContent == text);
    CHECK(history.ListPage(0, 50, L"").front().dedupKey == winclipboardx::ContentFingerprint::ForText(text));
    favorites.InsertText(L"1", text, text, text, L"group", 1);
    auto favoritePage = favorites.SearchPage(0, 50, L"wordval", L"", winclipboardx::FavoriteSortMode::RecentUpdated, 512);
    REQUIRE(favoritePage.size() == 1);
    CHECK(favoritePage.front().title.size() == 512);
    CHECK(favoritePage.front().note.size() == 512);
    CHECK(favoritePage.front().textContent.size() == 512);
    CHECK(favorites.GetById(L"1")->textContent == text);
}

TEST_CASE("packed browsing from either end preserves ties and a partial final page across snapshots") {
    using namespace winclipboardx;
    auto db = Database::OpenInMemory();
    db->Execute("WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<37) "
        "INSERT INTO history_items(id,item_kind,text_content,dedup_key,is_pinned,order_rank,created_at,updated_at) "
        "SELECT x,'text','row '||x,'key',x%3=0,(x/3)%2,x,x%2 FROM n");
    HistoryRepository history(*db);
    const auto verify = [&](int offset, int limit) {
        CAPTURE(offset);
        CAPTURE(limit);
        auto ref = db->Prepare(L"SELECT id FROM history_items ORDER BY is_pinned DESC,order_rank DESC,updated_at DESC,id DESC LIMIT ? OFFSET ?");
        ref.Bind(1, limit);
        ref.Bind(2, offset);
        const auto page = history.ListPage(offset, limit, L"", {}, 512);
        CHECK(page.totalCount == Scalar(*db, L"SELECT count(*) FROM history_items"));
        for (const auto& item : page) {
            REQUIRE(ref.Step());
            CHECK(item.id == ref.ColumnInt64(0));
            CHECK(item.textContent == L"row " + std::to_wstring(item.id));
        }
        CHECK_FALSE(ref.Step());
    };
    for (int offset : {0, 1, 14, 15, 16, 18, 27, 29, 30, 36, 37, 38}) verify(offset, 7);
    for (int limit : {1, 2, 36, 37, 512, 513}) verify(33, limit);
    auto writer = db->Clone();
    writer->Execute("DELETE FROM history_items WHERE id=1; UPDATE history_items SET is_pinned=1 WHERE id=2");
    verify(31, 7);
    db->Execute("BEGIN; DELETE FROM history_items WHERE id<=8");
    verify(28, 7);
    db->Execute("ROLLBACK");
    verify(28, 7);
}

TEST_CASE("cached sparse substring matches page without rescanning unrelated clipboard bodies") {
    auto db = winclipboardx::Database::OpenInMemory();
    InsertSearchFixture(*db);
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::FavoritesRepository favorites(*db);
    const auto match = history.InsertText(L"prefixinsidewordvalue", L"", true, 1000);
    db->Execute(
        "WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<600) "
        "INSERT INTO favorites(id,title,note,item_kind,text_content,group_name,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'noise-'||x,'synthetic','','text','synthetic','group','synthetic',x,x,x FROM n");
    favorites.InsertText(L"match", L"kept", L"", L"prefixinsidewordvalue", L"group", 1000);
    REQUIRE(history.ListPage(0, 1, L"wordval").totalCount == 1);
    REQUIRE(favorites.SearchPage(0, 1, L"wordval", L"group").totalCount == 1);

    int progressCalls = 0;
    db->SetCancellationCheck([&] { ++progressCalls; return true; });
    CHECK_NOTHROW(history.ListPage(0, 1, L"wordval"));
    CHECK_NOTHROW(favorites.SearchPage(0, 1, L"wordval", L"group"));
    CHECK(progressCalls == 0);
    db->SetCancellationCheck({});

    auto other = db->Clone();
    other->Execute("UPDATE history_items SET text_content='changed' WHERE id=601");
    other->Execute("UPDATE favorites SET text_content='changed' WHERE id='match'");
    CHECK(history.ListPage(0, 1, L"wordval").totalCount == 0);
    CHECK(favorites.SearchPage(0, 1, L"wordval", L"group").totalCount == 0);
    CHECK(history.GetById(match)->textContent == L"changed");
}

TEST_CASE("search result ID retention stays complete at its boundary and falls back for broad matches") {
    auto db = winclipboardx::Database::OpenInMemory();
    InsertSearchFixture(*db);
    winclipboardx::HistoryRepository history(*db);
    for (const auto count : {512, 513, 600}) {
        auto update = db->Prepare(L"UPDATE history_items SET text_content = CASE WHEN id <= ? THEN 'boundary' ELSE 'other' END");
        update.Bind(1, count);
        update.Execute();
        const auto page = history.ListPage(count - 2, 5, L"oundar");
        CHECK(page.totalCount == count);
        REQUIRE(page.size() == 2);
        CHECK(page[0].id == 2);
        CHECK(page[1].id == 1);
    }
}

TEST_CASE("moving database connections preserves clone location and cancellation context") {
    auto owner = winclipboardx::Database::OpenInMemory();
    InsertSearchFixture(*owner);
    owner->SetCancellationCheck([] { return true; });
    winclipboardx::Database moved(std::move(*owner));
    auto clone = moved.Clone();
    REQUIRE(clone);
    CHECK(Scalar(*clone, L"SELECT COUNT(*) FROM history_items") == 600);
    CHECK_THROWS_AS(([&] {
        auto scan = moved.Prepare(L"SELECT SUM(length(text_content)) FROM history_items");
        scan.Step();
    }()), std::runtime_error);
    moved.SetCancellationCheck({});
    auto target = winclipboardx::Database::OpenInMemory();
    *target = std::move(moved);
    REQUIRE(target->Clone());
    CHECK(Scalar(*target, L"SELECT COUNT(*) FROM history_items") == 600);
}

TEST_CASE("optimized searches preserve original FTS OR LOWER LIKE results and ordering") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    winclipboardx::FavoritesRepository favorites(*db);
    const std::vector<std::wstring> texts{
        L"中文测试 abcdef foo_bar", L"中文 abc 测试", L"中文测试已醒醐", L"中x文",
        L"中文 文测 测试", L"繁體補充㐀字", L"ＡＢＣ中文", L"𠮷中文 C++", L"醒醐 abc def", L"!!!",
        L"MiXeD ASCII Ab_C 100%done", L"ÄÉ äé İı", L"😀AbC", std::wstring(L"prefix\0MiXeD", 12)};
    long long timestamp = 1;
    for (const auto& text : texts) {
        const auto key = std::to_wstring(timestamp);
        history.InsertText(text, key, timestamp % 2 == 0, timestamp);
        favorites.InsertText(key, text, L"备注", text, timestamp % 2 ? L"first" : L"second", timestamp);
        ++timestamp;
    }
    const auto imageId = history.InsertImage(L"images/醒醐猫-Case.PNG", L"thumbs/中x文猫-MiXeD.PNG", L"image", true, timestamp++);
    favorites.ToggleFromHistory(history, imageId, timestamp++);
    // Legacy text rows may carry image paths too; candidate filtering must keep them.
    db->Execute("UPDATE history_items SET image_rel_path='legacy/中文.png' WHERE id=10");
    const std::vector<std::wstring> queries{
        L"", L"中", L"中文", L"中文测试", L"醒", L"醒醐", L"醒醐一", L"猫", L"㐀", L"𠮷",
        L"abc", L"bcde", L"foo_bar", L"中%文", L"中_文", L"%", L"_", L"C++", L"!!!", L"中文 abc",
        L"mixed", L"MiXeD", L"case.png", L"Ä", L"ä", L"É", L"é", L"ＡＢＣ", L"Ab_C", L"100%", L"😀", std::wstring(L"%\0x", 3), std::wstring(L"a\0x", 3)};
    for (const auto& query : queries) {
        for (const auto kind : {std::optional<winclipboardx::ItemKind>{},
                 std::optional<winclipboardx::ItemKind>{winclipboardx::ItemKind::Text},
                 std::optional<winclipboardx::ItemKind>{winclipboardx::ItemKind::Image}}) {
            const auto expected = OriginalHistorySearch(*db, query, kind);
            const auto actual = history.ListPage(0, 100, query, kind);
            std::vector<long long> ids;
            for (const auto& item : actual.items) ids.push_back(item.id);
            CHECK(ids == expected);
            CHECK(actual.totalCount == static_cast<int>(expected.size()));
            const auto nextPage = history.ListPage(1, 2, query, kind);
            for (size_t i = 0; i < nextPage.size(); ++i) CHECK(nextPage[i].id == expected[i + 1]);
        }
        for (const auto& group : {std::wstring(), std::wstring(L"first"), std::wstring(L"second")}) {
            const auto expected = OriginalFavoriteSearch(*db, query, group);
            const auto actual = favorites.SearchPage(0, 100, query, group);
            std::vector<std::wstring> ids;
            for (const auto& item : actual.items) ids.push_back(item.id);
            CHECK(ids == expected);
            CHECK(actual.totalCount == static_cast<int>(expected.size()));
        }
    }
}

TEST_CASE("schema version one upgrades path indexes and text keys without rewriting FTS") {
    auto db = winclipboardx::Database::OpenInMemory({winclipboardx::DatabaseOpenMode::ReadWriteCreate, false});
    winclipboardx::test::CreateLegacyV5Fixture(*db);
    InsertSearchFixture(*db);
    db->Execute("DROP INDEX idx_history_items_search_paths");
    db->Execute("DROP INDEX idx_favorites_search_paths");
    db->Execute("PRAGMA user_version=1");
    db->Execute("CREATE TABLE migration_audit(kind TEXT NOT NULL)");
    db->Execute("CREATE TRIGGER audit_key AFTER UPDATE OF dedup_key ON history_items "
        "WHEN old.dedup_key IS NOT new.dedup_key BEGIN INSERT INTO migration_audit VALUES('key'); END");
    db->Execute("CREATE TRIGGER audit_terms AFTER UPDATE OF search_terms ON history_items "
        "WHEN old.search_terms IS NOT new.search_terms BEGIN INSERT INTO migration_audit VALUES('terms'); END");
    db->Execute("CREATE TRIGGER audit_delete AFTER DELETE ON history_items BEGIN INSERT INTO migration_audit VALUES('delete'); END");
    winclipboardx::EnsureSchema(*db);
    CHECK(Scalar(*db, L"SELECT COUNT(*) FROM migration_audit WHERE kind='key'") == 600);
    CHECK(Scalar(*db, L"SELECT COUNT(*) FROM migration_audit WHERE kind IN ('terms','delete')") == 0);
    CHECK(Scalar(*db, L"SELECT COUNT(*) FROM history_items WHERE dedup_key='fixture'") == 0);
    auto keys = db->Prepare(L"SELECT count(*) FROM history_items WHERE dedup_key=?");
    keys.Bind(1, winclipboardx::ContentFingerprint::ForText(L"synthetic content"));
    REQUIRE(keys.Step());
    CHECK(keys.ColumnInt(0) == 600);
    CHECK(Scalar(*db, L"SELECT COUNT(*) FROM history_fts WHERE history_fts MATCH 'synthetic'") == 600);
    CHECK(Scalar(*db, L"PRAGMA user_version") == winclipboardx::kCurrentSchemaVersion);
    CHECK(Scalar(*db, L"SELECT COUNT(*) FROM sqlite_master WHERE name IN "
        L"('idx_history_items_search_paths','idx_favorites_search_paths')") == 2);
}

TEST_CASE("history trimming retains the same pinned and chronological limit without integer overflow") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    const auto pinnedOlder = history.InsertText(L"pinned older", L"1", true, 1);
    const auto pinnedNewer = history.InsertText(L"pinned newer", L"2", true, 2);
    history.InsertText(L"older", L"3", false, 3);
    const auto newest = history.InsertText(L"newest", L"4", false, 4);
    history.TrimToLimit(0);
    CHECK(history.ListPage(0, 10, L"").size() == 4);
    history.TrimToLimit(std::numeric_limits<unsigned int>::max());
    CHECK(history.ListPage(0, 10, L"").size() == 4);
    history.TrimToLimit(3);
    auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 3);
    CHECK(page[0].id == pinnedNewer);
    CHECK(page[1].id == pinnedOlder);
    CHECK(page[2].id == newest);
    history.TrimToLimit(1);
    page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].id == pinnedNewer);
    CHECK(Scalar(*db, L"SELECT COUNT(*) FROM history_fts WHERE history_fts MATCH 'newest'") == 0);
}

TEST_CASE("trimming keeps the displayed newest identities when timestamps tie") {
    auto db = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*db);
    history.InsertText(L"first", L"", false, 42);
    const auto second = history.InsertText(L"second", L"", false, 42);
    const auto third = history.InsertText(L"third", L"", false, 42);
    history.TrimToLimit(2);
    const auto page = history.ListPage(0, 5, L"");
    REQUIRE(page.size() == 2);
    CHECK(page[0].id == third);
    CHECK(page[1].id == second);
}

TEST_CASE("index and query terms retain token order across aliases punctuation and fields") {
    using winclipboardx::SearchNormalizer;
    const std::wstring input = L"　 Ｃ＋＋... /a-b_c. 中文中文  C.#　【Ａ】、。 \r\n";
    CHECK(SearchNormalizer::Normalize(input) == L"c++... /a-b_c. 中文中文 c.# [a]/.");
    CHECK(SearchNormalizer::BuildIndexTerms(input) == L"c cpp a b_c ab_c 中 文 中文 文中 csharp");
    const auto query = SearchNormalizer::BuildQueryPlan(input);
    CHECK(query.ftsQuery == L"cpp* a* b_c* 中文 文中 csharp*");
    CHECK(SearchNormalizer::BuildCombinedIndexTerms(input, L"中文 路径", input) ==
        L"c cpp a b_c ab_c 中 文 中文 文中 csharp 路 径 路径");
    CHECK(SearchNormalizer::BuildQueryPlan(L"+.-/# ++ #").ftsQuery.empty());
    CHECK(SearchNormalizer::BuildIndexTerms(std::wstring(L"hello\0world", 11)) == L"hello world");
}

TEST_CASE("index terms keep complete words through reallocation and repeated fields") {
    using winclipboardx::SearchNormalizer;
    std::wstring first, reverse, expected;
    for (int i = 0; i < 4096; ++i) {
        const auto word = L"word" + std::to_wstring(i);
        first += word + (i % 2 ? L"\t" : L"\u3000");
        reverse += L"WORD" + std::to_wstring(4095 - i) + L" ";
        if (i) expected += L" ";
        expected += word;
    }
    const auto original = first;
    CHECK(bool(SearchNormalizer::BuildIndexTerms(first) == expected));
    CHECK(bool(SearchNormalizer::BuildCombinedIndexTerms(first, reverse, first) == expected));
    CHECK(bool(SearchNormalizer::BuildCombinedIndexTerms(first, reverse, L"word WORD1 tail") ==
               expected + L" word tail"));
    CHECK(bool(first == original));
}

TEST_CASE("index terms keep CJK and punctuation aliases intact across normalization boundaries") {
    using winclipboardx::SearchNormalizer;
    for (size_t offset = 4080; offset <= 4100; ++offset) {
        CAPTURE(offset);
        const auto prefix = std::wstring(offset, L' ');
        const auto path = prefix + L"Ｆｏｏ－BAR/baz...++\r\nC.#";
        const auto cjk = prefix + L"中国人民\u3000人民银行";
        const auto aliases = L"foo bar baz foobarbaz foobarbazpp c csharp";
        CHECK(SearchNormalizer::BuildIndexTerms(path) == aliases);
        CHECK(SearchNormalizer::BuildIndexTerms(cjk) == L"中 国 人 民 中国 国人 人民 银 行 民银 银行");
        CHECK(SearchNormalizer::BuildCombinedIndexTerms(path, cjk, L"C++ foo-BAZ") ==
              std::wstring(aliases) + L" 中 国 人 民 中国 国人 人民 银 行 民银 银行 cpp foobaz");
        const auto plan = SearchNormalizer::BuildQueryPlan(path);
        CHECK(plan.normalizedQuery == L"foo-bar/baz...++ c.#");
        CHECK(plan.ftsQuery == L"foobarbazpp* csharp*");
    }
    const std::wstring longWord(32769, L'a');
    const auto compound = L"b-" + longWord + L"#";
    const auto joined = L"b" + longWord;
    CHECK(bool(SearchNormalizer::BuildIndexTerms(compound) ==
               L"b " + longWord + L" " + joined + L" " + joined + L"sharp"));
    const auto mixed = longWord + wchar_t{} + L"A\r\nB\t" + longWord;
    CHECK(bool(SearchNormalizer::BuildIndexTerms(mixed) == longWord + L" a b"));
}

TEST_CASE("offset membership survives collisions, table growth and relocated storage") {
    winclipboardx::OffsetSet<std::uint32_t> seen;
    std::vector<unsigned> values;
    const auto add = [&](unsigned value) {
        const auto start = static_cast<std::uint32_t>(values.size() + 1);
        if (!seen.Insert(1u, start, [&](std::uint32_t offset) { return values.at(offset - 1) == value; }))
            return false;
        values.push_back(value);
        return true;
    };
    for (unsigned i = 0; i < 300; ++i) REQUIRE(add(i));
    for (unsigned i = 300; i > 0; --i) CHECK_FALSE(add(i - 1));
    CHECK(values.size() == 300);
}

TEST_CASE("index segments preserve aliases across intervening punctuation and repeated words") {
    using winclipboardx::SearchNormalizer;
    const std::wstring input = L"...A+./+... B-#.. C.+.D+ xy/x_..++... #++ ... a#b+c x-./Y//Z +#-+";
    const auto original = input;
    CHECK(SearchNormalizer::BuildIndexTerms(input) ==
          L"a app b bsharp c d xy x_ xyx_ xyx_pp abc x y z xyz");
    CHECK(SearchNormalizer::BuildQueryPlan(input).ftsQuery ==
          L"app* bsharp* c* d* xyx_pp* a* b* x* y* z*");
    CHECK(input == original);
}

TEST_CASE("index normalization keeps mixed lanes, short tails and whitespace boundaries exact") {
    using winclipboardx::SearchNormalizer;
    for (size_t lane = 0; lane < 16; ++lane) {
        CAPTURE(lane);
        // The second chunk is shorter than the first. Ignore the remainder of the reused buffer.
        const auto head = std::wstring(4096 + lane, L'Z');
        const auto lower = std::wstring(head.size(), L'z');
        for (wchar_t space : {L' ', L'\t', L'\n', L'\r', L'\u3000'}) {
            CAPTURE(static_cast<unsigned>(space));
            CHECK(bool(SearchNormalizer::BuildIndexTerms(head + space + L"A") == lower + L" a"));
        }
        const auto start = std::wstring(lane, L'A');
        const auto end = std::wstring(31 - lane, L'B');
        const auto mixed = start + L"０" + end + wchar_t{} + L"Ｃ＋＋ 甲乙甲";
        const auto expected = std::wstring(lane, L'a') + L"0" + std::wstring(31 - lane, L'b');
        const auto field = mixed + std::wstring(4096, L' ') + L"Final-Z";
        CHECK(bool(SearchNormalizer::BuildCombinedIndexTerms(field, L"甲 C++ 乙", field) ==
                   expected + L" c cpp 甲 乙 甲乙 乙甲 final z finalz"));
    }
}

TEST_CASE("index CJK keys preserve both pairs on an exact tagged hash collision") {
    using winclipboardx::SearchNormalizer;
    // The 32-bit mixer gives 0x26848f84 and 0xa6848f84 respectively.
    // Setting the CJK tag makes the hashes identical in the compact table.
    const std::wstring a = L"\u7900\u4e00";
    const std::wstring b = L"\uf900\u3657";
    const auto text = L"a ab " + a + wchar_t{} + b + L" C++ " + a + b;
    const std::wstring expected = L"a ab \u7900 \u4e00 \u7900\u4e00 \uf900 \u3657 \uf900\u3657 c cpp \u4e00\uf900";
    CHECK(bool(SearchNormalizer::BuildIndexTerms(text) == expected));
    CHECK(bool(SearchNormalizer::BuildCombinedIndexTerms(text, b + a, a) == expected + L" \u3657\u7900"));
    CHECK(bool(SearchNormalizer::BuildQueryPlan(text).ftsQuery ==
               L"a* ab* \u7900\u4e00 \uf900\u3657 cpp* \u4e00\uf900"));
}

TEST_CASE("index CJK first occurrences survive table growth across all supported ranges") {
    using winclipboardx::SearchNormalizer;
    std::wstring run;
    const auto extend = [&](unsigned first, unsigned last) {
        for (auto ch = first; ch <= last; ++ch) run.push_back(static_cast<wchar_t>(ch));
    };
    extend(0x3400, 0x4dbf);
    extend(0x4e00, 0x9fff);
    extend(0xf900, 0xfaff);
    // Every unit occurs once. The reversed field contributes only new pairs.
    std::wstring expected;
    for (auto ch : run) {
        if (!expected.empty()) expected.push_back(L' ');
        expected.push_back(ch);
    }
    const auto appendPairs = [&](const std::wstring& field) {
        for (size_t i = 1; i < field.size(); ++i) {
            expected.push_back(L' ');
            expected.push_back(field[i - 1]);
            expected.push_back(field[i]);
        }
    };
    appendPairs(run);
    const auto repeated = run + wchar_t{} + run;
    CHECK(bool(SearchNormalizer::BuildIndexTerms(repeated) == expected));
    // Run the complete alphabet through the long-span path. The only new
    // pair is where the last and first supported ranges meet.
    CHECK(bool(SearchNormalizer::BuildIndexTerms(run + run + run) == expected + L" \ufaff\u3400"));
    const std::wstring reversed(run.rbegin(), run.rend());
    appendPairs(reversed);
    CHECK(bool(SearchNormalizer::BuildCombinedIndexTerms(run, reversed, repeated) == expected));
}

TEST_CASE("index CJK runs retain first-seen order in sparse and mixed long fields") {
    using winclipboardx::SearchNormalizer;
    // Let the scalar ASCII path supply the current locale's casing for I.
    const std::wstring latin = L"Ｉ/Ａb++ C.#";
    const auto words = SearchNormalizer::BuildIndexTerms(latin);
    const auto phrase = L"甲乙甲 " + latin + wchar_t{} + L"甲丙乙 乙甲 ";
    const auto expected = L"甲 乙 甲乙 乙甲 " + words + L" 丙 甲丙 丙乙";
    std::wstring mixed;
    for (int i = 0; i < 1024; ++i) mixed += phrase;
    CHECK(bool(SearchNormalizer::BuildIndexTerms(mixed) == expected));
    for (size_t offset = 4080; offset <= 4096; ++offset) {
        CAPTURE(offset);
        const auto sparse = std::wstring(offset, L' ') + L"甲乙甲\u4dc0乙\ua000甲" +
                            static_cast<wchar_t>(0xd800) + L"丙" + std::wstring(4096, L' ') + L"甲乙";
        CHECK(bool(SearchNormalizer::BuildIndexTerms(sparse) == L"甲 乙 甲乙 乙甲 丙"));
        CHECK(bool(SearchNormalizer::BuildCombinedIndexTerms(sparse, mixed, phrase) ==
                   L"甲 乙 甲乙 乙甲 丙 " + words + L" 甲丙 丙乙"));
    }
}

TEST_CASE("index unbroken CJK runs keep late singles before pairs across fields and separators") {
    using winclipboardx::SearchNormalizer;
    constexpr size_t span = 64 * 1024;
    // Include both ends of all three ranges, two units sharing a low byte,
    // and the two pairs that collide in the compact tagged hash table.
    const std::wstring pattern = L"\u3400\u4dbf\u4e00\u9fff\uf900\ufaff\u7900\u4e00\uf900\u3657";
    std::wstring run;
    while (run.size() < 1024 * 1024) run += pattern;
    run += L"甲";
    const std::wstring singles = L"\u3400 \u4dbf \u4e00 \u9fff \uf900 \ufaff \u7900 \u3657 甲";
    auto expected = singles;
    for (size_t i = 0; i < pattern.size(); ++i) expected += L" " + run.substr(i, 2);
    expected += L" \u3657甲";
    CHECK(bool(SearchNormalizer::BuildIndexTerms(run) == expected));
    const auto field = L"C++" + run + L"Ｆoo－BAR.#";
    CHECK(bool(SearchNormalizer::BuildCombinedIndexTerms(L"C++", field, run) ==
               L"c cpp " + expected + L" foo bar foobar foobarsharp"));

    for (const auto separator : {wchar_t{}, wchar_t(0x33ff), wchar_t(0x4dc0), wchar_t(0x4dff),
                                 wchar_t(0xa000), wchar_t(0xf8ff), wchar_t(0xfb00),
                                 wchar_t(0xd800), wchar_t(0xdfff)}) {
        CAPTURE(static_cast<unsigned>(separator));
        const auto left = std::wstring(span + 1, L'甲') + separator;
        CHECK(bool(SearchNormalizer::BuildIndexTerms(left + L"乙丙") == L"甲 甲甲 乙 丙 乙丙"));
    }
}

TEST_CASE("index long fields preserve locale, aliases and surrogate boundaries") {
    using winclipboardx::SearchNormalizer;
    constexpr size_t span = 64 * 1024;
    const std::wstring fragment = L"Ｉ/Ｂ.c+./+、。甲乙甲\U00020000丙丁C.#";
    // The small path applies the current locale, including any special casing of I.
    const auto terms = SearchNormalizer::BuildIndexTerms(fragment);
    const auto query = SearchNormalizer::BuildQueryPlan(fragment);
    for (size_t split = 0; split <= fragment.size(); ++split) {
        CAPTURE(split);
        const auto text = std::wstring(span - split, L',') + fragment + wchar_t{} + L"tail";
        CHECK(bool(SearchNormalizer::BuildIndexTerms(text) == terms + L" tail"));
        CHECK(bool(SearchNormalizer::BuildQueryPlan(text).ftsQuery == query.ftsQuery + L" tail*"));
    }
    const std::wstring word(span + 31, L'a');
    const auto path = L"b-" + word + L"+。+";
    const auto compound = L"b" + word;
    const auto input = path + std::wstring(span + 1, L'甲') + L"C.#";
    CHECK(bool(SearchNormalizer::BuildIndexTerms(input) ==
               L"b " + word + L" " + compound + L" " + compound + L"pp 甲 甲甲 c csharp"));
    // The same spelling as an owned word, a borrowed word and part of an alias.
    CHECK(bool(SearchNormalizer::BuildIndexTerms(word) == word));
    const auto upper = std::wstring(word.size(), L'A');
    const auto borrowed = word + L" " + word + L"_1";
    CHECK(bool(SearchNormalizer::BuildCombinedIndexTerms(upper, borrowed, word + L"#") ==
               word + L" " + word + L"_1 " + word + L"sharp"));
    for (size_t dots = 0; dots <= 5; ++dots) {
        const auto sharp = word + std::wstring(dots, L'.') + L"#";
        const auto source = sharp + L"甲乙" + sharp + wchar_t{} + L"C++";
        CHECK(bool(SearchNormalizer::BuildIndexTerms(source) ==
                   word + L" " + word + L"sharp 甲 乙 甲乙 c cpp"));
    }
}

TEST_CASE("a near-capacity trim does not step over all retained history rows") {
    auto db = winclipboardx::Database::OpenInMemory();
    db->Execute("WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<10000) "
        "INSERT INTO history_items(item_kind,dedup_key,order_rank,created_at,updated_at) "
        "SELECT 'image','key',x,x,x FROM n");
    winclipboardx::HistoryRepository history(*db);
    int progress = 0;
    db->SetCancellationCheck([&] { ++progress; return false; });
    history.TrimToLimit(9999);
    db->SetCancellationCheck({});
    CHECK(progress < 10);  // One callback per 1000 VM instructions, not a wall-clock limit.
    CHECK_FALSE(history.GetById(1));
    CHECK(Scalar(*db, L"SELECT COUNT(*) FROM history_items") == 9999);
}

TEST_CASE("CJK search remains complete across the broad FTS plan threshold") {
    auto db = winclipboardx::Database::OpenInMemory();
    db->Execute("WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<1025) "
        "INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'text','中文','fixture','中 文 中文',x,x,x FROM n");
    winclipboardx::HistoryRepository history(*db);
    history.InsertImage(L"a/中文.png", L"", L"image", false, 0);
    for (const auto ftsRows : {1025, 1024}) {
        const auto page = history.ListPage(ftsRows, 1, L"中文");
        CHECK(page.totalCount == ftsRows + 1);
        REQUIRE(page.size() == 1);
        CHECK(page.front().kind == winclipboardx::ItemKind::Image);
        history.DeleteById(ftsRows);
    }
}

TEST_CASE("incremental ASCII searches match original filters across cache boundaries") {
    using namespace winclipboardx;
    auto db = Database::OpenInMemory();
    InsertSearchFixture(*db);
    db->Execute("WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<600) "
        "INSERT INTO favorites(id,title,note,item_kind,text_content,group_name,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'noise-'||x,'synthetic','','text','synthetic','first','synthetic',x,x,x FROM n");
    HistoryRepository history(*db);
    FavoritesRepository favorites(*db);
    history.InsertText(L"line one\ndisconnected", L"", true, 1000);
    history.InsertText(L"ＣＯＮＮＥＣＴ", L"", false, 1001);
    history.InsertImage(L"images/connect.png", L"", L"image", false, 1002);
    favorites.InsertText(L"body", L"title", L"note", L"disconnected", L"first", 1000);
    favorites.InsertText(L"title", L"connect", L"", L"none", L"second", 1001);
    favorites.InsertText(L"folded", L"ＣＯＮＮＥＣＴ", L"", L"none", L"first", 1002);
    const auto checkHistory = [&](const std::wstring& query, const std::optional<ItemKind> kind) {
        const auto expected = OriginalHistorySearch(*db, query, kind);
        const auto page = history.ListPage(0, 1000, query, kind);
        std::vector<long long> ids;
        for (const auto& item : page) ids.push_back(item.id);
        CHECK(ids == expected);
        CHECK(page.totalCount == static_cast<int>(expected.size()));
        const auto next = history.ListPage(1, 1, query, kind, 512);
        CHECK(next.totalCount == static_cast<int>(expected.size()));
        CHECK(next.size() == (expected.size() > 1 ? 1 : 0));
        if (!next.empty()) {
            CHECK(next.front().id == expected[1]);
            CHECK(next.front().searchPreview == page[1].searchPreview);
        }
    };
    const auto checkFavorites = [&](const std::wstring& query, const std::wstring& group) {
        const auto expected = OriginalFavoriteSearch(*db, query, group);
        const auto page = favorites.SearchPage(0, 1000, query, group);
        std::vector<std::wstring> ids;
        for (const auto& item : page) ids.push_back(item.id);
        CHECK(ids == expected);
        CHECK(page.totalCount == static_cast<int>(expected.size()));
        const auto next = favorites.SearchPage(1, 1, query, group);
        CHECK(next.totalCount == static_cast<int>(expected.size()));
        CHECK(next.size() == (expected.size() > 1 ? 1 : 0));
        if (!next.empty()) CHECK(next.front().id == expected[1]);
    };
    for (const auto& query : {L"c", L"co", L"con", L"connect", L"con", L"con%", L"con%a", L"c", L"co"}) {
        checkHistory(query, std::nullopt);
        checkFavorites(query, L"");
    }
    for (const auto& query : {L"c", L"co", L"con", L"connect"}) {
        checkHistory(query, ItemKind::Text);
        checkFavorites(query, L"first");
    }
    checkHistory(L"connect", ItemKind::Image);
    checkFavorites(L"connect", L"second");
    checkHistory(L"zzmissing", std::nullopt);
    checkHistory(L"zzmissinga", std::nullopt);
    checkFavorites(L"zzmissing", L"");
    checkFavorites(L"zzmissinga", L"");
    int emptyProgress = 0;
    db->SetCancellationCheck([&] { ++emptyProgress; return true; });
    CHECK_NOTHROW(history.ListPage(0, 0, L"zzmissingab"));
    CHECK_NOTHROW(favorites.SearchPage(0, 0, L"zzmissingab"));
    db->SetCancellationCheck({});
    CHECK(emptyProgress == 0);

    auto writer = db->Clone();
    REQUIRE(writer);
    checkHistory(L"conn", std::nullopt);
    checkFavorites(L"conn", L"");
    writer->Execute("UPDATE history_items SET text_content='connect new' WHERE id=1");
    writer->Execute("UPDATE favorites SET title='connect new' WHERE id='noise-1'");
    checkHistory(L"connect", std::nullopt);
    checkFavorites(L"connect", L"");
    db->Execute("BEGIN");
    db->Execute("UPDATE history_items SET text_content='connect temporary' WHERE id=2");
    db->Execute("UPDATE favorites SET title='connect temporary' WHERE id='noise-2'");
    checkHistory(L"conn", std::nullopt);
    checkHistory(L"connect", std::nullopt);
    checkFavorites(L"conn", L"");
    checkFavorites(L"connect", L"");
    db->Execute("ROLLBACK");
    checkHistory(L"connect", std::nullopt);
    checkFavorites(L"connect", L"");
    db->Execute("UPDATE history_items SET text_content='c only' WHERE id<=520");
    db->Execute("UPDATE favorites SET title='c only' WHERE rowid<=520");
    checkHistory(L"c", std::nullopt);
    checkHistory(L"co", std::nullopt);
    checkFavorites(L"c", L"");
    checkFavorites(L"co", L"");
}

TEST_CASE("medium history prefixes narrow only complete candidates from the current snapshot") {
    using namespace winclipboardx;
    using Path = HistoryPageTimings::CountPath;
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    db->Execute("PRAGMA encoding='UTF-16le'");
    test::CreateLegacyV5Fixture(*db);
    int prefixCount = 2048;
    SUBCASE("complete prefix with more than 1024 FTS hits") {}
    SUBCASE("one over the retained limit falls back without losing a match") { ++prefixCount; }
    db->Execute("WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<2047) "
        "INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'text',CASE WHEN x=2 THEN 'xxNESTING' ELSE 'plain' END,'k',"
        "CASE x WHEN 1 THEN 'nesting' WHEN 2 THEN 'noise' ELSE 'nest' END,x,x,x FROM n");
    HistoryPageTimings timings;
    HistoryRepository history(*db, &timings);
    history.InsertImage(L"images/nesting.png", L"", L"image", false, 4000);
    if (prefixCount > 2048) history.InsertText(L"xxNESTING", L"", true, 5000);

    const auto ftsHits = Scalar(*db, L"SELECT count(*) FROM history_fts WHERE history_fts MATCH 'nest*'");
    REQUIRE(ftsHits > 1024);
    REQUIRE(ftsHits <= 2048);
    REQUIRE(history.ListPage(0, 50, L"nest", {}, 512).totalCount == prefixCount);
    CHECK(timings.asciiBodyPrefilter); // FTS fits even if the body/path union has 2,049 matches.
    CHECK(timings.sparse.measured == (prefixCount == 2048));
    const auto same = history.ListPage(prefixCount - 1, 2, L"nest", {}, 512);
    REQUIRE(same.size() == 1);
    CHECK(same.front().id == 1);
    CHECK(timings.countPath == Path::ExactCache);
    CHECK(timings.sparse.measured == (prefixCount == 2048));
    REQUIRE(history.ListPage(0, 513, L"nest", {}, 512).size() == 513);
    CHECK_FALSE(timings.sparse.measured); // Do not convert bulk reads into per-row lookups.
    REQUIRE(history.ListPage(0, 2, L"nest", {}, 512, HistorySortMode::FirstCaptured).size() == 2);
    CHECK_FALSE(timings.sparse.measured); // Preserve the timeline plan.
    const auto expected = OriginalHistorySearch(*db, L"nesting", {});
    const auto next = history.ListPage(0, 50, L"nesting", {}, 512);
    CHECK(timings.countPath == (prefixCount == 2048 ? Path::Narrow : Path::Full));
    if (prefixCount == 2048) CHECK(timings.candidateCount == prefixCount);
    REQUIRE(next.size() == expected.size());
    CHECK(next.totalCount == static_cast<int>(expected.size()));
    for (size_t i = 0; i < expected.size(); ++i) CHECK(next[i].id == expected[i]);
    const auto expectedText = OriginalHistorySearch(*db, L"nest", ItemKind::Text);
    const auto textPage = history.ListPage(1, 2, L"nest", ItemKind::Text, 512);
    REQUIRE(textPage.size() == 2);
    CHECK(textPage.totalCount == static_cast<int>(expectedText.size()));
    CHECK(textPage[0].id == expectedText.at(1));
    CHECK(textPage[1].id == expectedText.at(2));
    CHECK(timings.sparse.filteredOrder); // 2047/2048 text matches; includes a bound kind filter.

    history.ListPage(0, 0, L"nest");
    auto writer = db->Clone();
    HistoryRepository(*writer).InsertText(L"xxnesting", L"", false, 6000);
    CHECK(history.ListPage(0, 0, L"nesting").totalCount == next.totalCount + 1);
    CHECK(timings.countPath == Path::Full);
}

TEST_CASE("medium history and its narrowed word share only the existing sparse slot") {
    using namespace winclipboardx;
    using Path = HistoryPageTimings::CountPath;
    auto db = Database::OpenInMemory();
    db->Execute("WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<2048) "
        "INSERT INTO history_items(id,item_kind,text_content,search_terms,image_rel_path,dedup_key,order_rank,created_at,updated_at) "
        "SELECT x,CASE WHEN x=512 THEN 'image' ELSE 'text' END,CASE WHEN x=511 THEN 'xxArcadey' ELSE 'plain' END,"
        "CASE WHEN x<=510 THEN 'arcade' WHEN x=514 THEN 'arc seed' ELSE 'arc' END,"
        "CASE WHEN x=512 THEN 'images/arcade.png' END,'key',x,x,x FROM n");
    HistoryPageTimings t;
    HistoryRepository history(*db, &t);
    const auto check = [&](const std::wstring& word, int total, Path path, int offset = 0) {
        const auto page = history.ListPage(offset, 50, word, {}, 512);
        CHECK(t.countPath == path);
        REQUIRE(page.totalCount == total);
        const auto ids = OriginalHistorySearch(*db, word, {});
        REQUIRE(ids.size() == static_cast<size_t>(total));
        REQUIRE(page.size() == static_cast<size_t>(std::min(50, total - offset)));
        for (size_t i = 0; i < page.size(); ++i) CHECK(page[i].id == ids[offset + i]);
    };
    SUBCASE("complete sets survive alternating pages and prefer the narrower input") {
        check(L"arc", 2048, Path::Full);
        CHECK(t.sparse.matchedIdScan);
        check(L"arcade", 512, Path::Narrow);
        CHECK_FALSE(t.sparse.matchedIdScan);
        CHECK(t.candidateCount == 2048);
        check(L"arc", 2048, Path::ExactCache, 2039);
        CHECK(t.sparse.matchedIdScan);
        check(L"Arcade", 512, Path::ExactCache, 500);
        CHECK_FALSE(t.sparse.reusedOrder);
        check(L"arcade", 512, Path::ExactCache, 25);
        CHECK_FALSE(t.sparse.reusedOrder); // Overlap extends the ordered prefix to 75.
        check(L"arcade", 512, Path::ExactCache, 25);
        CHECK(t.sparse.reusedOrder);
        check(L"arc", 2048, Path::ExactCache);
        check(L"arcadey", 1, Path::Narrow);
        CHECK(t.candidateCount == 512);
        auto writer = db->Clone();
        writer->Execute("UPDATE history_items SET image_rel_path=NULL WHERE id=512");
        check(L"arcade", 511, Path::Full);
        check(L"arc", 2047, Path::Full);
    }
    SUBCASE("no partial set above the spare limit") {
        db->Execute("UPDATE history_items SET search_terms='arcade' WHERE id=513");
        check(L"arc", 2048, Path::Full);
        check(L"arcade", 513, Path::Narrow);
        CHECK(t.sparse.matchedIdScan);
        check(L"arc", 2048, Path::Full);
    }
    SUBCASE("a typing hint has priority") {
        REQUIRE(history.ListPage(0, 0, L"seed", {}, 512, HistorySortMode::ListOrder, 50).totalCount == 1);
        check(L"arc", 2048, Path::Full);
        check(L"arcade", 512, Path::Narrow);
        check(L"seed", 1, Path::ExactCache);
    }
    SUBCASE("empty result, filters and rollback") {
        check(L"arc", 2048, Path::Full);
        check(L"arctic", 0, Path::Narrow);
        check(L"arc", 2048, Path::ExactCache);
        check(L"arctic", 0, Path::ExactCache);
        CHECK(history.ListPage(0, 50, L"arc", ItemKind::Image, 512).totalCount == 1);
        CHECK(t.countPath == Path::Full);
        db->Execute("BEGIN");
        check(L"arctic", 0, Path::Full);
        db->Execute("ROLLBACK");
        check(L"arctic", 0, Path::Full);
    }
}

TEST_CASE("medium ordered ranges extend across overlaps without dropping future matches") {
    using namespace winclipboardx;
    auto db = Database::OpenInMemory();
    db->Execute("WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<1026) "
        "INSERT INTO history_items(id,item_kind,text_content,search_terms,dedup_key,is_pinned,order_rank,created_at,updated_at) "
        "SELECT x,'text','row '||x,CASE WHEN x%2=1 THEN 'bandage' ELSE 'other' END,'key',x%3=0,x%7,x,x%5 FROM n");
    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    const auto check = [&](int offset, int limit, bool reused, int length = 512) {
        CAPTURE(offset);
        CAPTURE(limit);
        auto expected = db->Prepare(L"SELECT id FROM history_items WHERE id%2=1 "
            L"ORDER BY is_pinned DESC,order_rank DESC,updated_at DESC,id DESC LIMIT ? OFFSET ?");
        expected.Bind(1, limit);
        expected.Bind(2, offset);
        const auto page = history.ListPage(offset, limit, L"band", {}, length);
        REQUIRE(page.totalCount == 513);
        CHECK(timing.sparse.reusedOrder == reused);
        CHECK(timing.sparse.matchedIdScan != reused);
        for (const auto& item : page) {
            REQUIRE(expected.Step());
            CHECK(item.id == expected.ColumnInt64(0));
        }
        CHECK_FALSE(expected.Step());
    };
    check(0, 100, false);
    check(499, 50, false); // A gap, counted from the end.
    check(0, 100, true);
    check(70, 110, false); // An overlapping forward scan.
    check(100, 80, true);
    check(180, 200, false); // Resume from the prefix even when crossing the halfway point.
    check(300, 80, true); // Already in display order, do not reverse again.
    check(360, 200, false);
    check(500, 50, true);
    check(0, 512, true);
    check(100, 30, false, 511);
    check(0, 100, true);
    check(100, 30, false);
    const auto longer = history.ListPage(0, 50, L"bandage", {}, 512);
    CHECK(longer.totalCount == 513);
    CHECK(timing.countPath == HistoryPageTimings::CountPath::Narrow);
    CHECK(timing.candidateCount == 513);
    CHECK_FALSE(timing.sparse.reusedOrder);
    auto writer = db->Clone();
    writer->Execute("UPDATE history_items SET is_pinned=1,order_rank=999 WHERE id=1");
    check(0, 50, false);
    check(0, 50, true);
}

TEST_CASE("medium history resumes at exact sort boundaries and retries cancelled reads") {
    using namespace winclipboardx;
    auto db = Database::OpenInMemory();
    db->Execute("WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<1024) "
        "INSERT INTO history_items(id,item_kind,text_content,search_terms,dedup_key,is_pinned,order_rank,created_at,updated_at) "
        "SELECT x,'text','pathway','pathway','key',4294967297,9223372036854775807,x,0 FROM n");
    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    const auto check = [&](int offset, int limit) {
        const auto page = history.ListPage(offset, limit, L"path", {}, 512);
        REQUIRE(page.totalCount == 1024);
        REQUIRE(page.size() == static_cast<size_t>(std::min(limit, 1024 - offset)));
        for (size_t i = 0; i < page.size(); ++i) CHECK(page[i].id == 1024 - offset - static_cast<int>(i));
    };
    SUBCASE("tie across a page boundary and a gap") {
        check(0, 100);
        check(180, 40);
        CHECK(timing.sparse.matchedIdScan);
        int steps = 0;
        db->SetCancellationCheck([&] { return timing.sparse.matchedIdScan && ++steps == 5; });
        CHECK_THROWS_AS(history.ListPage(100, 100, L"path", {}, 512), std::runtime_error);
        db->SetCancellationCheck({});
        check(100, 100);
        CHECK(timing.sparse.matchedIdScan);
        check(95, 105);
        CHECK(timing.sparse.reusedOrder);
        check(199, 180);
        check(375, 4);
        CHECK(timing.sparse.reusedOrder);
    }
    SUBCASE("non-integral boundaries must not skip their peers") {
        for (const auto sql : {"UPDATE history_items SET order_rank=4.75",
                               "UPDATE history_items SET order_rank=4, updated_at='legacy'",
                               "UPDATE history_items SET updated_at=0, is_pinned=0.5"}) {
            db->Execute(sql);
            check(0, 80);
            check(80, 80);
            check(151, 9);
            CHECK(timing.sparse.reusedOrder);
        }
    }
}

TEST_CASE("repeated history hints keep only one complete sparse prefix in the same snapshot") {
    using namespace winclipboardx;
    using Path = HistoryPageTimings::CountPath;
    auto db = Database::OpenInMemory();
    HistoryPageTimings timings;
    HistoryRepository history(*db, &timings);
    InsertSearchFixture(*db);
    const auto hint = [&](const std::wstring& word, int expected, Path path) {
        const auto page = history.ListPage(0, 0, word, {}, 512, HistorySortMode::ListOrder, 50);
        CHECK(page.empty());
        CHECK(page.totalCount == expected);
        CHECK(timings.countPath == path);
    };
    const auto clear = [&] { history.ListPage(0, 0, L"", {}, 512); };
    db->Execute("UPDATE history_items SET text_content='xxnesting' WHERE id<=510;"
                "UPDATE history_items SET search_terms='nested' WHERE id=511;"
                "UPDATE history_items SET image_rel_path='images/nested' WHERE id=512");
    hint(L"nest", 512, Path::Full);
    CHECK(history.ListPage(0, 0, L"nesting").totalCount == 510);
    clear();
    hint(L"NeST", 512, Path::ExactCache);
    const auto suffix = history.ListPage(0, 50, L"nested", {}, 512);
    REQUIRE(suffix.size() == 2);
    CHECK(timings.countPath == Path::Narrow);
    CHECK(timings.candidateCount == 512);
    CHECK(suffix[0].id == 512);
    CHECK(suffix[1].id == 511);
    clear();
    CHECK(history.ListPage(0, 0, L"nest", ItemKind::Image, 512, HistorySortMode::ListOrder, 50).totalCount == 0);
    CHECK(timings.countPath == Path::Full);
    hint(L"none", 0, Path::Full);
    clear();
    hint(L"none", 0, Path::ExactCache);
    hint(L"nest", 512, Path::Full); // The prior prefix was evicted.
    clear();
    db->Execute("BEGIN");
    hint(L"nest", 512, Path::Full);
    db->Execute("ROLLBACK");
    hint(L"nest", 512, Path::Full);
    clear();
    auto other = db->Clone();
    other->Execute("UPDATE history_items SET text_content='nested' WHERE id=513");
    hint(L"nest", 513, Path::Full);
    clear();
    hint(L"nest", 513, Path::Full); // Still eligible for immediate narrowing, not for the spare slot.
    db->Execute("UPDATE history_items SET text_content='plain' WHERE id=513");
    hint(L"nest", 512, Path::Full);
    clear();
    db->Execute("UPDATE history_items SET text_content='plain' WHERE id=1");
    hint(L"nest", 511, Path::Full);
    clear();
    db->SetCancellationCheck([] { return true; });
    CHECK_THROWS_AS(history.ListPage(0, 0, L"synt", {}, 512, HistorySortMode::ListOrder, 50), std::runtime_error);
    db->SetCancellationCheck({});
    hint(L"synt", 600, Path::Full);
}

TEST_CASE("history suffix edits reuse the complete saved prefix without losing other matches") {
    using namespace winclipboardx;
    using Path = HistoryPageTimings::CountPath;
    auto db = Database::OpenInMemory();
    db->Execute("INSERT INTO history_items(id,item_kind,text_content,search_terms,image_rel_path,dedup_key,order_rank,created_at,updated_at) VALUES"
        "(1,'text','xxNestIng','',NULL,'a',1,1,1),"
        "(2,'text','alias','nested',NULL,'b',2,2,2),"
        "(3,'image',NULL,'','nested.png','c',3,3,3),"
        "(4,'text','nest','',NULL,'d',4,4,4)");
    HistoryPageTimings t;
    HistoryRepository h(*db, &t);
    const auto prime = [&](const std::wstring& word) {
        return h.ListPage(0, 0, word, {}, 512, HistorySortMode::ListOrder, 50).totalCount;
    };
    const auto edit = [&](const std::wstring& word, Path path, std::optional<ItemKind> kind = {}) {
        const auto expected = OriginalHistorySearch(*db, word, kind);
        const auto page = h.ListPage(0, 50, word, kind, 512);
        CHECK(t.countPath == path);
        CHECK(page.totalCount == static_cast<int>(expected.size()));
        REQUIRE(page.size() == expected.size());
        for (size_t i = 0; i < expected.size(); ++i) CHECK(page[i].id == expected[i]);
    };
    REQUIRE(prime(L"nest") == 4);
    edit(L"nesting", Path::Narrow);
    edit(L"neste", Path::Narrow); // Both the FTS alias and the image return.
    CHECK(t.candidateCount == 4);
    edit(L"nested", Path::Narrow);
    CHECK(t.candidateCount == 2); // Prefer the complete active set.
    edit(L"NEsT", Path::ExactCache);
    edit(L"nesting", Path::Narrow);
    edit(L"nest", Path::Full, ItemKind::Image);
    edit(L"nested", Path::Full, ItemKind::Text);
    edit(L"ne_t", Path::Full);
    edit(L"nest%", Path::Full);
    edit(L"nes", Path::Full);
    edit(L"", Path::Full);
    edit(L"nested", Path::Narrow);
    db->Execute("BEGIN");
    edit(L"nest", Path::Full);
    db->Execute("ROLLBACK");
    edit(L"nesting", Path::Full);
    REQUIRE(prime(L"nest") == 4);
    edit(L"nesting", Path::Narrow);
    auto writer = db->Clone();
    writer->Execute("UPDATE history_items SET text_content='plain' WHERE id=4");
    edit(L"nest", Path::Full);
    REQUIRE(prime(L"none") == 0);
    edit(L"", Path::Full);
    edit(L"nonempty", Path::Narrow);
    CHECK(t.candidateCount == 0);
    edit(L"none", Path::ExactCache);
}

TEST_CASE("clearing a typed suffix retains its IDs only for the matching search snapshot") {
    using namespace winclipboardx;
    using Path = HistoryPageTimings::CountPath;
    auto db = Database::OpenInMemory();
    db->Execute("INSERT INTO history_items(id,item_kind,text_content,search_terms,image_rel_path,dedup_key,order_rank,created_at,updated_at) VALUES"
        "(1,'text','xxNested','',NULL,'a',1,1,1),"
        "(2,'text','alias','nested',NULL,'b',2,2,2),"
        "(3,'image',NULL,'','nested.png','c',3,3,3),"
        "(4,'text','nest','',NULL,'d',4,4,4),"
        "(5,'text','other','',NULL,'e',5,5,5)");
    HistoryPageTimings t;
    HistoryRepository h(*db, &t);
    const auto check = [&](const std::wstring& word, Path path, int offset = 0, std::optional<ItemKind> filter = {}) {
        const auto ids = OriginalHistorySearch(*db, word, filter);
        const auto page = h.ListPage(offset, 2, word, filter, 512);
        CHECK(t.countPath == path);
        REQUIRE(page.totalCount == static_cast<int>(ids.size()));
        REQUIRE(page.size() == static_cast<size_t>(std::clamp(page.totalCount - offset, 0, 2)));
        for (size_t i = 0; i < page.size(); ++i) CHECK(page[i].id == ids[offset + i]);
    };
    const auto hint = [&] { return h.ListPage(0, 0, L"nest", {}, 512, HistorySortMode::ListOrder, 50).totalCount; };
    REQUIRE(hint() == 4);
    check(L"nested", Path::Narrow);
    check(L"", Path::Full);
    check(L"", Path::ExactCache, 2);
    SUBCASE("cleared pages never use the matched IDs and retyping keeps both sets") {
        check(L"", Path::ExactCache, 4);
        CHECK(hint() == 4);
        CHECK(t.countPath == Path::ExactCache);
        check(L"NeStEd", Path::ExactCache, 1);
        check(L"nesting", Path::Narrow);
        CHECK(t.candidateCount == 4);
        check(L"", Path::Full);
        check(L"nesting", Path::ExactCache); // An empty suffix result, not the five unfiltered rows.
        check(L"nested", Path::Narrow);
    }
    SUBCASE("filter changes cannot read the unfiltered total or the other suffix") {
        check(L"", Path::Full, 0, ItemKind::Image);
        check(L"nested", Path::Full, 0, ItemKind::Text);
        check(L"nested", Path::Narrow);
    }
    SUBCASE("a changed snapshot invalidates both totals and the candidate IDs") {
        auto writer = db->Clone();
        writer->Execute("DELETE FROM history_items WHERE id=3");
        check(L"", Path::Full);
        check(L"nested", Path::Full);
        REQUIRE(hint() == 3);
        check(L"nested", Path::Narrow);
        check(L"", Path::Full);
        db->Execute("BEGIN; DELETE FROM history_items WHERE id=1");
        check(L"", Path::Full);
        check(L"nested", Path::Full);
        db->Execute("ROLLBACK");
        check(L"nested", Path::Full);
        check(L"", Path::Full);
    }
}

TEST_CASE("identical in-flight counts yield to the page before starting a speculative frame") {
    using namespace winclipboardx;
    auto db = Database::OpenInMemory();
    HistoryPageTimings timings;
    HistoryRepository history(*db, &timings);
    InsertSearchFixture(*db);
    history.InsertText(L"Needle" + std::wstring(132000, L'x'), L"large", false, 1000);
    REQUIRE(Scalar(*db, L"SELECT count(*) FROM history_bodies") == 1);
    HistoryPrimeHandoff handoff(L"need");
    handoff.SetSuccessor(L"need");
    int continued = 0, yielded = 0;
    db->SetCancellationCheck([&] {
        if (handoff.CanFinish()) { ++continued; return false; }
        ++yielded;
        return true;
    });
    const auto hint = history.ListPage(0, 0, L"need", {}, 512, HistorySortMode::ListOrder, 50, &handoff);
    db->SetCancellationCheck({});
    REQUIRE(continued > 0);
    CHECK(yielded == 1);
    CHECK_FALSE(handoff.CanFinish());
    CHECK(hint.empty());
    CHECK(hint.totalCount == 1);
    CHECK_FALSE(timings.primedFrame);
    SUBCASE("unchanged snapshot") {
        const auto page = history.ListPage(0, 50, L"need", {}, 512);
        REQUIRE(page.size() == 1);
        CHECK(timings.countPath == HistoryPageTimings::CountPath::ExactCache);
        CHECK(timings.sparse.sharedFrameRows == 1);
        CHECK(page.front().searchPreview.find(L"Needle") == 0);
    }
    SUBCASE("external write before dispatch") {
        auto writer = db->Clone();
        writer->Execute("UPDATE history_items SET text_content='needle' WHERE id=1");
        CHECK(history.ListPage(0, 50, L"need", {}, 512).totalCount == 2);
        CHECK(timings.countPath == HistoryPageTimings::CountPath::Full);
    }
}

TEST_CASE("incremental sparse searches avoid a second full count scan") {
    using namespace winclipboardx;
    auto db = Database::OpenInMemory();
    db->Execute("WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<2000) "
        "INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'text', printf('%04096d',0)||CASE WHEN x<=8 THEN ' disconnected' ELSE '' END, "
        "'fixture',CASE WHEN x<=8 THEN 'disconnected' ELSE 'noise' END,x,x,x FROM n");
    db->Execute("WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<2000) "
        "INSERT INTO favorites(id,title,note,item_kind,text_content,group_name,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'f'||x,'noise','','text',printf('%04096d',0)||CASE WHEN x<=8 THEN ' disconnected' ELSE '' END, "
        "'group',CASE WHEN x<=8 THEN 'disconnected' ELSE 'noise' END,x,x,x FROM n");
    HistoryPageTimings timings;
    HistoryRepository history(*db, &timings), freshHistory(*db);
    FavoritesRepository favorites(*db), freshFavorites(*db);
    REQUIRE(history.ListPage(0, 0, L"c").totalCount == 8);
    CHECK(timings.countPath == HistoryPageTimings::CountPath::Full);
    REQUIRE(favorites.SearchPage(0, 0, L"c").totalCount == 8);
    int progress = 0;
    db->SetCancellationCheck([&] { ++progress; return false; });
    CHECK(history.ListPage(0, 0, L"co").totalCount == 8);
    CHECK(timings.countPath == HistoryPageTimings::CountPath::Narrow);
    CHECK(timings.candidateCount == 8);
    const auto historyNarrow = progress; progress = 0;
    CHECK(freshHistory.ListPage(0, 0, L"co").totalCount == 8);
    const auto historyFull = progress; progress = 0;
    CHECK(favorites.SearchPage(0, 0, L"co").totalCount == 8);
    const auto favoriteNarrow = progress; progress = 0;
    CHECK(freshFavorites.SearchPage(0, 0, L"co").totalCount == 8);
    const auto favoriteFull = progress;
    db->SetCancellationCheck({});
    CHECK(historyFull > 10);
    CHECK(favoriteFull > 10);
    CHECK(historyNarrow * 4 < historyFull);
    CHECK(favoriteNarrow * 4 < favoriteFull);
    for (const auto& query : {L"con", L"connect"}) {
        CHECK(history.ListPage(0, 0, query).totalCount == 8);
        CHECK(favorites.SearchPage(0, 0, query).totalCount == 8);
    }
    CHECK(history.ListPage(0, 0, L"connect").totalCount == 8);
    CHECK(timings.countPath == HistoryPageTimings::CountPath::ExactCache);
}

TEST_CASE("px1593 incremental candidates see concurrent WAL commits only on the next page") {
    using namespace winclipboardx;
    struct Directory {
        std::filesystem::path path = std::filesystem::temp_directory_path() /
            (L"winclipboardx-prefix-race-" + std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()));
        Directory() {
            if (!std::filesystem::create_directory(path)) throw std::runtime_error("Fixture directory already exists");
        }
        ~Directory() { std::error_code error; std::filesystem::remove_all(path, error); }
    } directory;
    auto db = Database::OpenFile((directory.path / L"synthetic.db").wstring());
    db->Execute("PRAGMA journal_mode=WAL");
    db->Execute("WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<600) "
        "INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'text',CASE WHEN x<=500 THEN 'connect' ELSE 'noise' END,'key', "
        "CASE WHEN x<=500 THEN 'connect' ELSE 'noise' END,x,x,x FROM n");
    db->Execute("WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<600) "
        "INSERT INTO favorites(id,title,note,item_kind,text_content,group_name,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'f'||x,CASE WHEN x<=500 THEN 'connect' ELSE 'noise' END,'','text','', 'group', "
        "CASE WHEN x<=500 THEN 'connect' ELSE 'noise' END,x,x,x FROM n");
    HistoryRepository history(*db);
    FavoritesRepository favorites(*db);
    auto writer = db->Clone();
    REQUIRE(writer);
    REQUIRE(history.ListPage(0, 0, L"c").totalCount == 500);
    db->SetCancellationCheck([] { return true; });
    CHECK_THROWS_AS(history.ListPage(0, 0, L"co"), std::runtime_error);
    db->SetCancellationCheck({});
    bool modified = false;
    db->SetCancellationCheck([&] {
        if (!modified) {
            writer->Execute("UPDATE history_items SET text_content='connect' WHERE id=600");
            modified = true;
        }
        return false;
    });
    const auto historyPage = history.ListPage(0, 0, L"co");
    db->SetCancellationCheck({});
    CHECK(modified);
    CHECK(historyPage.totalCount == 500);
    CHECK(history.ListPage(0, 0, L"con").totalCount == 501);
    REQUIRE(favorites.SearchPage(0, 0, L"c").totalCount == 500);
    db->SetCancellationCheck([] { return true; });
    CHECK_THROWS_AS(favorites.SearchPage(0, 0, L"co"), std::runtime_error);
    db->SetCancellationCheck({});
    modified = false;
    db->SetCancellationCheck([&] {
        if (!modified) {
            writer->Execute("UPDATE favorites SET title='connect' WHERE id='f600'");
            modified = true;
        }
        return false;
    });
    const auto favoritePage = favorites.SearchPage(0, 0, L"co");
    db->SetCancellationCheck({});
    CHECK(modified);
    CHECK(favoritePage.totalCount == 500);
    CHECK(favorites.SearchPage(0, 0, L"con").totalCount == 501);
}

TEST_CASE("ASCII body screening keeps matches across groups and at the last legal start") {
    using namespace winclipboardx;
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    auto query = db->Prepare(L"SELECT wcx_may_contain_ascii_word(?1,?2), ?1 LIKE ('%' || ?2 || '%')");
    for (const auto& word : {std::wstring(L"a1a"), std::wstring(L"1ab9"), std::wstring(L"connect"), std::wstring(62, L'a') + L"9z"}) {
        const auto check = [&](const std::wstring& body, bool expected) {
            query.Bind(1, body);
            query.Bind(2, word);
            REQUIRE(query.Step());
            CHECK(query.ColumnInt(0) == expected);
            CHECK(query.ColumnInt(1) == expected);
            query.Reset();
        };
        auto mixed = word;
        for (auto& ch : mixed) if (ch >= L'a' && ch <= L'z') ch -= L'a' - L'A';
        check(word.substr(1), false);
        auto decoy = mixed;
        decoy[1] = L'!'; // Same endpoints cannot prove a match.
        check(decoy + mixed, true);
        for (int start = 0; start < 32; ++start) {
            auto body = std::wstring(start, L'\u4e00') + mixed;
            check(body, true); // Ends at the last code unit.
            body.append(32, word.front());
            check(body, true); // Every lane, with room for another group.
            body[start + 1] = L'!';
            check(body, false);
        }
    }
}

TEST_CASE("fresh sparse ASCII history counts and pages match native SQL across encodings") {
    using namespace winclipboardx;
    struct Encoding { const char* pragma; const wchar_t* name; };
    for (const auto& encoding : {Encoding{"PRAGMA encoding='UTF-16le'", L"UTF-16le"},
             Encoding{"PRAGMA encoding='UTF-8'", L"UTF-8"}, Encoding{"PRAGMA encoding='UTF-16be'", L"UTF-16be"}}) {
        auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
        db->Execute(encoding.pragma);
        test::CreateLegacyV5Fixture(*db);
        {
            auto actualEncoding = db->Prepare(L"PRAGMA encoding");
            REQUIRE(actualEncoding.Step());
            REQUIRE(actualEncoding.ColumnText(0) == encoding.name);
        }
        db->Execute("WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<1100) "
            "INSERT INTO history_items(id,item_kind,text_content,dedup_key,search_terms,is_pinned,"
            "order_rank,created_at,updated_at) "
            "SELECT x,'text','filler','fixture','noise',x%2,x%3,x,x%2 FROM n");
        db->Execute("UPDATE history_items SET text_content=CASE id "
            "WHEN 1 THEN 'unrelated' WHEN 2 THEN 'xxNeEdLexx' "
            "WHEN 3 THEN replace(hex(zeroblob(40000)),'0','x')||'NeEdLe' "
            "WHEN 4 THEN 'line'||char(10)||char(128512)||'xxNeEdLexx' "
            "WHEN 5 THEN 'needle'||char(0)||'tail' WHEN 6 THEN 'head'||char(0)||'needle' "
            "WHEN 7 THEN NULL WHEN 8 THEN x'6e6565646c65' "
            "WHEN 11 THEN 'needle' WHEN 12 THEN 'needle' WHEN 13 THEN 'xxAbC123yy' "
            "WHEN 14 THEN replace(hex(zeroblob(40)),'0','z') WHEN 15 THEN 'xxabc123yy' "
            "WHEN 16 THEN 'abc'||char(17)||'23' " // Folding bit 0x20 alone would turn control 17 into '1'.
            "ELSE text_content END, search_terms=CASE WHEN id IN (1,11,12) THEN 'needle' ELSE 'noise' END, "
            "item_kind=CASE WHEN id IN (10,12,17) THEN 'image' ELSE 'text' END, "
            "image_rel_path=CASE WHEN id IN (9,11,17) THEN 'needle' END, "
            "thumb_rel_path=CASE WHEN id IN (10,11,18) THEN 'needle' END WHERE id<=18");
        // A complete medium-sized prefix should retain even matches found by body or path alone.
        db->Execute("UPDATE history_items SET search_terms=search_terms || ' nee' WHERE id>19");
        if (std::wstring_view(encoding.name) == L"UTF-16le") {
            // Include malformed stored text; the native predicate, not the fast screen, decides its membership.
            db->Execute("UPDATE history_items SET text_content=CAST(x'00D878006E006500650064006C006500' AS TEXT) WHERE id=19");
        }
        CHECK(Scalar(*db, L"SELECT typeof(text_content)='blob' FROM history_items WHERE id=8") == 1);
        CHECK(Scalar(*db, L"SELECT length(text_content)>65536 FROM history_items WHERE id=3") == 1);
        CHECK(Scalar(*db, L"SELECT COUNT(*) FROM history_fts WHERE history_fts MATCH 'needle*' "
                          L"AND rowid IN (2,3,4,5,6,8)") == 0);

        const std::pair<std::wstring, std::wstring> queries[] = {
            {L"NeEdLe", L"needle"}, {L"eed", L"eed"}, {L"aBc123", L"abc123"},
            {L"ne", L"ne"}, {std::wstring(65, L'z'), std::wstring(65, L'z')}, {L"zzmissing", L"zzmissing"}};
        for (int sensitive = 0; sensitive != 2; ++sensitive) {
            if (sensitive) db->Execute("PRAGMA case_sensitive_like=ON"); // May be unavailable; the reference remains authoritative.
            for (const auto& query : queries) {
                const auto bind = [](Database::Statement& statement, const std::wstring& word) {
                    const auto pattern = L"%" + word + L"%";
                    statement.Bind(1, word + L"*");
                    for (int i = 2; i <= 4; ++i) statement.Bind(i, pattern);
                };
                const std::wstring where = L"FROM history_items WHERE ((item_kind='text' AND "
                    L"(id IN (SELECT rowid FROM history_fts WHERE history_fts MATCH ?) OR "
                    L"COALESCE(text_content,'') LIKE ?)) OR COALESCE(image_rel_path,'') LIKE ? "
                    L"OR COALESCE(thumb_rel_path,'') LIKE ?) ";
                auto count = db->Prepare(L"SELECT COUNT(*) " + where);
                bind(count, query.second);
                REQUIRE(count.Step());
                auto ordered = db->Prepare(L"SELECT id " + where +
                    L"ORDER BY is_pinned DESC, order_rank DESC, updated_at DESC, id DESC");
                bind(ordered, query.second);
                std::vector<long long> expected;
                while (ordered.Step()) expected.push_back(ordered.ColumnInt64(0));
                CHECK(count.ColumnInt64(0) == static_cast<long long>(expected.size()));
                if (query.second == L"abc123") CHECK(std::count(expected.begin(), expected.end(), 16) == 0);
                if (query.second == L"needle") {
                    const auto has = [&](long long id) { return std::find(expected.begin(), expected.end(), id) != expected.end(); };
                    const bool mixedLike = Scalar(*db, L"SELECT 'xxNeEdLexx' LIKE '%needle%'") != 0;
                    CHECK(has(1)); // FTS only.
                    CHECK(has(2) == mixedLike); CHECK(has(3) == mixedLike); CHECK(has(4) == mixedLike);
                    CHECK(has(5)); CHECK_FALSE(has(6)); CHECK_FALSE(has(7));
                    CHECK(has(8) == (Scalar(*db, L"SELECT COALESCE(text_content,'') LIKE '%needle%' "
                                                  L"FROM history_items WHERE id=8") != 0));
                    CHECK(has(9)); CHECK(has(10)); CHECK(has(17)); CHECK(has(18));
                    CHECK(std::count(expected.begin(), expected.end(), 11) == 1); // FTS, body, and both paths overlap.
                    CHECK_FALSE(has(12)); // Image body and FTS alone do not qualify.
                    HistoryPageTimings narrowTiming;
                    HistoryRepository narrowed(*db, &narrowTiming);
                    const auto prefixRows = narrowed.ListPage(0, 0, L"nee").totalCount;
                    REQUIRE(Scalar(*db, L"SELECT count(*) FROM history_fts WHERE history_fts MATCH 'nee*'") > 1024);
                    auto prefixReference = db->Prepare(L"SELECT COUNT(*) " + where);
                    bind(prefixReference, L"nee");
                    REQUIRE(prefixReference.Step());
                    CHECK(prefixRows == prefixReference.ColumnInt(0));
                    CHECK(narrowTiming.countPath == HistoryPageTimings::CountPath::Full);
                    CHECK(narrowTiming.asciiBodyPrefilter == (std::wstring_view(encoding.name) == L"UTF-16le"));
                    const auto result = narrowed.ListPage(0, 50, query.first, {}, 512);
                    CHECK(narrowTiming.countPath == HistoryPageTimings::CountPath::Narrow);
                    CHECK(narrowTiming.candidateCount == prefixRows);
                    CHECK(narrowTiming.asciiBodyPrefilter == (std::wstring_view(encoding.name) == L"UTF-16le"));
                    CHECK(result.totalCount == count.ColumnInt(0));
                    REQUIRE(result.size() == expected.size());
                    for (size_t i = 0; i < result.size(); ++i) CHECK(result[i].id == expected[i]);
                }
                for (const auto& trial : {std::pair{0, 0}, std::pair{0, 50}, std::pair{1, 2}}) {
                    HistoryPageTimings timing;
                    HistoryRepository history(*db, &timing); // Each trial starts without a prefix candidate set.
                    const auto actual = history.ListPage(trial.first, trial.second, query.first);
                    CHECK(timing.countPath == HistoryPageTimings::CountPath::Full);
                    CHECK(timing.asciiBodyPrefilter == (std::wstring_view(encoding.name) == L"UTF-16le" &&
                          query.second.size() >= 3 && query.second.size() <= 64));
                    CHECK(actual.totalCount == count.ColumnInt(0));
                    std::vector<long long> ids;
                    for (const auto& item : actual) ids.push_back(item.id);
                    const auto first = std::min(static_cast<size_t>(trial.first), expected.size());
                    const auto last = std::min(first + static_cast<size_t>(trial.second), expected.size());
                    CHECK(ids == std::vector<long long>(expected.begin() + first, expected.begin() + last));
                }
            }
        }
    }
}

TEST_CASE("packed history counts merge text and path hits once before narrowing") {
    using namespace winclipboardx;
    using Path = HistoryPageTimings::CountPath;
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    db->Execute("PRAGMA encoding='UTF-16le'");
    test::CreateLegacyV5Fixture(*db);
    db->Execute("WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<10) "
        "INSERT INTO history_items(id,item_kind,text_content,search_terms,image_rel_path,thumb_rel_path,"
        "dedup_key,is_pinned,order_rank,created_at,updated_at) "
        "SELECT x,CASE WHEN x IN (4,5,7) THEN 'image' ELSE 'text' END,"
        "CASE WHEN x IN (2,6) THEN hex(zeroblob(4096))||'NeEdLe' "
        "WHEN x=8 THEN hex(zeroblob(70000))||'needle' WHEN x IN (7,9) THEN 'needle' END,"
        "CASE WHEN x IN (1,6,7) THEN 'needle' ELSE 'noise' END,"
        "CASE WHEN x IN (3,4,6) THEN 'Needle.png' END,CASE WHEN x IN (5,6,9) THEN 'needle.jpg' END,"
        "'key',x%2,x,x,x FROM n");
    // Reference the uncompressed logical text before migration, including the image exclusions.
    const auto expected = OriginalHistorySearch(*db, L"needle", {});
    REQUIRE(expected.size() == 8);
    EnsureSchema(*db);
    REQUIRE(Scalar(*db, L"SELECT count(*) FROM history_items WHERE length(text_z)>0") == 2);
    REQUIRE(Scalar(*db, L"SELECT count(*) FROM history_bodies") == 1);
    db->Execute("DELETE FROM history_body_screen WHERE doc=2"); // Missing evidence must fall back to the body.
    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    const auto check = [&](const wchar_t* query, Path path) {
        const auto page = history.ListPage(0, 50, query, {}, 512);
        CHECK(timing.countPath == path);
        CHECK(timing.asciiBodyPrefilter == (path == Path::Full));
        CHECK(page.totalCount == static_cast<int>(expected.size()));
        REQUIRE(page.size() == expected.size());
        for (size_t i = 0; i < expected.size(); ++i) CHECK(page[i].id == expected[i]);
    };
    check(L"nee", Path::Full);
    check(L"needle", Path::Narrow);
    check(L"needle", Path::ExactCache);
    db->Execute("UPDATE history_items SET thumb_rel_path='needle' WHERE id=10");
    CHECK(history.ListPage(0, 0, L"needle").totalCount == 9);
    CHECK(timing.countPath == Path::Full);

    // A small FTS set does not bound the number of path matches. Never narrow a partial set.
    db->Execute("WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<2049) "
        "INSERT INTO history_items(item_kind,search_terms,image_rel_path,dedup_key,order_rank,created_at,updated_at) "
        "SELECT 'text',CASE WHEN x=1 THEN 'band wide' ELSE 'wide' END,"
        "CASE WHEN x=2049 THEN 'bandage' ELSE 'band' END,'key',x,x,x FROM n");
    db->SetCancellationCheck([] { return true; });
    CHECK_THROWS_AS(history.ListPage(0, 0, L"band"), std::runtime_error);
    db->SetCancellationCheck({});
    CHECK(history.ListPage(0, 0, L"band").totalCount == 2049);
    CHECK(timing.countPath == Path::Full);
    CHECK(timing.asciiBodyPrefilter);
    CHECK(history.ListPage(0, 0, L"bandage").totalCount == 1);
    CHECK(timing.countPath == Path::Full);
    CHECK(history.ListPage(0, 0, L"wide").totalCount == 2049);
    CHECK_FALSE(timing.asciiBodyPrefilter);
}

TEST_CASE("medium narrowed body screening leaves sparse, filtered and broad searches alone") {
    using namespace winclipboardx;
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    db->Execute("PRAGMA encoding='UTF-16le'");
    test::CreateLegacyV5Fixture(*db);
    auto add = db->Prepare(L"INSERT INTO history_items(id,item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        L"VALUES(?1,'text','xxAbcdef','fixture',?2,?1,?1,?1)");
    int rows = 0;
    const auto grow = [&](int size, const wchar_t* terms) {
        while (rows < size) { add.Bind(1, ++rows); add.Bind(2, std::wstring(terms)); add.Execute(); add.Reset(); }
    };
    const auto check = [&](std::optional<ItemKind> kind, bool screening, int ftsHits) {
        HistoryPageTimings timings;
        HistoryRepository history(*db, &timings);
        REQUIRE(Scalar(*db, L"SELECT count(*) FROM history_fts WHERE history_fts MATCH 'abcdef*'") == ftsHits);
        REQUIRE(history.ListPage(0, 0, L"abc", kind).totalCount == rows);
        CHECK(timings.countPath == HistoryPageTimings::CountPath::Full);
        CHECK(timings.asciiBodyPrefilter == (!kind && rows <= 2048));
        const auto page = history.ListPage(rows - 1, 2, L"abcdef", kind, 512);
        CHECK(timings.countPath == HistoryPageTimings::CountPath::Narrow);
        CHECK(timings.candidateCount == rows);
        CHECK(timings.asciiBodyPrefilter == screening);
        CHECK(page.totalCount == rows);
        REQUIRE(page.size() == 1);
        CHECK(page.front().id == 1);
    };
    grow(512, L"abc"); check({}, false, 0);
    grow(513, L"abc"); check({}, true, 0); check(ItemKind::Text, false, 0);
    {
        HistoryPageTimings timings;
        HistoryRepository history(*db, &timings);
        REQUIRE(history.ListPage(0, 0, L"abc").totalCount == rows);
        db->SetCancellationCheck([] { return true; });
        CHECK_THROWS(history.ListPage(0, 0, L"abcdef"));
        db->SetCancellationCheck({});
        CHECK(history.ListPage(0, 0, L"abcdef").totalCount == rows);
        CHECK(timings.countPath == HistoryPageTimings::CountPath::Narrow);
        CHECK(timings.asciiBodyPrefilter);
    }
    db->Execute("UPDATE history_items SET search_terms='abcdef'");
    grow(1024, L"abcdef"); check({}, true, 1024);
    grow(1025, L"abcdef"); check({}, false, 1025);
    grow(2048, L"abcdef"); check({}, false, 2048);
    HistoryPageTimings timings;
    HistoryRepository history(*db, &timings);
    db->Execute("BEGIN");
    CHECK(history.ListPage(0, 0, L"abc").totalCount == 2048);
    CHECK_FALSE(timings.asciiBodyPrefilter); // Explicit transactions do not retain prefix IDs.
    db->Execute("ROLLBACK");
    grow(2049, L"abcdef");
    CHECK(history.ListPage(0, 0, L"abc").totalCount == 2049);
    CHECK_FALSE(timings.asciiBodyPrefilter); // More than 2,048 FTS hits: original aggregate COUNT(*).
    CHECK(history.ListPage(0, 0, L"abcdef").totalCount == 2049);
    CHECK(timings.countPath == HistoryPageTimings::CountPath::Full);
    CHECK_FALSE(timings.asciiBodyPrefilter);
}
