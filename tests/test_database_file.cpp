#include <doctest/doctest.h>

#include "LegacySchemaFixture.h"
#include "app/BackgroundPageLoader.h"
#include "storage/Database.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryRepository.h"
#include "storage/Schema.h"

#include <chrono>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace {

class ScopedTempDir {
public:
    ScopedTempDir()
        : path_(CreateUniquePath()) {
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    const std::filesystem::path& Path() const {
        return path_;
    }

private:
    static std::filesystem::path CreateUniquePath() {
        const auto base = std::filesystem::temp_directory_path() / "winclipboardx-tests" / "database-file";
        std::filesystem::create_directories(base);

        const auto seed = static_cast<unsigned long long>(
            std::chrono::steady_clock::now().time_since_epoch().count());

        for (unsigned long long attempt = 0; attempt < 256; ++attempt) {
            auto candidate = base / ("case-" + std::to_string(seed + attempt));
            if (!std::filesystem::exists(candidate)) {
                return candidate;
            }
        }

        throw std::runtime_error("Failed to allocate a unique temporary directory for database file tests");
    }

    std::filesystem::path path_;
};

bool TableExists(const winclipboardx::Database& db, const wchar_t* tableName) {
    auto statement = db.Prepare(
        L"SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND name = ?1");
    statement.Bind(1, std::wstring(tableName));
    if (!statement.Step()) {
        return false;
    }
    return statement.ColumnInt(0) == 1;
}

bool VirtualTableExists(const winclipboardx::Database& db, const wchar_t* tableName) {
    auto statement = db.Prepare(
        L"SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND name = ?1 AND sql LIKE '%VIRTUAL TABLE%'");
    statement.Bind(1, std::wstring(tableName));
    if (!statement.Step()) {
        return false;
    }
    return statement.ColumnInt(0) == 1;
}

bool ColumnExists(const winclipboardx::Database& db, const wchar_t* tableName, const wchar_t* columnName) {
    const auto sql = std::wstring(L"PRAGMA table_info(") + tableName + L")";
    auto statement = db.Prepare(sql);
    while (statement.Step()) {
        if (statement.ColumnText(1) == columnName) {
            return true;
        }
    }
    return false;
}

std::wstring ReadPragmaText(const winclipboardx::Database& db, const wchar_t* pragmaName) {
    const auto sql = std::wstring(L"PRAGMA ") + pragmaName;
    auto statement = db.Prepare(sql);
    if (!statement.Step()) {
        return L"";
    }
    return statement.ColumnText(0);
}

}  // namespace

TEST_CASE("BLOB binding copies binary parameters and preserves empty values") {
    auto db = winclipboardx::Database::OpenInMemory();
    auto statement = db->Prepare(L"SELECT typeof(?1), ?1, length(?1)");
    const std::string bytes("\0\xff\x80\0Z", 5);
    auto source = bytes;
    statement.BindBlob(1, source);
    source.assign(bytes.size(), 'x');
    REQUIRE(statement.Step());
    CHECK(statement.ColumnText(0) == L"blob");
    CHECK(bool(statement.ColumnBlob(1) == bytes));
    CHECK(statement.ColumnInt(2) == 5);
    statement.Reset();
    statement.BindBlob(1, {});
    REQUIRE(statement.Step());
    CHECK(statement.ColumnText(0) == L"blob");
    CHECK(statement.ColumnBlob(1).empty());
    CHECK(statement.ColumnInt(2) == 0);
    statement.Reset();
    REQUIRE(statement.Step());
    CHECK(statement.ColumnText(0) == L"null");
    statement.Reset();
    CHECK_THROWS_AS(statement.BindBlob(2, bytes), std::runtime_error);
}

