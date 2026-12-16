#include <doctest/doctest.h>

#include "app/ClipboardCaptureService.h"
#include "storage/Database.h"
#include "storage/DataMaintenance.h"
#include "storage/HistoryRepository.h"
#include "storage/Schema.h"

#include <random>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using namespace winclipboardx;

std::wstring LongBody(const wchar_t* token, size_t units = 262154) {
    constexpr std::wstring_view suffix = L" tailtoken";
    std::wstring body = L" ";
    body += token;
    body.resize(units - suffix.size(), L' ');
    body.append(suffix);
    return body;
}

long long Scalar(Database& db, const std::wstring& sql) {
    auto row = db.Prepare(sql);
    REQUIRE(row.Step());
    return row.ColumnInt64(0);
}

void CheckOnlyBody(Database& db, long long id, const std::wstring& expected) {
    REQUIRE(Scalar(db, L"SELECT count(*) FROM history_items") == 1);
    REQUIRE(Scalar(db, L"SELECT id FROM history_items WHERE text_content IS NULL AND text_z=X''") == id);
    REQUIRE(Scalar(db, L"SELECT count(*) FROM history_bodies") == 1);
    REQUIRE(Scalar(db, L"SELECT doc FROM history_bodies WHERE length(frame)>0") == id);
    REQUIRE(Scalar(db, L"SELECT count(*) FROM history_body_screen") == 1);
    REQUIRE(Scalar(db, L"SELECT doc FROM history_body_screen WHERE length(bits)=64 AND length(blocks)>0") == id);
    CHECK(bool(HistoryRepository(db).ReadPreviewText(id) == expected));
    db.Execute("INSERT INTO history_fts(history_fts,rank) VALUES('integrity-check',1)");
}

