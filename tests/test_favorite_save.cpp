#include <doctest/doctest.h>

#include "LegacySchemaFixture.h"
#include "core/SearchNormalizer.h"
#include "storage/FavoritesRepository.h"
#include "storage/Schema.h"

#include <random>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using namespace winclipboardx;

std::wstring Body(size_t units = 180000) {
    std::wstring text(units, L' ');
    text.replace(0, 8, L"saveword");
    text.replace(65535, 2, L"\U0001f642");
    text[65540] = L'\0';
    text.replace(units - 9, 9, L"tailtoken");
    return text;
}

long long Scalar(Database& db, const wchar_t* sql) {
    auto row = db.Prepare(sql);
    REQUIRE(row.Step());
    return row.ColumnInt64(0);
}

// Exercise the original raw writer and its actual storage and FTS triggers.
void InsertControl(Database& db, const std::wstring& title, const std::wstring& body) {
    auto row = db.Prepare(L"INSERT INTO favorites(id,title,note,item_kind,text_content,search_terms,"
                          L"group_name,order_rank,created_at,updated_at) "
                          L"VALUES('control',?1,'memo','text',?2,?3,'group',10,10,10)");
    row.Bind(1, title);
    row.Bind(2, body);
    row.Bind(3, SearchNormalizer::BuildCombinedIndexTerms(title, L"memo", body));
    row.Execute();
}

void CheckControl(Database& db) {
    auto row = db.Prepare(
        L"SELECT typeof(a.text_content)=typeof(b.text_content), "
        L"CAST(a.text_content AS BLOB) IS CAST(b.text_content AS BLOB), a.text_z IS b.text_z, "
        L"CAST(a.title AS BLOB) IS CAST(b.title AS BLOB), a.note=b.note, a.group_name=b.group_name, "
        L"a.search_terms=b.search_terms FROM favorites a JOIN favorites b ON b.id='control' WHERE a.id='saved'");
    REQUIRE(row.Step());
    for (int column = 0; column < 7; ++column) {
        CAPTURE(column);
        CHECK(row.ColumnInt(column) == 1);
    }
    REQUIRE_FALSE(row.Step());
    FavoritesRepository favorites(db);
    const auto saved = favorites.GetById(L"saved"), control = favorites.GetById(L"control");
    REQUIRE((saved && control));
    CHECK(bool(saved->textContent == control->textContent));
    db.Execute("INSERT INTO favorites_fts(favorites_fts,rank) VALUES('integrity-check',1)");
}

TEST_CASE("favorite save: long inserts and edits preserve frames, rowids, pins and FTS") {
    for (const auto encoding : {"UTF-8", "UTF-16le", "UTF-16be"}) {
        INFO(encoding);
        auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
        db->Execute(("PRAGMA encoding='" + std::string(encoding) + "'").c_str());
        EnsureSchema(*db);
        FavoritesRepository favorites(*db);
        auto body = Body();
        const auto beforeControl = db->ChangeToken().totalChanges;
        InsertControl(*db, L"title", body);
        const auto beforeInsert = db->ChangeToken().totalChanges;
        favorites.InsertText(L"saved", L"title", L"memo", body, L"group", 10);
        const auto id = db->LastInsertRowId();
        const auto inserted = db->ChangeToken().totalChanges - beforeInsert;
        CHECK(beforeInsert - beforeControl == inserted + 1);
        REQUIRE(Scalar(*db, L"SELECT fts_id FROM favorites WHERE id='saved' AND text_content IS NULL AND length(text_z)>0") == id);
        CheckControl(*db);
        REQUIRE(favorites.SetPinned(L"saved", true));
        favorites.IncrementPasteCount(L"saved", 12);

        // Same terms, so neither the standard FTS trigger nor its index changes.
        // A raw update would also set the frame and then clear text_content.
        body[0] = L'S';
        const auto before = db->ChangeToken().totalChanges;
        REQUIRE(favorites.UpdateTitleAndNote(L"saved", L"title", L"memo", body));
        CHECK(db->ChangeToken().totalChanges == before + 1);
        auto update = db->Prepare(L"UPDATE favorites SET text_content=?1 WHERE id='control'");
        update.Bind(1, body);
        update.Execute();
        CheckControl(*db);
        REQUIRE(favorites.UpdateTitleAndNote(L"saved", L"renamed", L"memo"));
        const auto item = favorites.GetById(L"saved");
        REQUIRE(item);
        CHECK((item->pinned && item->pasteCount == 1 && item->createdAt == 10 && item->orderRank == 10));
        CHECK(bool(item->textContent == body));
        CHECK(Scalar(*db, L"SELECT rowid FROM favorites_fts WHERE favorites_fts MATCH 'renamed AND tailtoken'") == id);

        REQUIRE(favorites.UpdateTitleAndNote(L"saved", L"title", L"memo", L"x"));
        REQUIRE(Scalar(*db, L"SELECT text_z IS NULL AND text_content='x' FROM favorites WHERE id='saved'") == 1);
        REQUIRE(favorites.UpdateTitleAndNote(L"saved", L"title", L"memo", body));
        CheckControl(*db);
        CHECK_FALSE(favorites.UpdateTitleAndNote(L"missing", L"title", L"memo", body));
        CHECK(db->IsAutocommit());
    }
}