TEST_CASE("uncached history full previews match native SQLite columns") {
    using namespace winclipboardx;
    static_assert(sizeof(wchar_t) == 2, "preview fixtures use UTF-16 code units");
    struct Encoding { const char* pragma; const wchar_t* name; int width; const wchar_t* unit; const wchar_t* bad; const wchar_t* bom; const wchar_t* reverseBom; };
    const Encoding encodings[] = {
        {"PRAGMA encoding='UTF-8'", L"UTF-8", 1, L"61", L"FF61", L"EFBBBF", L"EFBFBE"},
        {"PRAGMA encoding='UTF-16le'", L"UTF-16le", 2, L"6100", L"00D86100", L"FFFE", L"FEFF"},
        {"PRAGMA encoding='UTF-16be'", L"UTF-16be", 2, L"0061", L"D8000061", L"FEFF", L"FFFE"}};
    for (const auto& enc : encodings) {
        INFO("encoding=" << std::string(enc.pragma));
        auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
        db->Execute(enc.pragma);
        test::CreateLegacyV5Fixture(*db);
        REQUIRE((ReadPragmaText(*db, L"encoding") == enc.name));
        std::wstring body(1024 * 1024 / enc.width + 16, L'x');
        // Split surrogate pairs, NULs and CRLF around plausible byte-chunk boundaries.
        for (size_t boundary : {4096u, 8192u, 16384u, 32768u, 65536u, 262144u, 524288u, 1048576u}) {
            const auto p = boundary / sizeof(wchar_t);
            body[p - 1] = static_cast<wchar_t>(0xd83d); body[p] = static_cast<wchar_t>(0xde00); body[p + 1] = L'\0';
        }
        body[31] = static_cast<wchar_t>(0xd83d); body[32] = static_cast<wchar_t>(0xde00);
        body[35] = 0x8000; body[36] = 0x4000; body[37] = 0x1000; body[38] = 0x0800; // OR is 0xD800, all units valid.
        body[131072 / 2 - 1] = L'\r'; body[131072 / 2] = L'\n';
        body[196608 / 2 - 1] = L'\0'; body[196608 / 2] = L'Z';
        body.replace(body.size() - 8, 8, L"TAIL-END");
        auto insert = db->Prepare(L"INSERT INTO history_items(id,item_kind,text_content,dedup_key,order_rank,created_at,updated_at) "
                                  L"VALUES(?,?,?,'fixture',0,0,0)");
        const auto add = [&](int id, const wchar_t* kind, const std::wstring& text) {
            insert.Bind(1, id); insert.Bind(2, std::wstring(kind)); insert.Bind(3, text); insert.Execute(); insert.Reset();
        };
        add(1, L"text", body);
        add(2, L"text", std::wstring(65536 / enc.width, L'e'));
        add(3, L"text", std::wstring(65536 / enc.width + 1, L'o'));
        add(4, L"text", L""); add(5, L"image", body); add(6, L"legacy", body); add(7, L"text", body);
        for (int id = 8; id <= 12; ++id) add(id, L"text", L"");
        db->Execute("UPDATE history_items SET text_content=NULL WHERE id=4");
        db->Execute("UPDATE history_items SET text_content=CAST(text_content AS BLOB) WHERE id=7");
        // SQLite can round an odd UTF-16 TEXT expression down; this additional storage class is genuinely odd on all builds.
        db->Execute("INSERT INTO history_items(id,item_kind,text_content,dedup_key,order_rank,created_at,updated_at) "
                    "VALUES(14,'text',zeroblob(65537),'fixture',0,0,0)");
        CHECK(db->HistoryTextByteCount(14) == 65537);
        auto noncharacter = std::wstring(35000, L'z'); noncharacter[63] = 0xffff;
        add(15, L"text", noncharacter);
        std::wstring hex;
        for (int i = 0; i < 65536 / enc.width; ++i) hex += enc.unit;
        const auto setRaw = [&](int id, const std::wstring& bytes) {
            // Concatenation produces TEXT without CAST's BOM handling. Check the physical length below:
            // the system SQLite may still discard a trailing odd UTF-16 byte.
            auto update = db->Prepare(L"UPDATE history_items SET text_content=x'" + bytes + L"' || x'' WHERE id=?");
            update.Bind(1, id); update.Execute();
        };
        setRaw(8, hex + L"FF"); setRaw(9, hex + enc.bad);
        setRaw(10, std::wstring(enc.bom) + hex); setRaw(11, std::wstring(enc.reverseBom) + hex);

        for (int id : {1, 2, 3, 7, 8, 9, 10, 11}) {
            INFO("fixture id=" << id);
            auto meta = db->Prepare(L"SELECT typeof(text_content),length(CAST(text_content AS BLOB)),"
                L"hex(substr(CAST(text_content AS BLOB),1,3)),hex(substr(CAST(text_content AS BLOB),-4)) "
                L"FROM history_items WHERE id=?");
            meta.Bind(1, id); REQUIRE(meta.Step());
            CHECK((meta.ColumnText(0) == (id == 7 ? L"blob" : L"text")));
            const auto stored = db->HistoryTextByteCount(id);
            REQUIRE(stored);
            const auto bytes = *stored; // CAST to BLOB can remove a UTF-16 BOM; this is the actual stored size.
            if (id == 1) { CHECK(bytes >= 1024 * 1024); CHECK(bytes < 1024 * 1024 + 128); }
            if (id == 2) CHECK(bytes == 65536);
            if (id == 3) CHECK(bytes == 65536 + enc.width);
            if (id == 7 || id >= 9) CHECK(bytes > 65536);
            if (id == 8) {
                CHECK((bytes == 65537 || (enc.width == 2 && bytes == 65536)));
                if (meta.ColumnInt64(1) == 65537) {
                    const auto tail = meta.ColumnText(3);
                    CHECK((tail.size() == 8 && tail.compare(6, 2, L"FF") == 0));
                }
            }
            if (id == 9) { const std::wstring bad(enc.bad), tail = meta.ColumnText(3);
                CHECK((tail.size() >= bad.size() && tail.compare(tail.size() - bad.size(), bad.size(), bad) == 0)); }
            if (id == 10 || id == 11) {
                const std::wstring bom(id == 10 ? enc.bom : enc.reverseBom);
                CHECK(bytes == 65536 + static_cast<int>(bom.size() / 2));
                if (meta.ColumnInt64(1) == bytes) CHECK((meta.ColumnText(2).compare(0, bom.size(), bom) == 0));
                else CHECK((enc.width == 2 && meta.ColumnInt64(1) == bytes - 2));
            }
        }
        for (int id = 1; id <= 15; ++id) { // id 13 is absent; 14 is an odd-length BLOB.
            INFO("id=" << id);
            std::optional<std::wstring> expected;
            {
                auto row = db->Prepare(L"SELECT item_kind,COALESCE(text_content,'') FROM history_items WHERE id=?");
                row.Bind(1, id);
                if (row.Step() && ItemKindFromStorage(row.ColumnText(0)) == ItemKind::Text) expected = row.ColumnText(1);
            }
            if (id == 1 || id == 6) { REQUIRE(expected); CHECK(static_cast<bool>(*expected == body)); }
            if (id == 4 || id == 12) { REQUIRE(expected); CHECK(expected->empty()); }
            if (id == 5 || id == 13) CHECK_FALSE(expected.has_value());
            const auto direct = HistoryRepository(*db).ReadPreviewText(id);
            HistoryPreviewReadTimings timings;
            const auto shared = HistoryRepository(*db).LoadSharedPreviewText(id, &timings);
            const bool incremental = std::wstring_view(enc.name) == L"UTF-16le" && (id == 1 || id == 3);
            CHECK((timings.path == (incremental ? HistoryPreviewReadTimings::Path::IncrementalUtf16le
                                               : HistoryPreviewReadTimings::Path::Column)));
            const bool directMatches = direct.has_value() == expected.has_value() && (!expected || *direct == *expected);
            const bool sharedMatches = static_cast<bool>(shared) == expected.has_value() && (!expected || *shared == *expected);
            CHECK(directMatches); CHECK(sharedMatches); // Compare booleans so failures never print the body.
        }
    }
}