TEST_CASE("capture pack: compare inline and side frames and FTS with repository inserts in three encodings") {
    for (const auto encoding : {"UTF-8", "UTF-16le", "UTF-16be"}) {
        INFO(encoding);
        auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
        const std::string name(encoding);
        if (name != "UTF-8") db->Execute(("PRAGMA encoding='" + name + "'").c_str());
        EnsureSchema(*db);
        db->Execute("BEGIN IMMEDIATE");
        REQUIRE(CanInsertPackedHistory(*db));
        db->Execute("ROLLBACK");
        {
            auto actual = db->Prepare(L"PRAGMA encoding");
            REQUIRE(actual.Step());
            REQUIRE(actual.ColumnText(0) == std::wstring(name.begin(), name.end()));
        }
        // Keep the default H1 on UTF-8. In D1 only "pac" occurs before NUL,
        // while "tai" must remain searchable through the full FTS terms.
        if (name == "UTF-16be") db->Execute("DELETE FROM history_body_dictionary;"
                                           "INSERT INTO history_body_dictionary VALUES(1,'D1:pactai')");
        // Force sparse 64-bit rowids. Read each id before any other write.
        db->Execute("INSERT INTO history_items(id,item_kind,text_content,dedup_key,order_rank,created_at,updated_at) "
                    "VALUES(4294967311,'text','x','seed',1,1,1)");
        ClipboardCaptureService capture(*db);
        HistoryRepository history(*db);
        enum class Expect { Native, Inline, Side, Raw };
        const auto compare = [&](const std::wstring& body, Expect expect = Expect::Native) {
            const auto result = capture.IngestText(body, 20);
            REQUIRE(result.inserted);
            REQUIRE(result.historyId > 4294967311LL);
            CHECK(db->LastInsertRowId() == result.historyId);
            CHECK(Scalar(*db, L"SELECT max(id) FROM history_items") == result.historyId);
            const auto ref = history.InsertText(body, L"", false, 20);
            REQUIRE(ref != result.historyId);
            CHECK(db->LastInsertRowId() == ref);

            auto row = db->Prepare(
                L"SELECT typeof(a.text_content)=typeof(b.text_content), "
                L"CAST(a.text_content AS BLOB) IS CAST(b.text_content AS BLOB), a.text_z IS b.text_z, "
                L"f.frame IS g.frame, m.bits IS n.bits, m.blocks IS n.blocks, "
                L"a.search_terms=b.search_terms, a.dedup_key=b.dedup_key, "
                L"a.text_content IS NULL AND a.text_z=X'' AND length(f.frame)>0, m.blocks IS X'', "
                L"(SELECT count(*) FROM history_fts WHERE history_fts MATCH 'packtoken AND tailtoken' "
                L"AND rowid IN (?1,?2)), hex(substr(m.bits,1,1)), "
                L"a.text_z IS NULL AND f.doc IS NULL, CAST(a.text_content AS BLOB), "
                L"a.text_content IS NULL AND length(a.text_z)>0 AND f.doc IS NULL AND m.blocks IS NULL "
                L"FROM history_items a JOIN history_items b ON b.id=?2 "
                L"LEFT JOIN history_bodies f ON f.doc=a.id LEFT JOIN history_bodies g ON g.doc=b.id "
                L"JOIN history_body_screen m ON m.doc=a.id JOIN history_body_screen n ON n.doc=b.id WHERE a.id=?1");
            row.Bind(1, result.historyId);
            row.Bind(2, ref);
            REQUIRE(row.Step());
            for (int col = 0; col < 8; ++col) {
                CAPTURE(col);
                CHECK(row.ColumnInt(col) == 1);
            }
            if (expect == Expect::Side) REQUIRE(row.ColumnInt(8) == 1);
            if (expect == Expect::Inline) REQUIRE(row.ColumnInt(14) == 1);
            CHECK(row.ColumnInt(9) == (body.front() == 0));
            CHECK(row.ColumnInt(10) == 2); // FTS indexes the suffix even when the mask stops at NUL.
            if (name == "UTF-16be") CHECK(row.ColumnText(11) == (body.front() == 0 ? L"00" : L"01"));
            if (expect == Expect::Raw) {
                REQUIRE(row.ColumnInt(12) == 1);
                const std::string_view raw(reinterpret_cast<const char*>(body.data()), body.size() * sizeof(wchar_t));
                CHECK(bool(row.ColumnBlob(13) == raw));
            }
            REQUIRE_FALSE(row.Step());
            // Use the same reader on both sides for anomalous SQLite text.
            const auto preview = history.LoadSharedPreviewText(result.historyId);
            const auto control = history.LoadSharedPreviewText(ref);
            REQUIRE((preview && control));
            CHECK(bool(*preview == *control));
            CHECK(bool(history.ReadPreviewText(result.historyId) == history.ReadPreviewText(ref)));
            if (expect != Expect::Native) CHECK(bool(*preview == body));
        };
        for (size_t units : {65535u, 65536u, 65537u, 131071u, 131072u, 131073u}) {
            CAPTURE(units);
            auto input = LongBody(L"packtoken", units);
            input.replace(units / 2 - 1, 2, L"\U0001f642");
            input[units / 2 + 2] = L'\0';
            compare(input, units > 131072 ? Expect::Side : Expect::Inline);
        }
        auto body = LongBody(L"packtoken");
        body.replace(65535, 2, L"\U0001f642");
        body[131072] = L'\0';
        compare(body, Expect::Side);
        body.front() = 0xfeff;
        compare(body);
        body.front() = 0;
        compare(body, Expect::Side);
        body.front() = L' ';
        for (unsigned ch : {0xdc00u, 0xfdd0u, 0xfffeu, 0xffffu}) {
            CAPTURE(ch);
            body[200000] = static_cast<wchar_t>(ch); // Isolated low surrogate or noncharacter beyond NUL.
            compare(body);
        }
        // A UTF-16 overflow read can consume a leading BOM. Let the ordinary
        // insert decide the exact inline/side placement at the threshold.
        for (unsigned bom : {0xfeffu, 0xfffeu}) {
            for (size_t units : {131072u, 131073u, 131074u}) {
                CAPTURE(bom);
                CAPTURE(units);
                body = LongBody(L"packtoken", units);
                body.front() = static_cast<wchar_t>(bom);
                body[65536] = 0;
                compare(body);
            }
        }
        if (name == "UTF-16le") {
            // Rejection sampling preserves entropy without generating malformed UTF-16.
            body = LongBody(L"packtoken");
            std::mt19937 rng(0x7d330e);
            for (size_t i = 11; i < body.size() - 10; ++i) {
                auto& c = body[i];
                do { c = static_cast<wchar_t>(rng() & 0xffffu); }
                while ((c >= 0xd800 && c <= 0xdfff) || c >= 0xfffe);
            }
            body[131072] = 0;
            auto strict = db->Prepare(L"SELECT wc_pack(?1) IS NULL");
            strict.Bind(1, body);
            REQUIRE(strict.Step());
            REQUIRE(strict.ColumnInt(0) == 1); // Valid input, no size benefit.
            REQUIRE_FALSE(strict.Step());
            compare(body, Expect::Raw);
            body = body.substr(0, 65526) + L" tailtoken";
            body[32768] = 0;
            compare(body, Expect::Raw);
        }
        db->Execute("INSERT INTO history_fts(history_fts,rank) VALUES('integrity-check',1)");
    }
}

