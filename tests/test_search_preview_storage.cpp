#include <doctest/doctest.h>

#include "LegacySchemaFixture.h"
#include "ReferenceSearchPreview.h"
#include "storage/BodyScreen.h"
#include "storage/Database.h"
#include "storage/HistoryRepository.h"
#include "storage/FavoritesRepository.h"
#include "storage/Schema.h"

#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace winclipboardx;

struct PreviewRepositoryFixture {
    std::unique_ptr<Database> database = Database::OpenInMemory();
    HistoryRepository history{*database};
    FavoritesRepository favorites{*database};

    long long Insert(const std::wstring& text, const std::wstring& id, long long timestamp = 100) {
        const auto historyId = history.InsertText(text, L"test:" + id, false, timestamp);
        favorites.InsertText(id, L"Shared heading", L"Original note", text, L"Work", timestamp);
        return historyId;
    }
};

size_t UnicodeLength(const std::wstring& value) {
    size_t length = 0;
    for (size_t index = 0; index < value.size(); ++index) {
        const auto character = static_cast<unsigned int>(value[index]);
        if (character >= 0xD800 && character <= 0xDBFF) {
            REQUIRE(index + 1 < value.size());
            const auto following = static_cast<unsigned int>(value[++index]);
            REQUIRE(following >= 0xDC00);
            REQUIRE(following <= 0xDFFF);
        } else {
            CHECK_FALSE((character >= 0xDC00 && character <= 0xDFFF));
        }
        ++length;
    }
    return length;
}

void CheckContext(const std::wstring& preview, const std::wstring& match,
                  const bool leadingEllipsis, const bool trailingEllipsis) {
    REQUIRE_FALSE(preview.empty());
    CHECK(preview.find(match) != std::wstring::npos);
    CHECK(UnicodeLength(preview) <= 222);
    CHECK((preview.front() == L'…') == leadingEllipsis);
    CHECK((preview.back() == L'…') == trailingEllipsis);
}
} // namespace

TEST_CASE("repository search projects deep body context separately from bounded list text and full stored content") {
    PreviewRepositoryFixture fixture;
    const std::wstring text = L"Shared heading\n" + std::wstring(12000, L'x') +
        L"\n附近 糖果 苹果 " + std::wstring(1000, L'z');
    const auto id = fixture.Insert(text, L"deep-body");
    const auto history = fixture.history.ListPage(0, 10, L"糖果", std::nullopt, 512);
    const auto favorites = fixture.favorites.SearchPage(0, 10, L"糖果", L"Work", FavoriteSortMode::RecentUpdated, 512);
    REQUIRE(history.size() == 1);
    REQUIRE(favorites.size() == 1);
    CHECK(history.totalCount == 1);
    CHECK(favorites.totalCount == 1);
    CheckContext(history.front().searchPreview, L"糖果 苹果", true, true);
    CheckContext(favorites.front().searchPreview, L"糖果 苹果", true, true);
    CHECK(history.front().textContent == text.substr(0, 512));
    CHECK(favorites.front().textContent == text.substr(0, 512));
    CHECK(history.front().textContent.find(L"糖果") == std::wstring::npos);
    CHECK(favorites.front().textContent.find(L"糖果") == std::wstring::npos);
    const auto storedHistory = fixture.history.GetById(id);
    const auto storedFavorite = fixture.favorites.GetById(L"deep-body");
    REQUIRE(storedHistory.has_value());
    REQUIRE(storedFavorite.has_value());
    CHECK(storedHistory->textContent == text);
    CHECK(storedFavorite->textContent == text);
    CHECK(storedHistory->searchPreview.empty());
    CHECK(storedFavorite->searchPreview.empty());
    const auto ordinaryHistory = fixture.history.ListPage(0, 10, L"", std::nullopt, 512);
    const auto ordinaryFavorites = fixture.favorites.SearchPage(0, 10, L"", L"Work", FavoriteSortMode::RecentUpdated, 512);
    REQUIRE(ordinaryHistory.size() == 1);
    REQUIRE(ordinaryFavorites.size() == 1);
    CHECK(ordinaryHistory.front().searchPreview.empty());
    CHECK(ordinaryFavorites.front().searchPreview.empty());
}

TEST_CASE("repository search context handles ASCII case beginning end and supplementary Unicode boundaries") {
    PreviewRepositoryFixture fixture;
    std::wstring text;
    std::wstring query;
    std::wstring matchedText;
    bool leadingEllipsis = false;
    bool trailingEllipsis = false;
    SUBCASE("near start retains original ASCII case and appends an ellipsis") {
        text = L"CaNdY start\n" + std::wstring(400, L'x');
        query = L"CANDY"; matchedText = L"CaNdY";
        trailingEllipsis = true;
    }
    SUBCASE("near end keeps the match and has only a leading ellipsis") {
        text = L"Shared heading\n" + std::wstring(12000, L'x') + L"\n尾部糖果";
        query = matchedText = L"糖果";
        leadingEllipsis = true;
    }
    SUBCASE("second line matches without truncation at the newline") {
        text = L"Heading\n糖果 苹果";
        query = matchedText = L"糖果";
    }
    SUBCASE("emoji before and inside context remain complete UTF16 pairs") {
        std::wstring emojiRun;
        for (int index = 0; index < 260; ++index) emojiRun += L"\U0001F36C";
        text = L"Shared heading\n" + std::wstring(12000, L'x') + emojiRun + L"糖果" + emojiRun;
        query = matchedText = L"糖果";
        leadingEllipsis = trailingEllipsis = true;
    }
    fixture.Insert(text, L"boundary");
    const auto history = fixture.history.ListPage(0, 10, query, std::nullopt, 512);
    const auto favorites = fixture.favorites.SearchPage(0, 10, query, L"", FavoriteSortMode::RecentUpdated, 512);
    REQUIRE(history.size() == 1);
    REQUIRE(favorites.size() == 1);
    CheckContext(history.front().searchPreview, matchedText, leadingEllipsis, trailingEllipsis);
    CheckContext(favorites.front().searchPreview, matchedText, leadingEllipsis, trailingEllipsis);
}

TEST_CASE("repository snippet parameters treat SQL quotes as literal query data") {
    PreviewRepositoryFixture fixture;
    const std::wstring query = L"' OR 1=1 --";
    const std::wstring text = L"Shared heading\n" + std::wstring(12000, L'x') + L" literal " + query + L" end";
    const auto matchingId = fixture.Insert(text, L"quoted");
    fixture.Insert(L"unrelated ordinary paragraph", L"unrelated", 200);
    const auto history = fixture.history.ListPage(0, 10, query, std::nullopt, 512);
    const auto favorites = fixture.favorites.SearchPage(0, 10, query, L"", FavoriteSortMode::RecentUpdated, 512);
    REQUIRE(history.size() == 1);
    REQUIRE(favorites.size() == 1);
    CHECK(history.front().id == matchingId);
    CHECK(favorites.front().id == L"quoted");
    CheckContext(history.front().searchPreview, query, true, false);
    CheckContext(favorites.front().searchPreview, query, true, false);
    CHECK(fixture.history.ListPage(0, 10, L"").totalCount == 2);
    CHECK(fixture.favorites.SearchPage(0, 10, L"").totalCount == 2);
}

TEST_CASE("px1593 bounded large body projection agrees with SQLite at hit and paging boundaries") {
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    std::wstring encoding;
    SUBCASE("UTF-8") { db->Execute("PRAGMA encoding='UTF-8'"); encoding = L"UTF-8"; }
    SUBCASE("UTF-16le") { db->Execute("PRAGMA encoding='UTF-16le'"); encoding = L"UTF-16le"; }
    SUBCASE("UTF-16be") { db->Execute("PRAGMA encoding='UTF-16be'"); encoding = L"UTF-16be"; }
    test::CreateLegacyV5Fixture(*db);
    auto actual = db->Prepare(L"PRAGMA encoding");
    REQUIRE(actual.Step());
    REQUIRE(actual.ColumnText(0) == encoding);
    HistoryRepository history(*db);
    // Keep an FTS-only match too: a missing body literal must still try the legacy path fields.
    auto insert = db->Prepare(L"INSERT INTO history_items(item_kind,text_content,image_rel_path,dedup_key,search_terms,"
        L"order_rank,created_at,updated_at) VALUES('text',?,'legacy/Needle.png','key','needle',1,1,1)");
    const std::wstring tail(70000, L'z');
    for (const auto& body : std::vector<std::wstring>{L"😀NeEdLe" + tail, std::wstring(65535,L'x') + L"😀Needle" + tail,
            std::wstring(65300,L'x') + L"Needle" + tail, tail, std::wstring(L"x\0Needle",8) + tail}) {
        insert.Bind(1, body); insert.Execute(); insert.Reset();
    }
    CHECK_FALSE(db->TryHistoryProjectionPrefix(1, 512, L"needle", encoding).empty());
    for (int i = 2; i <= 5; ++i) CHECK(db->TryHistoryProjectionPrefix(i, 512, L"needle", encoding).empty());
    db->Execute("UPDATE history_items SET text_content=CAST(text_content AS BLOB) WHERE id=4");
    for (int offset : {0, 2, 4}) {
        const auto page = history.ListPage(offset, 2, L"needle", {}, 512);
        auto expected = db->Prepare(L"SELECT id,substr(text_content,1,512)," +
            test::ReferenceSearchPreviewSql({L"text_content", L"image_rel_path", L"thumb_rel_path"}) +
            L" FROM history_items ORDER BY id DESC LIMIT 2 OFFSET ?2");
        expected.Bind(1, std::wstring(L"needle")); expected.Bind(2, offset);
        CHECK(page.totalCount == 5);
        size_t i = 0;
        while (expected.Step()) {
            REQUIRE(i < page.size());
            CHECK(page[i].id == expected.ColumnInt64(0));
            CHECK(page[i].textContent == expected.ColumnText(1));
            CHECK(page[i].searchPreview == expected.ColumnText(2));
            ++i;
        }
        CHECK(i == page.size());
    }
}