TEST_CASE("uncached incremental history preview cancels between chunks and stays on one WAL snapshot") {
    using namespace winclipboardx;
    ScopedTempDir temp;
    const auto path = (temp.Path() / L"chunked-preview.db").wstring();
    auto writer = Database::OpenFile(path, {DatabaseOpenMode::ReadWriteCreate, false});
    writer->Execute("PRAGMA encoding='UTF-16le'");
    test::CreateLegacyV5Fixture(*writer);
    writer->Execute("PRAGMA journal_mode=WAL");
    writer->Execute("INSERT INTO history_items(id,item_kind,text_content,dedup_key,order_rank,created_at,updated_at) "
        "VALUES(1,'text',printf('%01100000d',1),'fixture',1,1,1)");
    auto reader = Database::OpenFile(path, {DatabaseOpenMode::ReadOnly, false});
    HistoryRepository repository(*reader);
    using Clock = HistoryPreviewReadTimings::Clock;
    for (bool cancel : {true, false}) {
        auto snapshot = reader->Prepare(L"SELECT EXISTS(SELECT 1 FROM main.sqlite_master)");
        REQUIRE(snapshot.Step());
        Clock::time_point started{};
        int checks = 0;
        reader->SetCancellationCheck([&] {
            if (started == Clock::time_point{} || ++checks != 2) return false;
            if (!cancel) writer->Execute("UPDATE history_items SET text_content=printf('%01100000d',2) WHERE id=1");
            return cancel;
        });
        if (cancel) {
            CHECK_THROWS_AS(reader->TryReadLargeHistoryText(1, &started), std::runtime_error);
        } else {
            const auto old = reader->TryReadLargeHistoryText(1, &started);
            REQUIRE(old);
            CHECK(old->size() == 1100000);
            CHECK(old->back() == L'1');
        }
        reader->SetCancellationCheck({});
        CHECK(checks >= 2);
    }
    HistoryPreviewReadTimings timings;
    const auto current = repository.LoadSharedPreviewText(1, &timings);
    REQUIRE(current);
    CHECK(timings.path == HistoryPreviewReadTimings::Path::IncrementalUtf16le);
    CHECK(current->size() == 1100000);
    CHECK(current->back() == L'2');
    CHECK(repository.LoadSharedPreviewText(1, &timings) == current);
    CHECK(timings.path == HistoryPreviewReadTimings::Path::Reused);
}