TEST_CASE("capture pack: one fewer update with a valid dictionary and safe fallback without it") {
    bool side = true;
    SUBCASE("inline frame") { side = false; }
    SUBCASE("side frame") {}
    const auto check = [&](const char* replace, bool valid) {
        INFO((replace ? replace : "default dictionary"));
        auto db = Database::OpenInMemory();
        if (replace) db->Execute(replace);
        ClipboardCaptureService capture(*db);
        HistoryRepository history(*db);
        const auto body = LongBody(L"packtoken", side ? 262154 : 65536);
        // Both operations insert the same terms and commit on this fresh connection.
        // Compare their deltas without assuming a fixed number of FTS writes.
        const auto changes = [&] { return Scalar(*db, L"SELECT total_changes()"); };
        const auto before = changes();
        const auto result = capture.IngestText(body, 10);
        REQUIRE(result.inserted);
        const auto middle = changes();
        db->Execute("BEGIN IMMEDIATE");
        const auto ref = history.InsertText(body, L"", false, 10);
        db->Execute("COMMIT");
        const auto regular = changes() - middle;
        const auto captured = middle - before;
        CAPTURE(regular);
        CAPTURE(captured);
        // A missing dictionary omits only the screen, not the frame.
        CHECK(regular - captured == 1);
        CHECK(Scalar(*db, L"SELECT count(*) FROM history_body_screen") == (valid ? 2 : 0));
        if (side) {
            CHECK(Scalar(*db, L"SELECT count(*) FROM history_items h JOIN history_bodies b ON b.doc=h.id "
                              L"WHERE h.text_content IS NULL AND h.text_z=X'' AND length(b.frame)>0") == 2);
        } else {
            CHECK(Scalar(*db, L"SELECT count(*) FROM history_bodies") == 0);
            CHECK(Scalar(*db, L"SELECT count(*) FROM history_items WHERE text_content IS NULL AND length(text_z)>0") == 2);
            CHECK(Scalar(*db, L"SELECT count(*) FROM history_body_screen WHERE blocks IS NOT NULL") == 0);
        }
        CHECK(bool(history.ReadPreviewText(result.historyId) == body));
        CHECK(bool(history.ReadPreviewText(ref) == body));
        // Interior substring: no FTS prefix can hide a false negative in the mask.
        CHECK(history.ListPage(0, 2, L"acktok", {}, 64).totalCount == 2);
    };
    check(nullptr, true);
    check("DELETE FROM history_body_dictionary; INSERT INTO history_body_dictionary VALUES(1,'D1:acktok')", true);
    check("DELETE FROM history_body_dictionary", false);
    check("DELETE FROM history_body_dictionary; INSERT INTO history_body_dictionary VALUES(1,'D1:ackack')", false);
}