TEST_CASE("px1593 clipped metadata follows the snapshot while excerpts follow the query") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    const auto id = history.InsertText(L"FIRST" + std::wstring(1500, L'x') + L"SECOND" + std::wstring(70000,L'y'), L"", false, 10);
    const auto read = [&](const wchar_t* q, int length = 512) {
        auto page = history.ListPage(0, 1, q, {}, length);
        REQUIRE(page.totalCount == 1);
        REQUIRE(page.size() == 1);
        REQUIRE(page[0].id == id);
        return page[0];
    };
    CHECK(read(L"").searchPreview.empty());
    CHECK(read(L"first").searchPreview.find(L"FIRST") == 0);
    CHECK(read(L"second").searchPreview.find(L"SECOND") != std::wstring::npos);
    auto writer = db->Clone();
    writer->Execute("UPDATE history_items SET source_app='external',paste_count=7");
    CHECK(read(L"second").pasteCount == 7);
    CHECK(read(L"first").sourceApp == L"external");
    db->Execute("BEGIN");
    db->Execute("UPDATE history_items SET source_app='temporary',paste_count=9");
    CHECK(read(L"first").sourceApp == L"temporary");
    db->Execute("ROLLBACK");
    CHECK(read(L"second").pasteCount == 7);
    CHECK(read(L"second", 32).textContent.size() == 32);
    db->SetCancellationCheck([] { return true; });
    CHECK_THROWS(history.ListPage(0, 1, L"second", {}, 32));
    db->SetCancellationCheck({});
    CHECK(read(L"second", 32).sourceApp == L"external");
}

TEST_CASE("packed side frames share one checked decode for list text and deep search context") {
    auto db = Database::OpenInMemory();
    const auto body = std::wstring(511, L'x') + L"🍬" + std::wstring(132000, L'y') + L" NeEdLe 中文";
    auto insert = db->Prepare(L"INSERT INTO history_items(item_kind,text_content,image_rel_path,dedup_key,search_terms,"
        L"order_rank,created_at,updated_at) VALUES('text',?,'fallback/path.png','key','needle 中 文 中文 fallback',1,1,1)");
    insert.Bind(1, body);
    insert.Execute();
    REQUIRE(db->Prepare(L"SELECT 1 FROM history_bodies").Step());
    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    const auto check = [&](const std::wstring& query, int chars, size_t shared) {
        auto page = history.ListPage(0, 1, query, {}, chars);
        REQUIRE(page.size() == 1);
        CHECK(timing.sparse.sharedFrameRows == shared);
        auto reference = db->Prepare(L"SELECT substr(?2,1,?3), " + test::ReferenceSearchPreviewSql({L"?2", L"'fallback/path.png'"}));
        reference.Bind(1, query);
        reference.Bind(2, body);
        reference.Bind(3, chars);
        REQUIRE(reference.Step());
        CHECK(bool(page[0].textContent == reference.ColumnText(0)));
        CHECK(bool(page[0].searchPreview == reference.ColumnText(1)));
    };
    check(L"needle", 512, 1);
    check(L"中文", 512, 0); // Same projected prefix, different excerpt.
    CHECK(timing.sparse.cachedOther.rows == 1);
    check(L"中文", 511, 1);
    check(L"fallback", 4096, 1);
    check(L"needle", 4097, 0);
    for (const auto mutation : {"UPDATE history_bodies SET frame='invalid'", "UPDATE history_bodies SET frame=X'1234'",
                                "DELETE FROM history_bodies"}) {
        db->Execute("SAVEPOINT broken");
        db->Execute(mutation);
        CHECK_THROWS_AS(history.ListPage(0, 1, L"needle", {}, 512), std::runtime_error);
        db->Execute("ROLLBACK TO broken; RELEASE broken");
    }
    check(L"needle", 512, 1);
}

TEST_CASE("packed inline list projections share one checked frame and preserve SQLite fallbacks") {
    auto db = Database::OpenInMemory();
    const std::wstring padding(6000, L'界');
    std::wstring body = L"\ufeff" + std::wstring(510, L'x') + L"🍬" + padding + L" NeEdLe 中文" + padding;
    SUBCASE("leading BOM and supplementary character at the prefix boundary") {}
    SUBCASE("embedded NUL before the hit") { body.insert(18, 1, L'\0'); }
    SUBCASE("a path wins when the body has no literal") { body = L"unrelated " + padding; }
    auto insert = db->Prepare(L"INSERT INTO history_items(item_kind,text_content,image_rel_path,thumb_rel_path,"
        L"dedup_key,search_terms,order_rank,created_at,updated_at) "
        L"VALUES('text',?,'legacy/Needle.png','thumb.png','key','needle alias thumb 中 文 中文',1,1,1)");
    insert.Bind(1, body);
    insert.Execute();
    REQUIRE(db->Prepare(L"SELECT 1 FROM history_items WHERE typeof(text_z)='blob' AND length(text_z)>0").Step());
    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    auto reference = db->Prepare(L"SELECT substr(?2,1,?3), " +
        test::ReferenceSearchPreviewSql({L"?2", L"image_rel_path", L"thumb_rel_path"}) + L" FROM history_items");
    const auto check = [&](const std::wstring& query, int length, size_t shared) {
        const auto rows = history.ListPage(0, 1, query, {}, length);
        REQUIRE(rows.size() == 1);
        CHECK(timing.sparse.sharedInlineRows == shared);
        CHECK(timing.sparse.sharedFrameRows == 0);
        reference.Bind(1, query);
        reference.Bind(2, body);
        reference.Bind(3, length);
        REQUIRE(reference.Step());
        CHECK(bool(rows.front().textContent == reference.ColumnText(0)));
        CHECK(bool(rows.front().searchPreview == reference.ColumnText(1)));
        reference.Reset();
    };
    check(L"needle", 512, 1);
    check(L"needle", 512, body.find(L'\0') < 512 ? 1 : 0);
    check(L"中文", 1, 1);
    check(L"thumb", 511, 1);
    check(L"alias", 4096, 1);
    check(L"needle", 4097, 0);
    for (const auto sql : {"UPDATE history_items SET text_z=substr(text_z,1,length(text_z)-1)",
                           "UPDATE history_items SET text_z='invalid'", "UPDATE history_items SET text_z=X''"}) {
        db->Execute("SAVEPOINT broken");
        db->Execute(sql);
        CHECK_THROWS_AS(history.ListPage(0, 1, L"needle", {}, 512), std::runtime_error);
        db->Execute("ROLLBACK TO broken; RELEASE broken");
    }
    check(L"needle", 512, 1);
}

TEST_CASE("packed inline excerpts require a matching first hit and an unchanged snapshot") {
    auto db = Database::OpenInMemory();
    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    const std::wstring gap(4000, L'界');
    std::wstring body = L"ca catwalk " + gap + L"🍬 CatcHER " + gap;
    const auto id = history.InsertText(body, L"k", false, 10);
    auto expected = db->Prepare(L"SELECT " + test::ReferenceSearchPreviewSql({L"?2"}));
    const auto check = [&](const std::wstring& word, size_t reused, int length = 512) {
        const auto page = history.ListPage(0, 1, word, {}, length);
        REQUIRE(page.size() == 1);
        CHECK(page.front().id == id);
        CHECK(timing.sparse.reusedInlineExcerpts == reused);
        CHECK(timing.sparse.reusedFrameExcerpts == 0);
        expected.Bind(1, word);
        expected.Bind(2, body);
        REQUIRE(expected.Step());
        CHECK(bool(page.front().searchPreview == expected.ColumnText(0)));
        expected.Reset();
    };
    check(L"cat", 0);
    REQUIRE(timing.sparse.sharedInlineRows == 1);
    check(L"cat", 1);
    check(L"catwalk", 1);
    check(L"catch", 0); // Different first occurrence.
    check(L"ca", 0); // The shorter word occurs earlier.
    check(L"cat", 1);
    check(L"cat", 0, 511);
    db->Execute("UPDATE history_items SET image_rel_path='legacy/cat.png'");
    check(L"cat", 0);
    check(L"cat", 0);
    auto writer = db->Clone();
    auto update = writer->Prepare(L"UPDATE history_items SET image_rel_path=NULL, text_content=?");
    body = L"updated Cat " + gap;
    update.Bind(1, body);
    update.Execute();
    check(L"cat", 0);
    check(L"cat", 1);
    db->Execute("BEGIN");
    check(L"cat", 0);
    db->Execute("ROLLBACK");
    check(L"cat", 0);
}