TEST_CASE("uncached side frame preview cancels, retries and stays on one WAL snapshot") {
    using namespace winclipboardx;
    using Path = HistoryPreviewReadTimings::Path;
    ScopedTempDir temp;
    const auto path = (temp.Path() / L"side-preview.db").wstring();
    auto writer = Database::OpenFile(path);
    writer->Execute("PRAGMA journal_mode=WAL");
    std::wstring body(400000, L'x');
    // Fill several input slices as well as several decoded chunks.
    unsigned state = 123;
    for (auto& c : body) {
        state = state * 1664525u + 1013904223u;
        c = static_cast<wchar_t>(0x400 + (state >> 20));
    }
    body.front() = 0xfeff;
    body.replace(65535, 2, L"\U0001f600"); // Surrogate pair split across two decoder outputs.
    body[131071] = L'\0';
    body.append(L"\r\nend");
    const auto replace = [&](const std::wstring& text) {
        auto update = writer->Prepare(L"UPDATE history_items SET text_content=? WHERE id=1");
        update.Bind(1, text);
        update.Execute();
    };
    writer->Execute("INSERT INTO history_items(id,item_kind,text_content,dedup_key,order_rank,created_at,updated_at) "
                    "VALUES(1,'text','start','fixture',1,1,1)");
    replace(body);
    auto reader = Database::OpenFile(path, {DatabaseOpenMode::ReadOnly, false});
    {
        auto frame = reader->OpenHistoryFrame(1);
        REQUIRE(frame);
        REQUIRE(frame->Size() > 2 * 256 * 1024);
        const std::string first(frame->Next());
        REQUIRE(!frame->Next().empty());
        frame->Rewind();
        CHECK(bool(frame->Next() == first));
        frame->Rewind();
        size_t received = 0;
        while (const auto length = frame->Next().size()) {
            REQUIRE(length <= 256 * 1024);
            received += length;
            REQUIRE(received <= static_cast<size_t>(frame->Size()));
        }
        CHECK(received == static_cast<size_t>(frame->Size()));
        CHECK(frame->Next().empty());
    }
    HistoryRepository repository(*reader);
    HistoryPreviewReadTimings timings;
    int checks = 0;
    reader->SetCancellationCheck([&] { return ++checks == 5; });
    CHECK_THROWS_WITH(repository.LoadSharedPreviewText(1), "History preview read cancelled");
    reader->SetCancellationCheck({});
    CHECK(checks == 5);

    auto changed = body;
    changed.back() = L'!';
    checks = 0;
    reader->SetCancellationCheck([&] {
        if (++checks == 5) replace(changed);
        return false;
    });
    const auto before = repository.LoadSharedPreviewText(1, &timings);
    reader->SetCancellationCheck({});
    REQUIRE(checks > 5);
    REQUIRE(before);
    CHECK(timings.path == Path::SideFrame);
    CHECK(bool(*before == body));
    const auto current = repository.LoadSharedPreviewText(1, &timings);
    REQUIRE(current);
    CHECK(timings.path == Path::SideFrame);
    CHECK(bool(*current == changed));
    CHECK(repository.ReadPreviewText(1) == changed);
    CHECK(repository.LoadSharedPreviewText(1, &timings) == current);
    CHECK(timings.path == Path::Reused);
    replace(std::wstring(2048, L'y'));
    CHECK_FALSE(reader->OpenHistoryFrame(1));
    const auto small = repository.LoadSharedPreviewText(1, &timings);
    REQUIRE(small);
    CHECK(timings.path == Path::Column);
    CHECK(bool(*small == std::wstring(2048, L'y')));

    // The first visible page uses the same incremental input, but a deep hit
    // must complete instead of being abandoned like a speculative hint.
    body.replace(30, 5, L"Needy");
    body.replace(70000, 6, L"Needle");
    replace(body);
    writer->Execute("UPDATE history_items SET search_terms='needle' WHERE id=1");
    HistoryPageTimings pageTiming;
    HistoryRepository pages(*reader, &pageTiming);
    bool moved = false;
    SUBCASE("no previous projection") {}
    SUBCASE("new word moves the hit beyond the cached prefix") {
        moved = true;
        const auto prefix = pages.ListPage(0, 1, L"need", {}, 512);
        REQUIRE(prefix.size() == 1);
        CHECK(prefix.front().searchPreview.find(L"Needy") != std::wstring::npos);
        CHECK(pageTiming.sparse.sharedFrameRows == 1);
    }
    REQUIRE(pages.ListPage(0, 0, L"needle", {}, 512).totalCount == 1);
    const auto page = [&] { return pages.ListPage(0, 1, L"needle", {}, 512); };
    checks = 0;
    reader->SetCancellationCheck([&] { return ++checks == 4; });
    CHECK_THROWS_WITH(page(), "History page read cancelled");
    reader->SetCancellationCheck({});
    CHECK(pageTiming.sparse.sharedFrameRows == 0);
    if (moved) {
        const auto original = pages.ListPage(0, 1, L"need", {}, 512);
        REQUIRE(original.size() == 1);
        CHECK(original.front().searchPreview.find(L"Needy") != std::wstring::npos);
        CHECK(pageTiming.sparse.reusedFrameExcerpts == 1);
        REQUIRE(pages.ListPage(0, 0, L"needle", {}, 512).totalCount == 1);
    }
    checks = 0;
    reader->SetCancellationCheck([&] {
        if (++checks == 4) replace(L"new Needle");
        return false;
    });
    const auto retried = page();
    reader->SetCancellationCheck({});
    REQUIRE(retried.size() == 1);
    CHECK(pageTiming.countPath == HistoryPageTimings::CountPath::ExactCache);
    CHECK(pageTiming.sparse.sharedFrameRows == 1);
    CHECK(pageTiming.sparse.reusedFrameExcerpts == 0);
    CHECK(bool(retried.front().textContent == body.substr(0, 512)));
    CHECK(retried.front().searchPreview.find(L"Needle") != std::wstring::npos);
    const auto newer = page();
    REQUIRE(newer.size() == 1);
    CHECK(pageTiming.countPath == HistoryPageTimings::CountPath::Full);
    CHECK(newer.front().textContent == L"new Needle");
    CHECK(newer.front().searchPreview == L"new Needle");
}

TEST_CASE("preview text reads match full records for history and favorites") {
    using namespace winclipboardx;
    ScopedTempDir tempDir;
    const auto path = (tempDir.Path() / "preview.db").wstring();
    std::wstring body(8192, L'x');
    body += L"\u4e2d\U0001f600";
    body.push_back(L'\0');
    body += L"tail";
    {
        auto db = Database::OpenFile(path);
        auto insert = db->Prepare(L"INSERT INTO history_items(id,item_kind,text_content,dedup_key,order_rank,created_at,updated_at) "
            L"VALUES(1,'legacy',?1,'a',0,0,0),(2,'text',NULL,'b',0,0,0),(3,'image',?1,'c',0,0,0)");
        insert.Bind(1, body);
        insert.Execute();
        db->Execute("INSERT INTO favorites(id,title,item_kind,text_content,order_rank,created_at,updated_at) "
            "SELECT CAST(id AS TEXT),'',item_kind,text_content,0,0,0 FROM history_items");
    }
    const auto loader = CreateInspectionPageLoader(path);
    const auto check = [&](const auto& id, const std::optional<std::wstring>& expected) {
        CHECK((loader->LoadPreviewText(id) == expected));
        CHECK((loader->ClipboardPageLoader::LoadPreviewText(id) == expected));
    };
    check(1LL, body);         check(L"1", body);
    check(2LL, std::wstring{}); check(L"2", std::wstring{});
    check(3LL, std::nullopt); check(L"3", std::nullopt);
    check(4LL, std::nullopt); check(L"4", std::nullopt);
}