TEST_CASE("capture pack: recognize an upgraded column order and optional duplicate origins") {
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    db->Execute("CREATE TABLE history_items (id INTEGER PRIMARY KEY,item_kind TEXT NOT NULL,"
                "text_content TEXT,image_rel_path TEXT,thumb_rel_path TEXT,dedup_key TEXT NOT NULL,"
                "is_pinned INTEGER NOT NULL DEFAULT 0,paste_count INTEGER NOT NULL DEFAULT 0,"
                "order_rank INTEGER NOT NULL,created_at INTEGER NOT NULL,updated_at INTEGER NOT NULL)");
    EnsureSchema(*db);
    const auto recognized = [&] {
        db->Execute("BEGIN IMMEDIATE");
        const bool accepted = CanInsertPackedHistory(*db);
        db->Execute("ROLLBACK");
        return accepted;
    };
    REQUIRE(recognized());
    HistoryRepository history(*db);
    history.InsertText(L"same", L"", false, 10);
    history.InsertText(L"same", L"", false, 20);
    REQUIRE(DataMaintenanceService(*db).MergeExactTextHistory().removedRows == 1);
    REQUIRE(recognized());
    const auto body = LongBody(L"upgraded");
    const auto result = ClipboardCaptureService(*db).IngestText(body, 30);
    REQUIRE(result.inserted);
    CHECK(bool(history.ReadPreviewText(result.historyId) == body));
    db->Execute("CREATE TEMP TABLE history_items(id INTEGER)");
    CHECK_FALSE(recognized());
    db->Execute("DROP TABLE temp.history_items; ALTER TABLE history_items ADD COLUMN extra TEXT");
    CHECK_FALSE(recognized());
}

TEST_CASE("capture pack: main and TEMP triggers observe the original insert or frame update") {
    auto db = Database::OpenInMemory();
    ClipboardCaptureService capture(*db);
    const auto old = LongBody(L"oldtoken");
    const auto first = capture.IngestText(old, 10); // Warm the writer before schema changes.
    REQUIRE(first.inserted);
    auto body = LongBody(L"packtoken");
    body[128] = L'\0';
    std::wstring restore;
    std::string trigger, drop;
    SUBCASE("main insert") {
        trigger = "CREATE TRIGGER see_raw BEFORE INSERT ON history_items WHEN NEW.text_z IS NULL ";
        drop = "DROP TRIGGER main.see_raw";
    }
    SUBCASE("TEMP update on the main table") {
        trigger = "CREATE TEMP TRIGGER see_raw BEFORE UPDATE OF text_z ON main.history_items WHEN length(NEW.text_z)>0 ";
        drop = "DROP TRIGGER temp.see_raw";
    }
    SUBCASE("TEMP insert under a standard main trigger name") {
        trigger = "CREATE TEMP TRIGGER history_items_body_ai BEFORE INSERT ON main.history_items WHEN NEW.text_z IS NULL ";
        drop = "DROP TRIGGER temp.history_items_body_ai";
    }
    SUBCASE("standard trigger replaced under its original name") {
        {
            auto saved = db->Prepare(L"SELECT sql FROM main.sqlite_master WHERE type='trigger' "
                                     L"AND name='history_items_body_frame'");
            REQUIRE(saved.Step());
            restore = saved.ColumnText(0);
        }
        drop = "DROP TRIGGER main.history_items_body_frame";
        db->Execute(drop.c_str());
        trigger = "CREATE TRIGGER history_items_body_frame AFTER UPDATE OF text_z ON history_items "
                  "WHEN length(NEW.text_z)>0 ";
    }
    // This fixture is ASCII, including its NUL. Inspect the full byte length
    // and the suffix that SQLite length(TEXT) would miss.
    trigger += "AND typeof(NEW.text_content)='text' AND length(CAST(NEW.text_content AS BLOB))=" +
               std::to_string(body.size()) + " "
               "AND substr(CAST(NEW.text_content AS BLOB),-9)=CAST('tailtoken' AS BLOB) "
               "BEGIN SELECT RAISE(ABORT,'raw body visible'); END";
    db->Execute(trigger.c_str());
    db->Execute("BEGIN IMMEDIATE");
    CHECK_FALSE(CanInsertPackedHistory(*db));
    db->Execute("ROLLBACK");
    REQUIRE_THROWS_WITH(capture.IngestText(body, 20), "Failed to execute SQLite statement: raw body visible");
    REQUIRE(db->IsAutocommit());
    CheckOnlyBody(*db, first.historyId, old);
    db->Execute(drop.c_str());
    if (!restore.empty()) db->Prepare(restore).Execute();
    const auto retry = capture.IngestText(body, 30);
    REQUIRE(retry.inserted);
    CHECK(db->LastInsertRowId() == retry.historyId);
    CHECK(bool(HistoryRepository(*db).ReadPreviewText(retry.historyId) == body));
    CHECK(Scalar(*db, L"SELECT rowid FROM history_fts WHERE history_fts MATCH 'packtoken'") == retry.historyId);
}