TEST_CASE("favorite save: history toggle keeps the complete title and respects the caller transaction") {
    auto db = Database::OpenInMemory();
    HistoryRepository history(*db);
    FavoritesRepository favorites(*db);
    const auto body = Body();
    const auto source = history.InsertText(body, L"", false, 1);
    const auto key = L"history-" + std::to_wstring(source);
    db->Execute("BEGIN IMMEDIATE");
    favorites.ToggleFromHistory(history, source, 20);
    REQUIRE_FALSE(db->IsAutocommit());
    const auto rowid = db->LastInsertRowId();
    CHECK(Scalar(*db, L"SELECT rowid FROM favorites WHERE text_content IS NULL AND length(text_z)>0") == rowid);
    const auto saved = favorites.GetBySourceHistoryId(source);
    REQUIRE(saved);
    CHECK(bool(saved->title == body));
    CHECK(bool(saved->textContent == body));
    CHECK((saved->id == key && saved->sourceHistoryId == source && saved->updatedAt == 20));
    CHECK(Scalar(*db, L"SELECT rowid FROM favorites_fts WHERE favorites_fts MATCH 'tailtoken'") == rowid);
    REQUIRE_THROWS_AS(favorites.InsertText(key, L"duplicate", L"", body, L"", 21), std::runtime_error);
    REQUIRE_FALSE(db->IsAutocommit());
    REQUIRE(favorites.UpdateTitleAndNote(key, L"edited", L"memo", body + L" changed", L"group"));
    CHECK(Scalar(*db, L"SELECT rowid FROM favorites_fts WHERE favorites_fts MATCH 'changed'") == rowid);
    db->Execute("ROLLBACK");
    CHECK_FALSE(favorites.GetById(key));
    CHECK(Scalar(*db, L"SELECT count(*) FROM favorites_fts WHERE favorites_fts MATCH 'tailtoken'") == 0);
    // Compare two committed writes with identical title, body and FTS terms.
    const auto before = db->ChangeToken().totalChanges;
    favorites.ToggleFromHistory(history, source, 30);
    const auto middle = db->ChangeToken().totalChanges;
    {
        auto control = db->Prepare(L"INSERT INTO favorites(id,title,item_kind,text_content,search_terms,order_rank,"
                                   L"created_at,updated_at) VALUES('control',?1,'text',?1,?2,30,30,30)");
        control.Bind(1, body);
        control.Bind(2, SearchNormalizer::BuildIndexTerms(body));
        control.Execute();
    }
    CHECK(db->ChangeToken().totalChanges - middle == middle - before + 1);
    REQUIRE(history.DeleteById(source));
    const auto detached = favorites.GetById(key);
    REQUIRE(detached);
    CHECK_FALSE(detached->sourceHistoryId);
    CHECK(bool(detached->title == body && detached->textContent == body));
}

TEST_CASE("favorite save: custom and same-name triggers still receive the complete raw value") {
    auto db = Database::OpenInMemory();
    FavoritesRepository favorites(*db);
    const auto body = Body();
    favorites.InsertText(L"original", L"before", L"", body, L"", 1);
    SUBCASE("main replacement insert") {
        db->Execute("DROP TRIGGER favorites_body_ai; CREATE TRIGGER favorites_body_ai AFTER INSERT ON favorites "
                    "WHEN typeof(NEW.text_content)='text' AND wc_utf16_bytes(NEW.text_content)=360000 "
                    "BEGIN SELECT RAISE(ABORT,'raw insert'); END");
        CHECK_THROWS_WITH(favorites.InsertText(L"new", L"title", L"", body, L"", 2),
                          "Failed to execute SQLite statement: raw insert");
        CHECK_FALSE(favorites.GetById(L"new"));
    }
    SUBCASE("main replacement edit") {
        db->Execute("DROP TRIGGER favorites_body_au; CREATE TRIGGER favorites_body_au AFTER UPDATE OF text_content "
                    "ON favorites WHEN NEW.text_content IS NOT NULL BEGIN SELECT RAISE(ABORT,'raw edit'); END");
        CHECK_THROWS_WITH(favorites.UpdateTitleAndNote(L"original", L"after", L"", body + L" changed"),
                          "Failed to execute SQLite statement: raw edit");
    }
    SUBCASE("TEMP trigger with the standard name ignores an edit") {
        db->Execute("CREATE TEMP TRIGGER favorites_body_au BEFORE UPDATE OF text_content ON main.favorites "
                    "WHEN NEW.text_content IS NOT NULL BEGIN SELECT RAISE(IGNORE); END");
        CHECK_FALSE(favorites.UpdateTitleAndNote(L"original", L"after", L"", body + L" changed"));
    }
    REQUIRE(db->IsAutocommit());
    const auto original = favorites.GetById(L"original");
    REQUIRE(original);
    CHECK(original->title == L"before");
    CHECK(bool(original->textContent == body));
}