TEST_CASE("favorite preview matches full records for packed bodies and legacy raw columns") {
    using namespace winclipboardx;
    struct Encoding { const char* pragma; const wchar_t* name; };
    for (const auto enc : {Encoding{"PRAGMA encoding='UTF-8'", L"UTF-8"},
                           Encoding{"PRAGMA encoding='UTF-16le'", L"UTF-16le"},
                           Encoding{"PRAGMA encoding='UTF-16be'", L"UTF-16be"}}) {
        CAPTURE(enc.pragma);
        ScopedTempDir temp;
        const auto path = (temp.Path() / L"favorite-preview.db").wstring();
        auto writer = Database::OpenFile(path, {DatabaseOpenMode::ReadWriteCreate, false});
        writer->Execute(enc.pragma);
        test::CreateLegacyV5Fixture(*writer);
        REQUIRE(ReadPragmaText(*writer, L"encoding") == enc.name);
        std::wstring body(150000, L'x');
        body.replace(65535, 2, L"\U0001f642");
        body[131072] = L'\0';
        body += L"\u4e2dtail";
        {
            auto insert = writer->Prepare(
                L"INSERT INTO favorites(id,title,item_kind,text_content,order_rank,created_at,updated_at) VALUES"
                L"('long','title','text',?1,0,0,0),('bom','title','text',?2,0,0,0),"
                L"('short','title','legacy','short',0,0,0),('null','title','text',NULL,0,0,0),"
                L"('image','title','image',NULL,0,0,0)");
            insert.Bind(1, body);
            insert.Bind(2, L"\ufeff" + body);
            insert.Execute();
        }
        const auto compare = [&] {
            const auto loader = CreateBackgroundPageLoader(path);
            for (const std::wstring id : {L"long", L"bom", L"short", L"null", L"image", L"missing"}) {
                // The base implementation still reads the full record through wc_unpack.
                const auto expected = loader->ClipboardPageLoader::LoadPreviewText(id);
                CHECK(bool(loader->LoadPreviewText(id) == expected));
            }
            CHECK(bool(loader->LoadPreviewText(L"long") == body));
            CHECK(bool(loader->LoadPreviewText(L"null") == std::wstring{}));
            CHECK_FALSE(loader->LoadPreviewText(L"image").has_value());
            CHECK_FALSE(loader->LoadPreviewText(L"missing").has_value());
        };
        compare(); // v5 has no text_z column.
        test::MigrateV5FixtureToV6(*writer);
        compare();
        // A raw BLOB containing a perfectly valid frame must stay on ColumnText.
        writer->Execute("UPDATE favorites SET text_content=(SELECT text_z FROM favorites WHERE id='long') "
                        "WHERE id='short'");
        {
            auto raw = writer->Prepare(L"SELECT typeof(text_content)='blob' AND text_z IS NULL FROM favorites WHERE id='short'");
            REQUIRE(raw.Step());
            REQUIRE(raw.ColumnInt(0) == 1);
        }
        compare();
    }
}

TEST_CASE("favorite preview pins one snapshot and discards cancelled, deleted and corrupt bodies") {
    using namespace winclipboardx;
    ScopedTempDir temp;
    const auto path = (temp.Path() / L"favorite-wal.db").wstring();
    auto writer = Database::OpenFile(path);
    REQUIRE(ReadPragmaText(*writer, L"journal_mode") == L"wal");
    const std::wstring id = L"selected";
    const std::wstring original(150000, L'a');
    auto changed = original;
    changed.back() = L'b';
    FavoritesRepository favorites(*writer);
    favorites.InsertText(id, L"title", L"", original, L"", 1);
    const auto reader = CreateBackgroundPageLoader(path);
    REQUIRE(bool(reader->LoadPreviewText(id) == original));
    bool committed = false;
    reader->SetCancellationCheck([&] {
        if (!committed) committed = favorites.UpdateTitleAndNote(id, L"title", L"", changed);
        return false;
    });
    const auto pinned = reader->LoadPreviewText(id);
    reader->SetCancellationCheck({});
    REQUIRE(committed);
    CHECK(bool(pinned == original));
    for (const int cancelAt : {1, 3}) {
        int polls = 0;
        reader->SetCancellationCheck([&] { return ++polls >= cancelAt; });
        CHECK_THROWS_AS(reader->LoadPreviewText(id), std::runtime_error);
        reader->SetCancellationCheck({});
        CHECK(bool(reader->LoadPreviewText(id) == changed));
    }
    writer->Execute("UPDATE favorites SET text_z=X'01' WHERE id='selected' AND text_content IS NULL");
    CHECK_THROWS_AS(reader->LoadPreviewText(id), std::runtime_error);
    writer->Execute("UPDATE favorites SET item_kind='image' WHERE id='selected'");
    CHECK_THROWS_AS(reader->LoadPreviewText(id), std::runtime_error);
    REQUIRE(favorites.DeleteById(id));
    CHECK_FALSE(reader->LoadPreviewText(id).has_value());
}