TEST_CASE("capture pack: deferred trim failure rolls back the frame and duplicate state") {
    auto db = Database::OpenInMemory();
    ClipboardCaptureOptions options;
    options.historyLimit = 1;
    ClipboardCaptureService capture(*db, options);
    const auto old = LongBody(L"oldtoken"), body = LongBody(L"packtoken");
    const auto first = capture.IngestText(old, 10);
    REQUIRE(first.inserted);
    // No custom trigger. Only the trim deletes the referenced row, and the
    // deferred constraint lets that delete finish before COMMIT fails.
    db->Execute("CREATE TABLE hold(doc INTEGER REFERENCES history_items(id) DEFERRABLE INITIALLY DEFERRED);"
                "INSERT INTO hold SELECT id FROM history_items");
    // Exercise both bindings of the same frame UPDATE across rolled-back captures.
    REQUIRE_THROWS_WITH(capture.IngestText(LongBody(L"packtoken", 65536), 19),
                        "Failed to execute SQLite SQL: FOREIGN KEY constraint failed");
    REQUIRE(db->IsAutocommit());
    CheckOnlyBody(*db, first.historyId, old);
    REQUIRE_THROWS_WITH(capture.IngestText(body, 20), "Failed to execute SQLite SQL: FOREIGN KEY constraint failed");
    REQUIRE(db->IsAutocommit());
    CheckOnlyBody(*db, first.historyId, old);
    CHECK(Scalar(*db, L"SELECT count(*) FROM history_fts WHERE history_fts MATCH 'packtoken'") == 0);
    db->Execute("DROP TABLE hold");
    const auto retry = capture.IngestText(body, 30);
    REQUIRE(retry.inserted);
    REQUIRE(retry.historyId != first.historyId);
    CHECK(db->LastInsertRowId() == retry.historyId);
    CheckOnlyBody(*db, retry.historyId, body);
    const auto repeat = capture.IngestText(body, 40);
    CHECK((!repeat.inserted && repeat.updatedExisting && repeat.replacedRecentDuplicate));
    CHECK(repeat.historyId == retry.historyId);
    CHECK(Scalar(*db, L"SELECT updated_at FROM history_items") == 40);
    capture.UpdateCaptureSettings(false, 0);
    const auto copy = capture.IngestText(body, 50);
    REQUIRE(copy.inserted);
    CHECK(copy.historyId != retry.historyId);
    CHECK(db->LastInsertRowId() == copy.historyId);
    CHECK(Scalar(*db, L"SELECT count(*) FROM history_bodies") == 2);
    CHECK(Scalar(*db, L"SELECT count(*) FROM history_fts WHERE history_fts MATCH 'packtoken'") == 2);
}

TEST_CASE("capture pack: capture cannot take over a caller transaction") {
    auto db = Database::OpenInMemory();
    ClipboardCaptureService capture(*db);
    const auto body = LongBody(L"packtoken");
    db->Execute("BEGIN IMMEDIATE");
    const auto owned = HistoryRepository(*db).InsertText(L"caller", L"", false, 1);
    REQUIRE_THROWS_AS(capture.IngestText(body, 2), std::runtime_error);
    REQUIRE_FALSE(db->IsAutocommit());
    CHECK(Scalar(*db, L"SELECT count(*) FROM history_items") == 1);
    CHECK(Scalar(*db, L"SELECT id FROM history_items") == owned);
    db->Execute("ROLLBACK");
    REQUIRE(Scalar(*db, L"SELECT count(*) FROM history_items") == 0);
    REQUIRE(capture.IngestText(body, 3).inserted);
}
} // namespace