TEST_CASE("[history-read-next] returning to an inline page reuses one moved first hit") {
    auto db = Database::OpenInMemory();
    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    const std::wstring gap(32000, L'界');
    const auto body = L"console " + gap + L" 🍬 CoNfigUration " + gap + L" confirm " + gap;
    const auto id = history.InsertText(body, L"", false, 20);
    history.InsertText(L"configuration confirm", L"", false, 10);
    REQUIRE(db->Prepare(L"SELECT 1 FROM history_items WHERE order_rank=20 AND "
                        L"typeof(text_z)='blob' AND length(text_z)>0").Step());
    auto reference = db->Prepare(L"SELECT substr(?2,1,512), " + test::ReferenceSearchPreviewSql({L"?2"}));
    const auto check = [&](const std::wstring& word, size_t reused) {
        const auto page = history.ListPage(0, 1, word, {}, 512);
        REQUIRE(page.totalCount == 2);
        REQUIRE(page.size() == 1);
        CHECK(page.front().id == id);
        CHECK(timing.sparse.reusedInlineExcerpts == reused);
        CHECK(timing.sparse.reusedFrameExcerpts == 0);
        reference.Bind(1, word);
        reference.Bind(2, body);
        REQUIRE(reference.Step());
        CHECK(bool(page.front().textContent == reference.ColumnText(0)));
        CHECK(bool(page.front().searchPreview == reference.ColumnText(1)));
        reference.Reset();
    };
    check(L"con", 0);
    REQUIRE(timing.sparse.sharedInlineRows == 1);
    check(L"config", 0);
    REQUIRE(history.ListPage(1, 1, L"config", {}, 512).size() == 1);
    check(L"config", 1);
    check(L"configuration", 1);
    check(L"con", 1);
    check(L"confirm", 0);
    check(L"confirm", 1);
    check(L"config", 0); // Only one alternate survives.
    check(L"con", 1);
    check(L"config", 1);

    db->Execute("UPDATE history_items SET source_app=hex(zeroblob(3650)) WHERE order_rank=20");
    check(L"con", 0);
    check(L"config", 0);
    check(L"config", 0); // The extra excerpt would exceed the 8192-unit row cap.
    check(L"con", 1);
    db->Execute("UPDATE history_items SET source_app=NULL,image_rel_path='legacy/config.png' WHERE order_rank=20");
    check(L"con", 0);
    check(L"config", 0);
    check(L"config", 0);
}

TEST_CASE("[history-read-next] inline alternates require a displayed body match in the current snapshot") {
    auto db = Database::OpenInMemory();
    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    const std::wstring gap(4096, L' ');
    auto body = L"console con-alias " + gap + L" CoNfig " + gap;
    const auto id = history.InsertText(body, L"", false, 1);
    const auto check = [&](const std::wstring& word, size_t hits) {
        const auto page = history.ListPage(0, 1, word, {}, 512);
        REQUIRE(page.size() == 1);
        CHECK(page.front().id == id);
        CHECK(timing.sparse.reusedInlineExcerpts == hits);
        auto expected = db->Prepare(L"SELECT " + test::ReferenceSearchPreviewSql({L"?2"}));
        expected.Bind(1, word);
        expected.Bind(2, body);
        REQUIRE(expected.Step());
        CHECK(bool(page.front().searchPreview == expected.ColumnText(0)));
    };
    check(L"con", 0);
    check(L"config", 0);
    check(L"conalias", 0); // Indexed alias, no contiguous literal in the text.
    check(L"conalias", 0);
    check(L"config", 1);

    auto writer = db->Clone();
    REQUIRE(writer != nullptr);
    const auto replace = [&] {
        auto row = writer->Prepare(L"UPDATE history_items SET text_content=? WHERE id=?");
        row.Bind(1, body);
        row.Bind(2, id);
        REQUIRE(row.ExecuteChanges() == 1);
    };
    body[body.find(L"CoNfig") - 1] = L'!'; // Only the context changes, not the length, terms or metadata.
    replace();
    check(L"config", 0);
    check(L"config", 1);
    body[1024] = L'\0'; // FTS still matches, but the excerpt cannot display this hit.
    replace();
    check(L"con", 0);
    check(L"config", 0);
    check(L"config", 0);
    check(L"con", 1);
}