TEST_CASE("history preview reuses only a live full body from the same committed snapshot") {
    using namespace winclipboardx;
    ScopedTempDir temp;
    const auto path = (temp.Path() / "weak-preview.db").wstring();
    auto writer = Database::OpenFile(path);
    writer->Execute("PRAGMA journal_mode=WAL");
    std::wstring original(65536, L'x');
    original.append(L"\u4e2d\U0001f600").push_back(L'\0');
    original += L"after NUL";
    auto changed = original;
    changed.back() = L'!'; // Same length, same ID and same timestamps.
    auto insert = writer->Prepare(L"INSERT INTO history_items(id,item_kind,text_content,dedup_key,order_rank,created_at,updated_at) "
        L"VALUES(1,'text',?1,'a',0,0,0),(2,'legacy',?1,'b',0,0,0),(3,'text',NULL,'c',0,0,0)");
    insert.Bind(1, original);
    insert.Execute();
    auto reader = CreateBackgroundPageLoader(path);
    auto load = [&](long long id) { return reader->LoadSharedHistoryPreviewText(id); };
    auto a = load(1);
    REQUIRE(a);
    CHECK(*a == original);
    CHECK(load(1) == a);
    auto b = load(2);
    REQUIRE(b);
    CHECK(b != a);
    CHECK(*b == original);
    CHECK(load(2) == b);
    auto again = load(1);
    REQUIRE(again);
    CHECK(again != a); // One entry, not a history of selections.
    std::weak_ptr<const std::wstring> released = again;
    again.reset();
    CHECK(released.expired());
    const auto held = load(1);
    REQUIRE(held);
    writer->Execute("BEGIN");
    auto update = writer->Prepare(L"UPDATE history_items SET text_content=?1 WHERE id=1");
    update.Bind(1, changed);
    update.Execute();
    CHECK(load(1) == held); // The uncommitted write is invisible to the reader.
    bool committed = false;
    reader->SetCancellationCheck([&] {
        if (!committed) { writer->Execute("COMMIT"); committed = true; }
        return false;
    });
    const auto pinned = load(1);
    reader->SetCancellationCheck({});
    REQUIRE(committed);
    CHECK(pinned == held); // The read cursor was pinned before the callback committed.
    const auto fresh = load(1);
    REQUIRE(fresh);
    CHECK(fresh != held);
    CHECK(*fresh == changed);
    CHECK(*held == original);
    reader->SetCancellationCheck([] { return true; });
    CHECK_THROWS(load(1)); // Even a hit observes cancellation.
    reader->SetCancellationCheck({});
    CHECK(load(1) == fresh);
    writer->Execute("UPDATE history_items SET item_kind='image' WHERE id=1");
    CHECK_FALSE(load(1));
    writer->Execute("DELETE FROM history_items WHERE id=2");
    CHECK_FALSE(load(2));
    const auto empty = load(3);
    REQUIRE(empty);
    CHECK(empty->empty());
}

TEST_CASE("history preview excludes transactional values and small bodies from reuse") {
    using namespace winclipboardx;
    auto db = Database::OpenInMemory();
    db->Execute("INSERT INTO history_items(id,item_kind,text_content,dedup_key,order_rank,created_at,updated_at) "
        "VALUES(1,'text',printf('%032769d',1),'one',0,0,0),(2,'text',printf('%032768d',2),'two',0,0,0)");
    HistoryRepository history(*db);
    const auto small = history.LoadSharedPreviewText(2);
    REQUIRE(small);
    CHECK(small->size() * sizeof(wchar_t) == 64 * 1024);
    CHECK(history.LoadSharedPreviewText(2) != small);
    const auto original = history.LoadSharedPreviewText(1);
    REQUIRE(original);
    CHECK(history.LoadSharedPreviewText(1) == original);
    db->Execute("BEGIN");
    db->Execute("UPDATE history_items SET text_content=printf('%032769d',3) WHERE id=1");
    auto inTransaction = history.LoadSharedPreviewText(1);
    REQUIRE(inTransaction);
    CHECK(inTransaction->back() == L'3');
    CHECK(history.LoadSharedPreviewText(1) != inTransaction);
    db->Execute("ROLLBACK");
    const auto restored = history.LoadSharedPreviewText(1);
    REQUIRE(restored);
    CHECK(*restored == *original);
    CHECK(restored != inTransaction);
    db->Execute("UPDATE history_items SET text_content=printf('%032769d',4) WHERE id=1");
    const auto rewritten = history.LoadSharedPreviewText(1);
    REQUIRE(rewritten);
    CHECK(rewritten->back() == L'4');
    CHECK(rewritten != restored);
}

TEST_CASE("history preview cannot cross a replaced database handle") {
    using namespace winclipboardx;
    auto first = Database::OpenInMemory();
    auto second = Database::OpenInMemory();
    for (auto* db : {first.get(), second.get()}) {
        db->Execute("INSERT INTO history_items(id,item_kind,text_content,dedup_key,order_rank,created_at,updated_at) "
                    "VALUES(1,'text',printf('%040000d',0),'same id',1,1,1)");
    }
    first->Execute("UPDATE history_items SET text_content=printf('%040000d',1) WHERE id=1");
    second->Execute("UPDATE history_items SET text_content=printf('%040000d',2) WHERE id=1");
    const auto a = first->ChangeToken(), b = second->ChangeToken();
    REQUIRE(a.dataVersion == b.dataVersion);
    REQUIRE(a.totalChanges == b.totalChanges);
    CHECK_FALSE(a == b);
    HistoryRepository history(*first);
    const auto held = history.LoadSharedPreviewText(1);
    REQUIRE(held);
    REQUIRE(held->back() == L'1');
    *first = std::move(*second);
    CHECK(first->ChangeToken() == b);
    const auto replaced = history.LoadSharedPreviewText(1);
    REQUIRE(replaced);
    CHECK(replaced != held);
    CHECK(replaced->back() == L'2');
    CHECK(history.LoadSharedPreviewText(1) == replaced);
    Database moved(std::move(*first));
    CHECK(moved.ChangeToken() == b);
}