TEST_CASE("favorite save: BOMs, unusual text and incompressible input follow the original writer") {
    for (const auto encoding : {"UTF-8", "UTF-16le", "UTF-16be"}) {
        INFO(encoding);
        auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
        db->Execute(("PRAGMA encoding='" + std::string(encoding) + "'").c_str());
        EnsureSchema(*db);
        FavoritesRepository favorites(*db);
        const auto compare = [&](const std::wstring& body, const std::wstring& title = L"title") {
            InsertControl(*db, title, body);
            favorites.InsertText(L"saved", title, L"memo", body, L"group", 10);
            CheckControl(*db);
            // Exercise the same edit on both rows. Overflow reads may consume
            // a leading BOM even when the on-disk representation retained it.
            const auto seed = Body();
            for (const auto* value : {&seed, &body}) {
                auto edit = db->Prepare(L"UPDATE favorites SET title=?1,text_content=?2,search_terms=?3 WHERE id='control'");
                edit.Bind(1, title);
                edit.Bind(2, *value);
                edit.Bind(3, SearchNormalizer::BuildCombinedIndexTerms(title, L"memo", *value));
                edit.Execute();
                REQUIRE(favorites.UpdateTitleAndNote(L"saved", title, L"memo", *value));
            }
            CheckControl(*db);
            db->Execute("DELETE FROM favorites");
        };
        for (unsigned value : {0xfeffu, 0xfffeu, 0xd800u, 0xffffu}) {
            CAPTURE(value);
            auto body = Body(131073);
            body[value == 0xfeff || value == 0xfffe ? 0 : body.size() - 1] = static_cast<wchar_t>(value);
            compare(body);
        }
        compare(Body(), L"\ufefftitle");
        if (std::string_view(encoding) != "UTF-16le") continue;
        auto noisy = Body(262144);
        std::mt19937 random(0x1617);
        for (auto& c : noisy) {
            do { c = static_cast<wchar_t>(random() & 0xffffu); }
            while ((c >= 0xd800 && c <= 0xdfff) || c >= 0xfffe);
        }
        noisy.front() = L'a';
        noisy[131072] = 0;
        auto strict = db->Prepare(L"SELECT wc_pack(?1) IS NULL");
        strict.Bind(1, noisy);
        REQUIRE(strict.Step());
        REQUIRE(strict.ColumnInt(0) == 1);
        REQUIRE_FALSE(strict.Step());
        compare(noisy);
    }
}

TEST_CASE("favorite save: legacy v5 and v6 stores keep the original storage and FTS behavior") {
    for (int version : {5, 6}) {
        CAPTURE(version);
        auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
        test::CreateLegacyV5Fixture(*db);
        if (version == 6) test::MigrateV5FixtureToV6(*db);
        FavoritesRepository favorites(*db);
        const auto body = Body();
        favorites.InsertText(L"saved", L"title", L"memo", body, L"group", 10);
        REQUIRE(favorites.UpdateTitleAndNote(L"saved", L"title", L"memo", body + L" another"));
        const auto row = favorites.GetById(L"saved");
        REQUIRE(row);
        CHECK(bool(row->textContent == body + L" another"));
        CHECK(Scalar(*db, L"SELECT count(*) FROM favorites_fts WHERE favorites_fts MATCH 'another'") == 1);
        CHECK(Scalar(*db, L"PRAGMA user_version") == version);
        EnsureSchema(*db);
        auto changed = body + L" another";
        changed.front() = L'S';
        const auto before = db->ChangeToken().totalChanges;
        REQUIRE(favorites.UpdateTitleAndNote(L"saved", L"title", L"memo", changed));
        CHECK(db->ChangeToken().totalChanges == before + 1);
        const auto upgraded = favorites.GetById(L"saved");
        REQUIRE(upgraded);
        CHECK(bool(upgraded->textContent == changed));
    }
}
} // namespace