TEST_CASE("packed inline excerpts survive adjacent prefetch within the ordinary cache limit") {
    auto db = Database::OpenInMemory();
    db->Execute("WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<100) "
        "INSERT INTO history_items(id,item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "SELECT x,'text','amber '||x||printf('%01200d',x),'k','amber',x,x,x FROM n");
    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    const auto first = history.ListPage(0, 50, L"amber", {}, 512);
    REQUIRE(first.size() == 50);
    REQUIRE(timing.sparse.sharedInlineRows == 50);
    REQUIRE(history.ListPage(50, 50, L"amber", {}, 512).size() == 50);
    REQUIRE(timing.sparse.sharedInlineRows == 50);
    const auto again = history.ListPage(0, 50, L"amber", {}, 512);
    REQUIRE(again.size() == first.size());
    CHECK(timing.sparse.reusedInlineExcerpts == 50);
    CHECK(timing.sparse.sharedInlineRows == 0);
    for (size_t i = 0; i < again.size(); ++i) {
        CHECK(again[i].id == first[i].id);
        CHECK(again[i].searchPreview == first[i].searchPreview);
    }
    // Of the 50 ordinary rows on the neighboring page, only 14 still fit.
    REQUIRE(history.ListPage(86, 14, L"amber", {}, 512).size() == 14);
    CHECK(timing.sparse.reusedInlineExcerpts == 14);
    REQUIRE(history.ListPage(85, 1, L"amber", {}, 512).size() == 1);
    CHECK(timing.sparse.sharedInlineRows == 1);
}

TEST_CASE("history priming merges bounded FTS hits with screened bodies and paths") {
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    db->Execute("PRAGMA encoding='UTF-16le'");
    EnsureSchema(*db);
    db->Execute("DELETE FROM history_body_dictionary");
    SUBCASE("one-bit document mask") {
        db->Execute("INSERT INTO history_body_dictionary VALUES(1,'D1:con')");
        const auto mask = ReadBodyScreenMask(*db, L"conn");
        REQUIRE_FALSE(mask.bytes.empty());
        REQUIRE_FALSE(mask.checkBlocks);
    }
    SUBCASE("block mask fallback") {
        db->Execute("INSERT INTO history_body_dictionary VALUES(1,'D1:cononn')");
        REQUIRE(ReadBodyScreenMask(*db, L"conn").checkBlocks);
    }
    db->Execute("INSERT INTO history_items(id,item_kind,text_content,search_terms,image_rel_path,thumb_rel_path,"
        "dedup_key,order_rank,created_at,updated_at) VALUES "
        "(1,'text','other','connection',NULL,NULL,'a',1,1,1),"
        "(2,'text','ConNect'||hex(zeroblob(70000)),'',NULL,NULL,'b',2,2,2),"
        "(3,'text','xConnector','',NULL,NULL,'c',3,3,3),"
        "(4,'text','con-onn'||hex(zeroblob(1024)),'',NULL,NULL,'d',4,4,4),"
        "(5,'image',NULL,'connection',NULL,NULL,'e',5,5,5),"
        "(6,'image',NULL,'',NULL,'conn.png','f',6,6,6),"
        "(7,'text','connection'||hex(zeroblob(1024)),'connector','connect',NULL,'g',7,7,7),"
        "(8,'text','other'||hex(zeroblob(1024)),'','connection.png',NULL,'h',8,8,8),"
        "(9,'text','conn','',NULL,NULL,'i',9,9,9);"
        "DELETE FROM history_body_screen WHERE doc=3");

    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    const auto prime = [&] { return history.ListPage(0, 0, L"CoNn", {}, 512, HistorySortMode::ListOrder, 50); };
    const auto hint = prime();
    CHECK(hint.empty());
    CHECK(hint.totalCount == 7);
    CHECK(timing.asciiBodyPrefilter);
    CHECK(timing.primedFrame);
    const auto checkIds = [&](const std::wstring& word, const std::vector<long long>& expected) {
        const auto page = history.ListPage(0, 50, word, {}, 512);
        CHECK(page.totalCount == static_cast<int>(expected.size()));
        REQUIRE(page.size() == expected.size());
        for (size_t i = 0; i < expected.size(); ++i) CHECK(page[i].id == expected[i]);
    };
    checkIds(L"conn", {9, 8, 7, 6, 3, 2, 1});
    CHECK(timing.countPath == HistoryPageTimings::CountPath::ExactCache);
    checkIds(L"connect", {8, 7, 3, 2, 1});
    CHECK(timing.countPath == HistoryPageTimings::CountPath::Narrow);

    // Neither a screened-in FTS hit nor a screened-out path hit needs decoding.
    db->Execute("UPDATE history_items SET text_z=X'01' WHERE id IN (7,8)");
    CHECK(prime().totalCount == 7);
    CHECK(timing.countPath == HistoryPageTimings::CountPath::Full);
    // The two trigrams in row 4 pass the screen, so the exact check must still run.
    db->Execute("UPDATE history_items SET text_z=X'01' WHERE id=4");
    CHECK_THROWS_AS(prime(), std::runtime_error);
}

TEST_CASE("history priming inspects only the requested first page and publishes no rows") {
    auto db = Database::OpenInMemory();
    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    const std::wstring gap(132000, L' ');
    const auto id = history.InsertText(L"Connection here" + gap + L"connector later", L"large", false, 1);
    history.InsertText(L"conn short", L"short", false, 2);
    const auto prime = [&](int rows) {
        const auto page = history.ListPage(0, 0, L"conn", {}, 512, HistorySortMode::ListOrder, rows);
        CHECK(page.totalCount == 2);
        CHECK(page.empty());
        return timing.primedFrame;
    };
    CHECK_FALSE(prime(0));
    CHECK_FALSE(prime(1)); // A larger row beyond the first page is not eligible.
    CHECK_FALSE(timing.reusedPrimeSelection);
    CHECK_FALSE(prime(1));
    CHECK(timing.reusedPrimeSelection); // The empty shortlist is also snapshot-bound.
    CHECK(prime(2));
    CHECK_FALSE(timing.reusedPrimeSelection);
    CHECK_FALSE(prime(2)); // Already projected in this snapshot.
    CHECK(timing.reusedPrimeSelection);
    const auto extended = history.ListPage(0, 2, L"connect", {}, 512);
    REQUIRE(extended.size() == 1);
    CHECK(extended[0].id == id);
    CHECK(extended[0].searchPreview.find(L"Connection here") == 0);
    CHECK(timing.countPath == HistoryPageTimings::CountPath::Narrow);
    CHECK(timing.sparse.reusedFrameExcerpts == 1);
    const auto different = history.ListPage(0, 2, L"connector", {}, 512);
    REQUIRE(different.size() == 1);
    CHECK(different[0].searchPreview.find(L"connector later") != std::wstring::npos);
    CHECK(timing.sparse.reusedFrameExcerpts == 0);
    history.ListPage(0, 0, L"", {}, 256); // Evict projections, not the hint.
    CHECK(prime(2));
    CHECK(timing.reusedPrimeSelection);
    const auto prefix = history.ListPage(0, 2, L"conn", {}, 512);
    REQUIRE(prefix.size() == 2);
    CHECK(prefix[1].id == id);
    CHECK_FALSE(prime(2)); // Recompute the position after the ID vector was reordered.
    CHECK_FALSE(timing.reusedPrimeSelection);
    history.ListPage(0, 0, L"", {}, 256);
    CHECK(prime(2));
    CHECK(timing.reusedPrimeSelection);
    db->Execute("BEGIN");
    CHECK_FALSE(prime(2));
    db->Execute("ROLLBACK");
    CHECK(prime(2));
    CHECK_FALSE(timing.reusedPrimeSelection);
    auto writer = db->Clone();
    auto update = writer->Prepare(L"UPDATE history_items SET text_content=? WHERE id=?");
    update.Bind(1, L"changed connection" + gap);
    update.Bind(2, id);
    update.Execute();
    const auto changed = history.ListPage(0, 2, L"connect", {}, 512);
    REQUIRE(changed.size() == 1);
    CHECK(changed[0].searchPreview.find(L"changed connection") == 0);
    CHECK(timing.sparse.reusedFrameExcerpts == 0);
    prime(2);
    CHECK_FALSE(timing.reusedPrimeSelection);
}

TEST_CASE("packed excerpt reuse requires the original first body hit in the same snapshot") {
    auto db = Database::OpenInMemory();
    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    const std::wstring pad(132000, L' ');
    std::wstring body = L"conifer" + pad + L"🍬 ConNection" + std::wstring(400, L' ') + L"connector 中文";
    history.InsertText(body, L"key", false, 1);
    db->Execute("UPDATE history_items SET image_rel_path='pathfallback.png'");
    const auto check = [&](const std::wstring& query, size_t reused, int chars = 512) {
        const auto page = history.ListPage(0, 1, query, {}, chars);
        REQUIRE(page.size() == 1);
        CHECK(timing.sparse.reusedFrameExcerpts == reused);
        auto reference = db->Prepare(L"SELECT " + test::ReferenceSearchPreviewSql({L"?2", L"'pathfallback.png'"}));
        reference.Bind(1, query);
        reference.Bind(2, body);
        REQUIRE(reference.Step());
        CHECK(bool(page[0].searchPreview == reference.ColumnText(0)));
    };
    check(L"conn", 0);
    REQUIRE(timing.sparse.sharedFrameRows == 1);
    check(L"conn", 1);
    check(L"connect", 1);
    check(L"connection", 1);
    check(L"connector", 0); // Later occurrence, not the same hit.
    check(L"con", 0);       // A shorter query has an earlier occurrence.
    check(L"中文", 0);
    check(L"pathfallback", 0, 128);
    check(L"pathfallback", 0, 128);
    check(L"conn", 0);
    check(L"conn", 1);
    db->Execute("BEGIN");
    check(L"conn", 0);
    db->Execute("ROLLBACK");
    check(L"conn", 0);
    check(L"conn", 1);
    auto writer = db->Clone();
    body = L"updated connection" + pad;
    auto change = writer->Prepare(L"UPDATE history_items SET text_content=?");
    change.Bind(1, body);
    change.Execute();
    check(L"connect", 0);
    check(L"connection", 1);
}

TEST_CASE("packed excerpt reuse keeps the first prefix and one divergent extension within the row budget") {
    auto db = Database::OpenInMemory();
    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    const std::wstring gap(132000, L' ');
    std::wstring body = L"concert" + gap + L"connive" + std::wstring(300, L' ') +
        L"🍬 CoNnEction" + std::wstring(300, L' ') + L"connector";
    history.InsertText(body, L"key", false, 1);
    db->Execute("UPDATE history_items SET search_terms='concert connive connection connector conalias'");
    const auto check = [&](const std::wstring& query, size_t reused, int length = 512) {
        const auto page = history.ListPage(0, 1, query, {}, length);
        REQUIRE(page.size() == 1);
        CHECK(timing.sparse.reusedFrameExcerpts == reused);
        auto sql = db->Prepare(L"SELECT substr(?2,1,?3), " +
            test::ReferenceSearchPreviewSql({L"?2", L"image_rel_path", L"thumb_rel_path"}) + L" FROM history_items");
        sql.Bind(1, query);
        sql.Bind(2, body);
        sql.Bind(3, length);
        REQUIRE(sql.Step());
        CHECK(bool(page[0].textContent == sql.ColumnText(0)));
        CHECK(bool(page[0].searchPreview == sql.ColumnText(1)));
    };
    check(L"con", 0);
    check(L"connect", 0);
    CHECK(timing.sparse.sharedFrameRows == 1);
    check(L"con", 1);
    check(L"connection", 1);
    CHECK(timing.sparse.sharedFrameRows == 0);
    check(L"conalias", 0); // An FTS alias without a rendered hit cannot replace the proof.
    check(L"connect", 1);
    check(L"conn", 0); // Earlier than the cached extension.
    check(L"connive", 1);
    check(L"connector", 0);
    check(L"connector", 1);
    check(L"connect", 0); // Only one alternate, and the shorter word has a different first hit.
    check(L"con", 1);
    check(L"connect", 1);
    check(L"connect", 0, 511);

    db->Execute("UPDATE history_items SET image_rel_path='conpath',thumb_rel_path='conthumb'");
    check(L"con", 0);
    check(L"conpath", 0); check(L"conpath", 0);
    check(L"conthumb", 0); check(L"conthumb", 0);
    db->Execute("UPDATE history_items SET image_rel_path=NULL,thumb_rel_path=NULL,source_app=hex(zeroblob(3650))");
    check(L"con", 0);
    check(L"connect", 0); check(L"connect", 0); // Only the prefix fits the 8,192-unit cap.
    check(L"con", 1);
    db->Execute("UPDATE history_items SET source_app=NULL");
    check(L"con", 0);
    check(L"connect", 0); check(L"connect", 1);
    auto writer = db->Clone();
    auto update = writer->Prepare(L"UPDATE history_items SET text_content=?");
    body = L"changed connection" + gap;
    update.Bind(1, body);
    update.Execute();
    check(L"connect", 0);
}

TEST_CASE("medium history projections reuse only the first proved alternate continuation") {
    auto db = Database::OpenInMemory();
    db->Execute("WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<512) "
        "INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'text','short cat','key','cat',x,x,x FROM n");
    std::wstring body = L"Cater cat- CATeR " + std::wstring(12000, L'界') + L"🍬 CaTcher" +
        std::wstring(300, L' ') + L"catwalk" + std::wstring(1024 * 1024, L'.');
    bool reusable = false, overBudget = false;
    SUBCASE("first alternate reaches a longer word") { reusable = true; }
    SUBCASE("the same continuation has an earlier different hit") { body.insert(500, L"catcall"); }
    SUBCASE("the alternate exceeds the existing row budget") { overBudget = true; }
    auto insert = db->Prepare(L"INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,"
        L"order_rank,created_at,updated_at) VALUES('text',?,'key','cater catcher catwalk',1000,1,1)");
    insert.Bind(1, body);
    insert.Execute();
    if (overBudget)
        db->Execute("UPDATE history_items SET source_app=hex(zeroblob(3650)) WHERE order_rank=1000");
    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    const auto check = [&](const std::wstring& word, int total, bool hit) {
        const auto page = history.ListPage(0, 1, word, {}, 512);
        REQUIRE(page.size() == 1);
        CHECK(page.totalCount == total);
        CHECK(timing.sparse.reusedFrameExcerpts == static_cast<size_t>(hit));
        CHECK(timing.sparse.sharedFrameRows == static_cast<size_t>(!hit));
        auto sql = db->Prepare(L"SELECT " + test::ReferenceSearchPreviewSql({L"?2"}));
        sql.Bind(1, word);
        sql.Bind(2, body);
        REQUIRE(sql.Step());
        CHECK(bool(page[0].searchPreview == sql.ColumnText(0)));
    };
    check(L"cat", 513, false);
    REQUIRE(timing.sparse.filteredOrder);
    check(L"catch", 1, reusable);
    check(L"cater", 1, true);
    check(L"catwalk", 1, false);
    check(L"cat", 513, true);
}

TEST_CASE("history projections preserve every field and stable order across search paths and writes") {
    PreviewRepositoryFixture fixture;
    auto& db = *fixture.database;
    HistoryPageTimings timing;
    HistoryRepository history(db, &timing);
    const std::vector<std::wstring> bodies{
        L"broadtoken " + std::wstring(500, L'界') + L"😀" + std::wstring(132000, L'x') + L" Needle 末尾",
        L"Broadtoken Needle 😀 第二 " + std::wstring(70000, L'y'),
        L"broadtoken 😀 第三 " + std::wstring(1500, L'z') + L" NEEDLE 尾 " + std::wstring(70000, L'q'),
        L"broadtoken needle 短文本"};
    auto insert = db.Prepare(L"INSERT INTO history_items(id,item_kind,text_content,image_rel_path,thumb_rel_path,"
        L"legacy_content_type,source_app,dedup_key,search_terms,is_pinned,paste_count,order_rank,created_at,updated_at,"
        L"imported_legacy_id,imported_legacy_uuid) VALUES(?1,'text',?2,"
        L"'images/Broadtoken-Needle-' || ?1,'thumb/' || ?1,'legacy/' || ?1,'source/' || ?1,"
        L"CASE WHEN ?1=101 THEN ?2 ELSE 'key-' || ?1 END,'broadtoken needle',"
        L"CASE WHEN ?1=101 THEN 0 ELSE 1 END,10+?1,"
        L"CASE WHEN ?1=101 THEN 900 WHEN ?1=104 THEN 41 ELSE 42 END,1700000000000+?1,"
        L"CASE WHEN ?1=101 THEN 9999 WHEN ?1=102 THEN 299 WHEN ?1=103 THEN 300 ELSE 999 END,"
        L"CASE WHEN ?1=101 THEN NULL WHEN ?1=102 THEN 0 ELSE 70000+?1 END,'uuid-' || ?1)");
    for (int index = 0; index < static_cast<int>(bodies.size()); ++index) {
        insert.Bind(1, 101 + index);
        insert.Bind(2, bodies[index]);
        insert.Execute();
        insert.Reset();
    }
    db.Execute("INSERT INTO history_items(id,item_kind,image_rel_path,thumb_rel_path,legacy_content_type,source_app,"
        "dedup_key,search_terms,is_pinned,paste_count,order_rank,created_at,updated_at,imported_legacy_id,imported_legacy_uuid) "
        "VALUES(105,'image','images/Broadtoken-Needle.png','thumb/image.png','legacy/image','image-source',"
        "'image-key','',1,17,42,1700000000105,300,77105,'uuid-image')");
    // Exactly 513 broad matches cross the existing sparse-page boundary, with only three large bodies.
    db.Execute("WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<508) "
        "INSERT INTO history_items(id,item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "SELECT 1000+x,'text','broadtoken filler ' || x,'filler-' || x,'broadtoken',-x,1,1 FROM n");
    REQUIRE(db.Prepare(L"SELECT 1 FROM history_bodies WHERE doc=101").Step());
    REQUIRE(db.Prepare(L"SELECT 1 FROM history_items WHERE id=103 AND length(text_z)>0").Step());

    const auto checkPage = [&](const std::wstring& query, int offset, int limit, int length,
                               int total, const std::vector<long long>& ids) {
        INFO("offset=" << offset << " projection=" << length << " total=" << total);
        const auto text = length > 0
            ? L"substr(COALESCE(original,''),1," + std::to_wstring(length) + L")"
            : std::wstring(L"COALESCE(original,'')");
        const auto snippet = query.empty() ? std::wstring(L"''")
            : test::ReferenceSearchPreviewSql({L"original", L"image_rel_path", L"thumb_rel_path"});
        auto sql = L"SELECT id, item_kind, " + text +
            L", COALESCE(image_rel_path,''), COALESCE(thumb_rel_path,''), COALESCE(legacy_content_type,''), "
            L"COALESCE(source_app,''), " + std::wstring(length > 0 ? L"''" : L"COALESCE(dedup_key,'')") +
            L", is_pinned, paste_count, order_rank, created_at, updated_at, imported_legacy_id, "
            L"COALESCE(imported_legacy_uuid,''), " + snippet + L", count(*) OVER () FROM ("
            L"SELECT h.*, CASE WHEN h.text_z IS NULL THEN h.text_content WHEN length(h.text_z)>0 THEN wc_unpack(h.text_z) "
            L"ELSE wc_unpack((SELECT frame FROM history_bodies WHERE doc=h.id)) END AS original FROM history_items h) ";
        if (!query.empty()) {
            sql += L"WHERE (item_kind='text' AND (original LIKE ?2 OR id IN "
                L"(SELECT rowid FROM history_fts WHERE history_fts MATCH ?3))) "
                L"OR image_rel_path LIKE ?2 OR thumb_rel_path LIKE ?2 ";
        }
        sql += L"ORDER BY is_pinned DESC, order_rank DESC, updated_at DESC, id DESC LIMIT ?4 OFFSET ?5";
        auto reference = db.Prepare(sql);
        if (!query.empty()) {
            reference.Bind(1, query);
            reference.Bind(2, L"%" + query + L"%");
            reference.Bind(3, query + L"*");
        }
        reference.Bind(4, limit);
        reference.Bind(5, offset);
        const auto page = history.ListPage(offset, limit, query, std::nullopt, length);
        CHECK(page.totalCount == total);
        REQUIRE(page.size() == ids.size());
        for (size_t index = 0; index < page.size(); ++index) {
            INFO("row=" << index);
            REQUIRE(reference.Step());
            CHECK(reference.ColumnInt(16) == total);
            CHECK(page[index].id == ids[index]);
            CHECK(test::HistoryProjectionMatches(reference, page[index]));
        }
        CHECK_FALSE(reference.Step());
        return page;
    };

    const auto first = checkPage(L"needle", 0, 3, 512, 5, {105, 103, 102});
    REQUIRE(first.listIdentity);
    CHECK_FALSE(timing.sparse.reusedOrder);
    checkPage(L"needle", 1, 2, 512, 5, {103, 102});
    CHECK(timing.sparse.reusedOrder);
    checkPage(L"needle", 4, 1, 512, 5, {101}); // A gap cannot establish the order of the missing rows.
    CHECK_FALSE(timing.sparse.reusedOrder);
    const auto next = checkPage(L"needle", 3, 3, 512, 5, {104, 101});
    CHECK_FALSE(next.listIdentity);
    CHECK_FALSE(timing.sparse.reusedOrder);
    CHECK(first[0].kind == ItemKind::Image);
    CHECK(first[1].importedLegacyId == 70103);
    CHECK_FALSE(first[2].importedLegacyId.has_value()); // stored zero
    CHECK_FALSE(next[1].importedLegacyId.has_value());  // stored NULL
    CHECK(next[1].dedupKey.empty());
    CHECK(next[1].textContent == bodies[0].substr(0, 513)); // 512 SQLite scalars include the emoji pair
    const auto warm = checkPage(L"needle", 0, 5, 512, 5, {105, 103, 102, 104, 101});
    CHECK(warm.listIdentity == first.listIdentity);
    CHECK(timing.sparse.reusedOrder);
    const auto timeline = history.ListPage(0, 1, L"needle", {}, 512, HistorySortMode::LastActivity);
    REQUIRE(timeline.size() == 1);
    CHECK(timeline.front().id == 101);
    CHECK_FALSE(timeline.listIdentity);
    CHECK_FALSE(timing.sparse.reusedOrder);
    db.SetCancellationCheck([&] { return timing.sparse.reusedOrder; });
    CHECK_THROWS_AS(history.ListPage(0, 3, L"needle", {}, 512), std::runtime_error);
    db.SetCancellationCheck({});
    checkPage(L"needle", 1, 4, 512, 5, {103, 102, 104, 101});
    CHECK(timing.sparse.reusedOrder);
    checkPage(L"broadtoken", 0, 5, 512, 513, {105, 103, 102, 104, 101});
    CHECK(timing.sparse.matchedIdScan);
    checkPage(L"broadtoken", 2, 3, 512, 513, {102, 104, 101});
    CHECK(timing.sparse.reusedOrder);
    CHECK_FALSE(timing.sparse.matchedIdScan);
    checkPage(L"broadtoken", 510, 50, 512, 513, {1506, 1507, 1508});
    CHECK(timing.sparse.matchedIdScan);
    db.SetCancellationCheck([&] { return timing.sparse.matchedIdScan; });
    CHECK_THROWS_WITH(history.ListPage(255, 3, L"broadtoken", {}, 512), "History page read cancelled");
    db.SetCancellationCheck({});
    checkPage(L"broadtoken", 255, 3, 512, 513, {1251, 1252, 1253});
    CHECK(timing.sparse.matchedIdScan);
    db.Execute("BEGIN");
    checkPage(L"broadtoken", 510, 50, 512, 513, {1506, 1507, 1508});
    CHECK_FALSE(timing.sparse.matchedIdScan);
    db.Execute("ROLLBACK");
    checkPage(L"", 0, 5, 512, 513, {105, 103, 102, 104, 101});
    checkPage(L"", 1, 2, 512, 513, {103, 102});
    checkPage(L"", 3, 3, 512, 513, {104, 101, 1001});
    checkPage(L"", 511, 50, 512, 513, {1507, 1508});
    checkPage(L"", 513, 50, 512, 513, {});
    // A skipped side frame must not be evaluated. A requested broken frame must still fail.
    db.Execute("SAVEPOINT skipped; UPDATE history_bodies SET frame=X'1234' WHERE doc=101");
    const auto after = history.ListPage(5, 1, L"", {}, 512);
    REQUIRE(after.size() == 1);
    CHECK(after.front().id == 1001);
    CHECK_THROWS_AS(history.ListPage(4, 1, L"", {}, 512), std::runtime_error);
    db.Execute("ROLLBACK TO skipped; RELEASE skipped");
    const auto revisit = checkPage(L"needle", 0, 5, 512, 5, {105, 103, 102, 104, 101});
    REQUIRE(revisit.listIdentity);
    CHECK(revisit.listIdentity != first.listIdentity);

    auto writer = db.Clone();
    REQUIRE(writer);
    writer->Execute("UPDATE history_items SET text_content='writer Broadtoken Needle ' || wc_unpack(text_z), "
        "image_rel_path='writer/Broadtoken-Needle.png', thumb_rel_path='writer/thumb.png', "
        "legacy_content_type='writer-legacy', source_app='writer-source', dedup_key='writer-key', "
        "is_pinned=0, paste_count=77, order_rank=9999, created_at=1700000099999, updated_at=7777, "
        "imported_legacy_id=NULL, imported_legacy_uuid='writer-uuid' WHERE id=103");
    const auto changed = checkPage(L"needle", 0, 5, 512, 5, {105, 102, 104, 103, 101});
    REQUIRE(changed.listIdentity);
    CHECK(changed.listIdentity != revisit.listIdentity);
    CHECK_FALSE(timing.sparse.reusedOrder);
    CHECK(changed[3].sourceApp == L"writer-source");
    CHECK(changed[3].pasteCount == 77);
    CHECK_FALSE(changed[3].importedLegacyId.has_value());
    CHECK(changed[3].textContent.find(L"writer Broadtoken Needle ") == 0);
    checkPage(L"broadtoken", 0, 5, 512, 513, {105, 102, 104, 103, 101});
    checkPage(L"needle", 0, 5, 512, 5, {105, 102, 104, 103, 101});

    const auto full = checkPage(L"needle", 0, 5, 0, 5, {105, 102, 104, 103, 101});
    CHECK(full[4].textContent == bodies[0]);
    CHECK(full[4].dedupKey == bodies[0]);
    CHECK(full[3].dedupKey == L"writer-key");
    checkPage(L"needle", 0, 5, -1, 5, {105, 102, 104, 103, 101});

    // Cross the complete candidate limit. All added rows tie on the three
    // leading keys, including an FTS-only alias, a path and a packed body hit.
    db.Execute("WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<1536) "
        "INSERT INTO history_items(id,item_kind,text_content,dedup_key,search_terms,image_rel_path,order_rank,created_at,updated_at) "
        "SELECT 5000+x,CASE WHEN x=2 THEN 'image' ELSE 'text' END,"
        "CASE WHEN x=1 THEN hex(zeroblob(70000))||'BroadToken' WHEN x>2 THEN 'alias' END,'added',"
        "CASE WHEN x>2 THEN 'broadtoken' ELSE '' END,CASE WHEN x=2 THEN 'images/broadtoken.png' END,-2000,1,1 FROM n");
    checkPage(L"broadtoken", 1, 3, 512, 2049, {102, 104, 103});
    checkPage(L"broadtoken", 512, 4, 512, 2049, {1508, 6536, 6535, 6534});
    checkPage(L"broadtoken", 2046, 50, 512, 2049, {5003, 5002, 5001});
    CHECK_FALSE(timing.sparse.matchedIdScan);
    CHECK(timing.sparse.filteredOrder);
    CHECK(timing.sparse.sharedFrameRows == 1);
    checkPage(L"broadtoken", 2048, 1, 512, 2049, {5001});
    CHECK(timing.sparse.reusedFrameExcerpts == 1);
    checkPage(L"broadtoken", 2047, 50, 4097, 2049, {5002, 5001});
    CHECK_FALSE(timing.sparse.measured); // The shared projection is limited to 4096 characters.
    writer->Execute("DELETE FROM history_items WHERE id=5003");
    checkPage(L"broadtoken", 2046, 50, 512, 2048, {5002, 5001});
    CHECK(timing.sparse.matchedIdScan);
}

TEST_CASE("large projected rows survive ordinary prefetch within a bounded protected share") {
    // These cache and index tests require physically large raw text_content, not a packed frame.
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    test::CreateLegacyV5Fixture(*db);
    db->Execute("WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<17) "
        "INSERT INTO history_items(id,item_kind,text_content,dedup_key,search_terms,is_pinned,order_rank,created_at,updated_at) "
        "SELECT x,'text','marble orbit '||printf('%070000d',x),'k','marble orbit',1,x,x,x FROM n");
    db->Execute("WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<80) "
        "INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'text','filler '||printf('%0600d',x),'k','filler',x,x,x FROM n");
    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    SUBCASE("first classified on a miss") {}
    SUBCASE("first classified after an unfiltered page") {
        REQUIRE(history.ListPage(0, 17, L"", {}, 512).size() == 17);
    }
    REQUIRE(history.ListPage(0, 17, L"marble", {}, 512).size() == 17);
    REQUIRE(timing.sparse.fullLarge.rows + timing.sparse.cachedLarge.rows == 17);
    REQUIRE(history.ListPage(0, 80, L"filler", {}, 512).size() == 80);
    // At saturation the last 48 ordinary rows fit alongside the 16 protected rows.
    REQUIRE(history.ListPage(32, 1, L"filler", {}, 512).size() == 1);
    CHECK(timing.sparse.cachedOther.rows == 1);
    REQUIRE(history.ListPage(31, 1, L"filler", {}, 512).size() == 1);
    CHECK(timing.sparse.fullOther.rows == 1);
    const auto touched = history.ListPage(1, 1, L"orbit", {}, 512);
    REQUIRE(touched.size() == 1);
    CHECK(touched.front().id == 16);
    CHECK(timing.sparse.cachedLarge.rows == 1); // Refresh the oldest protected row.

    // ID 1 was admitted last; the oldest of 17 must eventually yield to the 16-row share.
    const auto kept = history.ListPage(16, 1, L"orbit", {}, 512);
    REQUIRE(kept.size() == 1);
    CHECK(kept.front().id == 1);
    CHECK(kept.front().searchPreview.find(L"orbit") != std::wstring::npos);
    CHECK(timing.sparse.cachedLarge.rows == 1);
    const auto evicted = history.ListPage(0, 1, L"orbit", {}, 512);
    REQUIRE(evicted.size() == 1);
    CHECK(evicted.front().id == 17);
    CHECK(timing.sparse.fullLarge.rows == 1);
    REQUIRE(history.ListPage(0, 80, L"filler", {}, 512).size() == 80);
    REQUIRE(history.ListPage(1, 1, L"orbit", {}, 512).size() == 1);
    CHECK(timing.sparse.cachedLarge.rows == 1); // The refreshed ID 16 outlived the promotion of ID 17.

    auto writer = db->Clone();
    writer->Execute("UPDATE history_items SET source_app='changed',paste_count=9 WHERE id=1");
    const auto fresh = history.ListPage(16, 1, L"orbit", {}, 512);
    REQUIRE(fresh.size() == 1);
    CHECK(fresh.front().sourceApp == L"changed");
    CHECK(fresh.front().pasteCount == 9);
    CHECK(timing.sparse.fullLarge.rows == 1);
}

TEST_CASE("packed excerpt reuse bounds multi-read protection across forward and return pages") {
    auto db = Database::OpenInMemory();
    std::wstring body(220000, L'x');
    unsigned state = 123;
    for (auto& c : body) {
        state = state * 1664525u + 1013904223u;
        c = static_cast<wchar_t>(0x400 + (state >> 20));
    }
    body.insert(0, L"seedling ");
    auto insert = db->Prepare(L"INSERT INTO history_items(id,item_kind,text_content,dedup_key,search_terms,"
        L"order_rank,created_at,updated_at) VALUES(1,'text',?,'key','seedling',1,1,1)");
    insert.Bind(1, body);
    insert.Execute();
    {
        auto frame = db->OpenHistoryFrame(1);
        REQUIRE(frame);
        REQUIRE_FALSE(frame->Next().empty());
        REQUIRE_FALSE(frame->Next().empty());
    }
    // Populate three sets of 16 single-read frames and enough ordinary rows to
    // evict any demoted projection from the unprotected part of the cache.
    db->Execute("WITH RECURSIVE n(x) AS (VALUES(2) UNION ALL SELECT x+1 FROM n WHERE x<49) "
        "INSERT INTO history_items(id,item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "SELECT x,'text','small '||printf('%0132000d',x),'key','small',x,x,x FROM n");
    db->Execute("WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<70) "
        "INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'text','filler '||printf('%0600d',x),'key','filler',x,x,x FROM n");
    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    const auto pressure = [&](int offset) {
        REQUIRE(history.ListPage(offset, 16, L"small", {}, 512).size() == 16);
        REQUIRE(timing.sparse.sharedFrameRows == 16);
        REQUIRE(history.ListPage(0, 70, L"filler", {}, 512).size() == 70);
    };
    const auto seed = [&](bool reused) {
        const auto page = history.ListPage(0, 1, L"seed", {}, 512);
        REQUIRE(page.size() == 1);
        CHECK(page.front().textContent == body.substr(0, 512));
        CHECK(page.front().searchPreview.find(L"seedling ") == 0);
        CHECK(timing.sparse.reusedFrameExcerpts == static_cast<size_t>(reused));
        CHECK(timing.sparse.sharedFrameRows == static_cast<size_t>(!reused));
    };
    SUBCASE("a hit renews the allowance") {
        seed(false);
        pressure(0);
        pressure(16);
        seed(true);
        pressure(32);
        seed(true);
    }
    SUBCASE("an untouched primed frame still ages out") {
        REQUIRE(history.ListPage(0, 0, L"seed", {}, 512, HistorySortMode::ListOrder, 1).empty());
        REQUIRE(timing.primedFrame);
        pressure(0);
        pressure(16);
        pressure(32);
        seed(false);
    }
    SUBCASE("a full set of multi-read frames still evicts the oldest") {
        auto enlarge = db->Prepare(L"UPDATE history_items SET text_content=?, search_terms='seedling' WHERE id BETWEEN 2 AND 17");
        enlarge.Bind(1, body);
        enlarge.Execute();
        REQUIRE(history.ListPage(0, 17, L"seed", {}, 512).size() == 17);
        REQUIRE(timing.sparse.sharedFrameRows == 17);
        REQUIRE(history.ListPage(0, 70, L"filler", {}, 512).size() == 70);
        const auto last = history.ListPage(16, 1, L"seed", {}, 512);
        REQUIRE(last.size() == 1);
        CHECK(last.front().id == 1);
        CHECK(timing.sparse.reusedFrameExcerpts == 1);
        const auto first = history.ListPage(0, 1, L"seed", {}, 512);
        REQUIRE(first.size() == 1);
        CHECK(first.front().id == 17);
        CHECK(timing.sparse.sharedFrameRows == 1);
    }
}

TEST_CASE("cold sparse history projections verify created values without changing ordered metadata") {
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    db->Execute("PRAGMA encoding='UTF-8'");
    test::CreateLegacyV5Fixture(*db);
    db->Execute(
        "WITH cases(id,pinned,rank_value,created,updated) AS (VALUES "
        "(101,1,800,1700000000123,1700000000123)," // updated key
        "(102,1,1700000000456,1700000000456,42)," // rank key
        "(103,1,700,1700000000,1700000000000),"
        "(104,1,700,1700000000000,1700000000000),"
        "(105,1,600,1700000000.125,1700000000125),"
        "(106,1,600,1700000000789,4500),"
        "(107,1,400,1700000000881,1700000000123),"
        "(108,0,300,1000000000,1000000000000),"
        "(109,0,300,1000000000000,1000000000000),"
        "(110,0,200,9999999999,9999999999000),"
        "(111,0,200,9999999999000,9999999999000),"
        "(112,0,100,999999999000,999999999000),"
        "(113,0,20000000000000,10000000000000,10000000000000),"
        "(114,0,50,1700000000999,1700000000999)) "
        "INSERT INTO history_items(id,item_kind,text_content,image_rel_path,thumb_rel_path,"
        "legacy_content_type,source_app,dedup_key,search_terms,is_pinned,paste_count,order_rank,"
        "created_at,updated_at,imported_legacy_id,imported_legacy_uuid) "
        "SELECT id,'text',CASE WHEN id=101 THEN printf('%070000d',id) || ' coldneedle' "
        "WHEN id=114 THEN 'coldneedle ' || printf('%065525d',id) "
        "ELSE 'coldneedle ' || printf('%070000d',id) END,"
        "'images/' || id,'thumb/' || id,'legacy/' || id,'source/' || id,'key/' || id,"
        "'coldneedle',pinned,id-90,rank_value,created,updated,80000+id,'uuid/' || id FROM cases");

    struct ExpectedRow { const char* scenario; long long id, created; bool verified; };
    const std::vector<ExpectedRow> expected{
        {"rank key", 102, 1700000000456LL, true},
        {"updated key, deep match", 101, 1700000000123LL, true},
        {"ambiguous milliseconds", 104, 1700000000000LL, false},
        {"ambiguous seconds", 103, 1700000000LL, false},
        {"fractional seconds", 105, 1700000000LL, false},
        {"no matching candidate", 106, 1700000000789LL, false},
        {"candidate belongs to another ID", 107, 1700000000881LL, false},
        {"above ambiguous range", 113, 10000000000000LL, true},
        {"lower boundary milliseconds", 109, 1000000000000LL, false},
        {"lower boundary seconds", 108, 1000000000LL, false},
        {"upper boundary milliseconds", 111, 9999999999000LL, false},
        {"upper boundary seconds", 110, 9999999999LL, false},
        {"below ambiguous range", 112, 999999999000LL, true},
        {"exactly 64 KiB", 114, 1700000000999LL, false},
    };

    {
        auto plan = db->Prepare(L"EXPLAIN QUERY PLAN SELECT id,is_pinned,order_rank,updated_at FROM history_items "
            L"WHERE +id IN (101,102,103,104,105,106,107,108,109,110,111,112,113,114) "
            L"ORDER BY is_pinned DESC,order_rank DESC,updated_at DESC,id DESC LIMIT 1");
        bool orderedScan = false;
        while (plan.Step()) {
            const auto detail = plan.ColumnText(3);
            orderedScan |= detail.find(L"SCAN") != detail.npos && detail.find(L"idx_history_items_order") != detail.npos;
        }
        CHECK(orderedScan);
    }
    {
        auto size = db->Prepare(L"SELECT length(CAST(text_content AS BLOB)) FROM history_items WHERE id=114");
        REQUIRE(size.Step());
        CHECK(size.ColumnInt(0) == 64 * 1024);
    }
    {
        auto fractional = db->Prepare(L"SELECT typeof(created_at), "
            L"(CASE WHEN created_at BETWEEN 1000000000 AND 9999999999 THEN created_at*1000 ELSE created_at END) = updated_at, "
            L"CAST((CASE WHEN created_at BETWEEN 1000000000 AND 9999999999 THEN created_at*1000 ELSE created_at END) AS INTEGER) "
            L"FROM history_items WHERE id=105");
        REQUIRE(fractional.Step());
        CHECK(fractional.ColumnText(0) == L"real");
        CHECK(fractional.ColumnInt(1) == 1);
        CHECK(fractional.ColumnInt64(2) == 1700000000125LL);
    }
    {
        auto collisions = db->Prepare(L"SELECT count(*) FROM history_items a JOIN history_items b ON b.id=a.id+1 "
            L"WHERE a.id IN (103,108,110) AND typeof(a.created_at)='integer' AND typeof(b.created_at)='integer' "
            L"AND a.created_at<>b.created_at AND "
            L"(CASE WHEN a.created_at BETWEEN 1000000000 AND 9999999999 THEN a.created_at*1000 ELSE a.created_at END)="
            L"(CASE WHEN b.created_at BETWEEN 1000000000 AND 9999999999 THEN b.created_at*1000 ELSE b.created_at END) "
            L"AND a.updated_at=b.updated_at");
        REQUIRE(collisions.Step());
        CHECK(collisions.ColumnInt(0) == 3);
        auto otherId = db->Prepare(L"SELECT h.updated_at=o.created_at AND h.created_at<>o.created_at "
            L"FROM history_items h JOIN history_items o ON o.id=101 WHERE h.id=107");
        REQUIRE(otherId.Step());
        CHECK(otherId.ColumnInt(0) == 1);
    }

    const auto checkRow = [&](int offset, const ExpectedRow& row, bool indexPresent) {
        INFO("scenario=" << row.scenario << " offset=" << offset << " index=" << indexPresent);
        HistoryPageTimings timing;
        HistoryRepository history(*db, &timing); // Each target is an uncached page.
        const auto page = history.ListPage(offset, 1, L"coldneedle", std::nullopt, 512, HistorySortMode::ListOrder);
        CHECK(page.totalCount == static_cast<int>(expected.size()));
        REQUIRE(page.size() == 1);
        CHECK(timing.sparse.measured);
        CHECK_FALSE(timing.sparse.filteredOrder);
        CHECK(timing.sparse.pageRows == 1);
        CHECK(timing.sparse.fullLarge.rows == static_cast<size_t>(row.id != 114));
        CHECK(timing.sparse.fullOther.rows == static_cast<size_t>(row.id == 114));
        CHECK(timing.sparse.cachedLarge.rows == 0);
        CHECK(timing.sparse.verifiedCreatedRows == static_cast<size_t>(indexPresent && row.verified));
        CHECK(page.front().id == row.id);
        CHECK(page.front().createdAt == row.created);
        CHECK(page.front().pasteCount == row.id - 90);
        CHECK(page.front().legacyContentType == L"legacy/" + std::to_wstring(row.id));
        CHECK(page.front().sourceApp == L"source/" + std::to_wstring(row.id));
        REQUIRE(page.front().importedLegacyId.has_value());
        CHECK(*page.front().importedLegacyId == 80000 + row.id);
        CHECK(page.front().importedLegacyUuid == L"uuid/" + std::to_wstring(row.id));

        auto reference = db->Prepare(L"SELECT id,item_kind,substr(COALESCE(text_content,''),1,512), "
            L"COALESCE(image_rel_path,''),COALESCE(thumb_rel_path,''),COALESCE(legacy_content_type,''), "
            L"COALESCE(source_app,''),'',is_pinned,paste_count,order_rank,created_at,updated_at, "
            L"imported_legacy_id,COALESCE(imported_legacy_uuid,''), " +
            test::ReferenceSearchPreviewSql({L"text_content", L"image_rel_path", L"thumb_rel_path"}) +
            L" FROM history_items WHERE item_kind='text' AND text_content LIKE ?2 "
            L"ORDER BY is_pinned DESC,order_rank DESC,updated_at DESC,id DESC LIMIT 1 OFFSET ?3");
        reference.Bind(1, std::wstring(L"coldneedle"));
        reference.Bind(2, std::wstring(L"%coldneedle%"));
        reference.Bind(3, offset);
        REQUIRE(reference.Step());
        CHECK(test::HistoryProjectionMatches(reference, page.front()));
        CHECK_FALSE(reference.Step());
    };
    for (size_t offset = 0; offset < expected.size(); ++offset)
        checkRow(static_cast<int>(offset), expected[offset], true);

    {
        HistoryPageTimings timing;
        HistoryRepository history(*db, &timing);
        const auto page = history.ListPage(0, 4, L"coldneedle", std::nullopt, 512);
        REQUIRE(page.size() == 4);
        CHECK(timing.sparse.fullLarge.rows == 4);
        CHECK(timing.sparse.verifiedCreatedRows == 2);
        for (size_t i = 0; i < page.size(); ++i) CHECK(page[i].id == expected[i].id);
        const auto cached = history.ListPage(1, 1, L"coldneedle", std::nullopt, 512);
        REQUIRE(cached.size() == 1);
        CHECK(cached.front().id == expected[1].id);
        CHECK(cached.front().createdAt == expected[1].created);
        CHECK(timing.sparse.cachedLarge.rows == 1);
        CHECK(timing.sparse.verifiedCreatedRows == 0);
    }
    {
        HistoryPageTimings timing;
        HistoryRepository history(*db, &timing);
        const auto page = history.ListPage(0, static_cast<int>(expected.size()), L"coldneedle", std::nullopt, 512);
        REQUIRE(page.size() == expected.size());
        CHECK(timing.sparse.measured);
        CHECK(timing.sparse.fullLarge.rows == expected.size() - 1);
        CHECK(timing.sparse.verifiedCreatedRows == 0); // No ordered cursor keys when matches equal the limit.
    }
    {
        HistoryPageTimings timing;
        HistoryRepository history(*db, &timing);
        const auto page = history.ListPage(0, 1, L"coldneedle", std::nullopt, 512, HistorySortMode::FirstCaptured);
        REQUIRE(page.size() == 1);
        CHECK(page.front().id == 113);
        CHECK(page.front().createdAt == 10000000000000LL);
        CHECK(timing.sparse.fullLarge.rows == 1);
        CHECK(timing.sparse.verifiedCreatedRows == 0);
    }

    db->Execute("DROP INDEX idx_history_first_captured");
    checkRow(0, expected[0], false);
    checkRow(1, expected[1], false);
}

TEST_CASE("medium filtered history pages verify large created values without changing SQL projections") {
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    db->Execute("PRAGMA encoding='UTF-8'");
    test::CreateLegacyV5Fixture(*db);
    db->Execute("WITH RECURSIVE n(x) AS (VALUES(1) UNION ALL SELECT x+1 FROM n WHERE x<513) "
        "INSERT INTO history_items(id,item_kind,text_content,image_rel_path,thumb_rel_path,legacy_content_type,"
        "source_app,dedup_key,search_terms,is_pinned,paste_count,order_rank,created_at,updated_at,"
        "imported_legacy_id,imported_legacy_uuid) "
        "SELECT x,'text',CASE WHEN x IN (1,2) THEN 'mediumneedle ' || printf('%070000d',x) "
        "ELSE 'mediumneedle filler' END,'image/'||x,'thumb/'||x,'legacy/'||x,'source/'||x,"
        "'key/'||x,'mediumneedle',CASE WHEN x IN (1,2) THEN 1 ELSE 0 END,x,"
        "CASE x WHEN 1 THEN 1700000000456 WHEN 2 THEN 700 ELSE -x END,"
        "CASE x WHEN 1 THEN 1700000000456 WHEN 2 THEN 1700000000 ELSE x END,"
        "CASE x WHEN 1 THEN 42 WHEN 2 THEN 1700000000000 ELSE x END,80000+x,'uuid/'||x FROM n");
    auto sizes = db->Prepare(L"SELECT count(*) FROM history_items WHERE id IN (1,2) "
        L"AND length(CAST(text_content AS BLOB))>65536");
    REQUIRE(sizes.Step());
    REQUIRE(sizes.ColumnInt(0) == 2);

    HistoryPageTimings timing;
    HistoryRepository history(*db, &timing);
    const auto page = history.ListPage(0, 3, L"mediumneedle", std::nullopt, 512, HistorySortMode::ListOrder);
    REQUIRE(page.totalCount == 513);
    REQUIRE(page.size() == 3);
    CHECK(timing.sparse.measured);
    CHECK(timing.sparse.filteredOrder);
    CHECK_FALSE(timing.sparse.matchedIdScan); // Legacy raw stores still use the predicate cursor.
    CHECK(timing.sparse.fullLarge.rows == 2);
    CHECK(timing.sparse.verifiedCreatedRows == 1); // Rank proves ID 1; ID 2's seconds key is ambiguous.
    CHECK(page[0].id == 1);
    CHECK(page[1].id == 2);
    CHECK(page[2].id == 3);
    CHECK(page[0].createdAt == 1700000000456LL);
    CHECK(page[1].createdAt == 1700000000LL);

    auto reference = db->Prepare(L"SELECT id,item_kind,substr(COALESCE(text_content,''),1,512), "
        L"COALESCE(image_rel_path,''),COALESCE(thumb_rel_path,''),COALESCE(legacy_content_type,''), "
        L"COALESCE(source_app,''),'',is_pinned,paste_count,order_rank,created_at,updated_at, "
        L"imported_legacy_id,COALESCE(imported_legacy_uuid,''), " +
        test::ReferenceSearchPreviewSql({L"text_content", L"image_rel_path", L"thumb_rel_path"}) +
        L" FROM history_items WHERE item_kind='text' AND text_content LIKE ?2 "
        L"ORDER BY is_pinned DESC,order_rank DESC,updated_at DESC,id DESC LIMIT 3");
    reference.Bind(1, std::wstring(L"mediumneedle"));
    reference.Bind(2, std::wstring(L"%mediumneedle%"));
    for (const auto& row : page) {
        REQUIRE(reference.Step());
        CHECK(test::HistoryProjectionMatches(reference, row));
    }
    CHECK_FALSE(reference.Step());
}