TEST_CASE("file database opening creates parent directories and bootstraps schema") {
    ScopedTempDir tempDir;
    const auto databasePath = tempDir.Path() / "nested" / "storage" / "clipboard.db";

    CHECK_FALSE(std::filesystem::exists(databasePath.parent_path()));
    CHECK_FALSE(std::filesystem::exists(databasePath));

    auto db = winclipboardx::Database::OpenFile(databasePath.wstring());

    CHECK(std::filesystem::exists(databasePath.parent_path()));
    CHECK(std::filesystem::exists(databasePath));
    CHECK(TableExists(*db, L"history_items"));
    CHECK(TableExists(*db, L"favorites"));
    CHECK(VirtualTableExists(*db, L"history_fts"));
    CHECK(VirtualTableExists(*db, L"favorites_fts"));
    CHECK(ColumnExists(*db, L"history_items", L"legacy_content_type"));
    CHECK(ColumnExists(*db, L"history_items", L"source_app"));
    CHECK(ColumnExists(*db, L"history_items", L"imported_legacy_id"));
    CHECK(ColumnExists(*db, L"history_items", L"imported_legacy_uuid"));
    CHECK(ColumnExists(*db, L"favorites", L"source_history_id"));
    CHECK(ReadPragmaText(*db, L"journal_mode") == L"wal");
}

TEST_CASE("file database opening keeps persisted rows across reopen") {
    ScopedTempDir tempDir;
    const auto databasePath = tempDir.Path() / "persisted" / "clipboard.db";

    {
        auto db = winclipboardx::Database::OpenFile(databasePath.wstring());
        db->Execute(
            "INSERT INTO history_items ("
            "item_kind, text_content, image_rel_path, thumb_rel_path, dedup_key, "
            "is_pinned, paste_count, order_rank, created_at, updated_at"
            ") VALUES ("
            "'text', 'alpha', NULL, NULL, 'dedup-alpha', 0, 0, 100, 100, 100"
            ")");
    }

    auto reopened = winclipboardx::Database::OpenFile(databasePath.wstring());
    auto statement = reopened->Prepare(
        L"SELECT text_content FROM history_items WHERE dedup_key = ?1");
    statement.Bind(1, std::wstring(L"dedup-alpha"));

    REQUIRE(statement.Step());
    CHECK(statement.ColumnText(0) == L"alpha");
    CHECK_FALSE(statement.Step());
}

TEST_CASE("file database opening migrates legacy schema to the current storage contract") {
    ScopedTempDir tempDir;
    const auto databasePath = tempDir.Path() / "legacy" / "clipboard.db";

    {
        auto db = winclipboardx::Database::OpenFile(databasePath.wstring(), {winclipboardx::DatabaseOpenMode::ReadWriteCreate, false});
        winclipboardx::test::CreateLegacyV5Fixture(*db);
        db->Execute("PRAGMA user_version=0");
        db->Execute("DROP TRIGGER IF EXISTS history_items_ai");
        db->Execute("DROP TRIGGER IF EXISTS history_items_ad");
        db->Execute("DROP TRIGGER IF EXISTS history_items_au");
        db->Execute("DROP TRIGGER IF EXISTS favorites_ai");
        db->Execute("DROP TRIGGER IF EXISTS favorites_ad");
        db->Execute("DROP TRIGGER IF EXISTS favorites_au");
        db->Execute("DROP TABLE IF EXISTS history_fts");
        db->Execute("DROP TABLE IF EXISTS favorites_fts");
        db->Execute("DROP INDEX IF EXISTS idx_history_items_order");
        db->Execute("DROP INDEX IF EXISTS idx_favorites_order");
        db->Execute("DROP TABLE IF EXISTS history_items");
        db->Execute("DROP TABLE IF EXISTS favorites");

        db->Execute(
            "CREATE TABLE history_items ("
            "id INTEGER PRIMARY KEY,"
            "item_kind TEXT NOT NULL,"
            "text_content TEXT,"
            "image_rel_path TEXT,"
            "thumb_rel_path TEXT,"
            "dedup_key TEXT NOT NULL,"
            "is_pinned INTEGER NOT NULL DEFAULT 0,"
            "paste_count INTEGER NOT NULL DEFAULT 0,"
            "order_rank INTEGER NOT NULL,"
            "created_at INTEGER NOT NULL,"
            "updated_at INTEGER NOT NULL"
            ")");
        db->Execute(
            "CREATE TABLE favorites ("
            "id TEXT PRIMARY KEY,"
            "title TEXT NOT NULL,"
            "note TEXT NOT NULL DEFAULT '',"
            "item_kind TEXT NOT NULL,"
            "text_content TEXT,"
            "image_rel_path TEXT,"
            "thumb_rel_path TEXT,"
            "group_name TEXT NOT NULL DEFAULT '全部',"
            "order_rank INTEGER NOT NULL,"
            "paste_count INTEGER NOT NULL DEFAULT 0,"
            "created_at INTEGER NOT NULL,"
            "updated_at INTEGER NOT NULL"
            ")");
        db->Execute(
            "CREATE INDEX idx_history_items_order "
            "ON history_items(order_rank DESC, updated_at DESC)");
        db->Execute(
            "CREATE INDEX idx_favorites_order "
            "ON favorites(order_rank DESC, updated_at DESC)");
        db->Execute(
            "INSERT INTO history_items ("
            "item_kind, text_content, image_rel_path, thumb_rel_path, dedup_key, "
            "is_pinned, paste_count, order_rank, created_at, updated_at"
            ") VALUES ("
            "'text', 'legacy alpha', NULL, NULL, 'legacy-alpha', 0, 0, 100, 100, 100"
            ")");
        db->Execute(
            "INSERT INTO favorites ("
            "id, title, note, item_kind, text_content, image_rel_path, thumb_rel_path, "
            "group_name, order_rank, paste_count, created_at, updated_at"
            ") VALUES ("
            "'fav-legacy', 'Legacy favorite', '', 'text', 'legacy note', NULL, NULL, "
            "'全部', 200, 0, 200, 200"
            ")");
    }

    auto migrated = winclipboardx::Database::OpenFile(databasePath.wstring());

    CHECK(TableExists(*migrated, L"history_items"));
    CHECK(TableExists(*migrated, L"favorites"));
    CHECK(VirtualTableExists(*migrated, L"history_fts"));
    CHECK(VirtualTableExists(*migrated, L"favorites_fts"));
    CHECK(ColumnExists(*migrated, L"history_items", L"legacy_content_type"));
    CHECK(ColumnExists(*migrated, L"history_items", L"source_app"));
    CHECK(ColumnExists(*migrated, L"history_items", L"imported_legacy_id"));
    CHECK(ColumnExists(*migrated, L"history_items", L"imported_legacy_uuid"));
    CHECK(ColumnExists(*migrated, L"favorites", L"source_history_id"));
    CHECK(ColumnExists(*migrated, L"favorites", L"fts_id"));
    CHECK(ReadPragmaText(*migrated, L"journal_mode") == L"wal");

    winclipboardx::HistoryRepository history(*migrated);
    const auto historyPage = history.ListPage(0, 10, L"legacy");
    REQUIRE(historyPage.size() == 1);
    CHECK(historyPage.front().textContent == L"legacy alpha");

    winclipboardx::FavoritesRepository favorites(*migrated);
    const auto favoritesPage = favorites.SearchPage(0, 10, L"legacy");
    REQUIRE(favoritesPage.size() == 1);
    CHECK(favoritesPage.front().id == L"fav-legacy");
}

TEST_CASE("incremental database backups preserve all pages and can be reopened read only") {
    ScopedTempDir tempDir;
    auto source = winclipboardx::Database::OpenInMemory();
    source->Execute(
        "WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<1000) "
        "INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'text',printf('%08000d',x),'fixture','fixture',x,x,x FROM n");
    const auto path = tempDir.Path() / "incremental-backup.db";
    source->BackupToFile(path.wstring());
    {
        auto restored = winclipboardx::Database::OpenFile(
            path.wstring(), {winclipboardx::DatabaseOpenMode::ReadOnly, false});
        // Compare the logical contents: a compressible body need not occupy text_content.
        auto totals = restored->Prepare(L"SELECT COUNT(*),SUM(length(CASE WHEN text_z IS NULL THEN text_content "
            L"ELSE wc_unpack(CASE WHEN length(text_z)=0 THEN (SELECT frame FROM history_bodies WHERE doc=history_items.id) "
            L"ELSE text_z END) END)) FROM history_items");
        REQUIRE(totals.Step());
        CHECK(totals.ColumnInt(0) == 1000);
        CHECK(totals.ColumnInt64(1) == 8000000);
        auto check = restored->Prepare(L"PRAGMA integrity_check");
        REQUIRE(check.Step());
        CHECK(check.ColumnText(0) == L"ok");
    }
    // All backup and read handles have been released; the file is replaceable.
    CHECK(std::filesystem::remove(path));
}

TEST_CASE("database backups can cancel lock retries and retry with a clean connection") {
    ScopedTempDir tempDir;
    auto source = winclipboardx::Database::OpenInMemory();
    winclipboardx::HistoryRepository history(*source);
    history.InsertText(L"committed", L"key", false, 1);
    source->Execute("BEGIN IMMEDIATE");
    history.InsertText(L"uncommitted", L"temporary", false, 2);
    int cancellationChecks = 0;
    source->SetCancellationCheck([&] { return ++cancellationChecks >= 3; });
    const auto path = tempDir.Path() / "cancelled-backup.db";
    CHECK_THROWS_AS(source->BackupToFile(path.wstring()), std::runtime_error);
    CHECK(cancellationChecks >= 3);
    source->SetCancellationCheck({});
    source->Execute("ROLLBACK");
    CHECK_NOTHROW(source->BackupToFile(path.wstring()));
    {
        auto restored = winclipboardx::Database::OpenFile(
            path.wstring(), {winclipboardx::DatabaseOpenMode::ReadOnly, false});
        winclipboardx::HistoryRepository saved(*restored);
        const auto page = saved.ListPage(0, 10, L"");
        REQUIRE(page.size() == 1);
        CHECK(page.front().textContent == L"committed");
    }
}
