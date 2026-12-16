#include <doctest/doctest.h>

#include "app/ClipboardCaptureService.h"
#include "app/RuntimeServices.h"
#include "core/ContentFingerprint.h"
#include "core/PasteService.h"
#include "core/SearchNormalizer.h"
#include "storage/FavoritesRepository.h"
#include "storage/Schema.h"

#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

using namespace winclipboardx;

TEST_CASE("exact capture finds old text outside the recent window and preserves metadata and favorite identity") {
    auto database = Database::OpenInMemory();
    HistoryRepository history(*database);
    FavoritesRepository favorites(*database);
    const auto id = history.InsertText(L"same full body", L"legacy-key", true, 10);
    history.IncrementPasteCount(id, 15);
    database->Execute("UPDATE history_items SET legacy_content_type = 'rich_text', source_app = 'Source', "
        "imported_legacy_id = 77, imported_legacy_uuid = 'uuid77' WHERE id = 1");
    favorites.ToggleFromHistory(history, id, 20);
    const auto favoriteId = L"history-" + std::to_wstring(id);
    favorites.UpdateTitleAndNote(favoriteId, L"custom title", L"custom note", L"edited favorite", L"custom group");
    for (int index = 0; index < 130; ++index)
        history.InsertText(L"later row " + std::to_wstring(index), L"unused", true, 100 + index);
    ClipboardCaptureOptions options;
    ClipboardCaptureService capture(*database, options);
    const auto duplicate = capture.IngestText(L"same full body", 1000);
    CHECK_FALSE(duplicate.inserted);
    CHECK(duplicate.updatedExisting);
    CHECK(duplicate.replacedRecentDuplicate);
    CHECK(duplicate.historyId == id);
    const auto stored = history.GetById(id);
    REQUIRE(stored.has_value());
    CHECK(stored->pinned);
    CHECK(stored->pasteCount == 1);
    CHECK(stored->createdAt == 10);
    CHECK(stored->orderRank == 1000);
    CHECK(stored->updatedAt == 1000);
    CHECK(stored->sourceApp == L"Source");
    CHECK(stored->importedLegacyId == 77);
    CHECK(stored->importedLegacyUuid == L"uuid77");
    const auto favorite = favorites.GetById(favoriteId);
    REQUIRE(favorite.has_value());
    CHECK(favorite->sourceHistoryId == id);
    CHECK(favorite->title == L"custom title");
    CHECK(favorite->note == L"custom note");
    CHECK(favorite->textContent == L"edited favorite");
    CHECK(favorite->groupName == L"custom group");
    options.recentDuplicateWindow = 0;
    ClipboardCaptureService restarted(*database, options);
    CHECK(restarted.IngestText(L"same full body", 2000).historyId == id);
    CHECK(history.ListPage(0, 1, L"").totalCount == 131);
}

TEST_CASE("exact capture retains case whitespace line endings and differences beyond the display excerpt") {
    auto database = Database::OpenInMemory();
    ClipboardCaptureService capture(*database);
    const std::wstring prefix(600, L'x');
    const std::vector<std::wstring> values{
        L"Candy", L"CANDY", L" Candy", L"Candy ", L"Candy\nbody", L"Candy\r\nbody",
        L"Candy\nother body", L"Ｃａｎｄｙ", prefix + L"A", prefix + L"B"};
    std::vector<long long> ids;
    for (std::size_t index = 0; index < values.size(); ++index) {
        const auto result = capture.IngestText(values[index], index + 1);
        CHECK(result.inserted);
        ids.push_back(result.historyId);
    }
    for (std::size_t index = 0; index < values.size(); ++index) {
        const auto result = capture.IngestText(values[index], 100 + index);
        CHECK_FALSE(result.inserted);
        CHECK(result.updatedExisting);
        CHECK(result.historyId == ids[index]);
    }
    HistoryRepository history(*database);
    CHECK(history.ListPage(0, 1, L"").totalCount == static_cast<int>(values.size()));
}

TEST_CASE("exact capture long inserts match copied SQLite bindings in every store encoding") {
    for (const auto encoding : {"PRAGMA encoding='UTF-8'", "PRAGMA encoding='UTF-16le'", "PRAGMA encoding='UTF-16be'"}) {
        INFO(encoding);
        auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
        db->Execute(encoding);
        EnsureSchema(*db);
        ClipboardCaptureService capture(*db);
        HistoryRepository history(*db);
        const auto check = [&](size_t units, wchar_t first, wchar_t last) {
            CAPTURE(units);
            CAPTURE(static_cast<unsigned>(first));
            CAPTURE(static_cast<unsigned>(last));
            std::wstring body(units, L'a');
            for (size_t i = 31; i < units; i += 32) body[i] = L' ';
            body.front() = first;
            body.replace(65535, 2, L"\U0001f642");
            body[65540] = L'\0';
            body.back() = last;
            // The temporary owner goes away immediately after capture.
            const auto result = capture.IngestText(std::wstring(body), 10);
            REQUIRE(result.inserted);
            REQUIRE(db->IsAutocommit());

            // A normal public bind must still take a copy. Exercise the same
            // storage triggers with a separate key, including raw fallbacks.
            auto control = db->Prepare(L"INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,"
                                       L"order_rank,created_at,updated_at) VALUES('text',?1,'control',?2,10,10,10)");
            auto source = body;
            control.Bind(1, source);
            source.back() = L'!';
            control.Bind(2, SearchNormalizer::BuildIndexTerms(body));
            control.Execute();
            const auto reference = db->LastInsertRowId();
            REQUIRE(reference != result.historyId);
            auto match = db->Prepare(
                L"SELECT typeof(a.text_content)=typeof(b.text_content),"
                L"CAST(a.text_content AS BLOB) IS CAST(b.text_content AS BLOB),a.text_z IS b.text_z,"
                L"af.frame IS bf.frame,am.bits IS bm.bits,am.blocks IS bm.blocks,"
                L"a.search_terms=b.search_terms,a.dedup_key=?3,af.frame IS NOT NULL "
                L"FROM history_items a JOIN history_items b ON b.id=?2 "
                L"LEFT JOIN history_bodies af ON af.doc=a.id LEFT JOIN history_bodies bf ON bf.doc=b.id "
                L"JOIN history_body_screen am ON am.doc=a.id JOIN history_body_screen bm ON bm.doc=b.id "
                L"WHERE a.id=?1");
            match.Bind(1, result.historyId);
            match.Bind(2, reference);
            match.Bind(3, ContentFingerprint::ForText(body));
            REQUIRE(match.Step());
            for (int column = 0; column < 8; ++column) {
                CAPTURE(column);
                CHECK(match.ColumnInt(column) == 1);
            }
            const auto full = history.ReadPreviewText(result.historyId);
            REQUIRE(full);
            CHECK(bool(full == history.ReadPreviewText(reference)));
            // A native SQLite projection can normalize unusual inputs.
            if (first == L'a' && last == L'\u672b') {
                CHECK(bool(*full == body));
                CHECK(match.ColumnInt(8) == (units > 131072));
            }
        };
        check(131073, L'a', L'\u672b');
        check(131072, L'a', L'\u672b');
        check(180000, 0xfeff, L'x');
        check(180000, 0xfffe, L'y');
        check(180000, L'a', 0xd800);
    }
}

TEST_CASE("exact capture long inserts release their source on abort and rebind after rollback") {
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    db->Execute("PRAGMA encoding='UTF-16le'");
    EnsureSchema(*db);
    ClipboardCaptureService capture(*db);
    HistoryRepository history(*db);
    std::wstring original(180000, L'x');
    original[10] = L'\0';
    auto input = original;
    const auto first = capture.IngestText(input, 10);
    REQUIRE(first.inserted);
    // Force reprepare of the idle insert, then fail while its body is bound.
    db->Execute("CREATE TRIGGER reject_long BEFORE INSERT ON history_items WHEN NEW.created_at=20 "
                "BEGIN SELECT RAISE(ABORT, 'synthetic failure'); END");
    input.back() = L'y';
    REQUIRE_THROWS_AS(capture.IngestText(input, 20), std::runtime_error);
    REQUIRE(db->IsAutocommit());
    REQUIRE_FALSE(history.FindExactTextId(FingerprintedText(input)));
    const auto retry = capture.IngestText(input, 30);
    REQUIRE(retry.inserted);
    REQUIRE(retry.historyId != first.historyId);
    const auto expected = input;
    std::wstring{}.swap(input);
    const auto shortRow = capture.IngestText(L"short", 40);
    REQUIRE(shortRow.inserted);
    CHECK(bool(history.ReadPreviewText(first.historyId) == original));
    CHECK(bool(history.ReadPreviewText(retry.historyId) == expected));
    const auto repeat = capture.IngestText(expected, 50);
    CHECK(repeat.updatedExisting);
    CHECK(repeat.historyId == retry.historyId);
}

TEST_CASE("exact capture lookup respects an uncommitted pinned duplicate and caller rollback") {
    auto database = Database::OpenInMemory();
    ClipboardCaptureService capture(*database);
    HistoryRepository history(*database);
    std::wstring body(180000, L'x');
    body[512] = L'\0';
    const FingerprintedText content(body);
    const auto original = capture.IngestText(body, 10);
    REQUIRE(original.inserted);

    database->Execute("BEGIN DEFERRED");
    REQUIRE(history.FindExactTextId(content) == original.historyId);
    REQUIRE_FALSE(database->IsAutocommit());
    const auto pinned = history.InsertText(content, true, 5);
    REQUIRE(pinned != original.historyId);
    CHECK(history.FindExactTextId(content) == pinned);
    REQUIRE_FALSE(database->IsAutocommit());
    database->Execute("ROLLBACK");

    REQUIRE(history.FindExactTextId(content) == original.historyId);
    const auto repeat = capture.IngestText(body, 20);
    CHECK(repeat.updatedExisting);
    CHECK(repeat.historyId == original.historyId);
    CHECK(database->IsAutocommit());
}

TEST_CASE("disabled duplicate suppression still inserts identical full text") {
    auto database = Database::OpenInMemory();
    ClipboardCaptureOptions options;
    options.replaceRecentDuplicates = false;
    ClipboardCaptureService capture(*database, options);
    const auto first = capture.IngestText(L"exact same", 10);
    const auto second = capture.IngestText(L"exact same", 20);
    CHECK(first.inserted);
    CHECK(second.inserted);
    CHECK_FALSE(second.updatedExisting);
    CHECK(first.historyId != second.historyId);
}

TEST_CASE("duplicate refresh notifies runtime observer while retaining the history id") {
    RuntimeServicesHooks hooks;
    hooks.openDatabase = [](const std::wstring&) { return Database::OpenInMemory(); };
    hooks.startClipboardWatcher = [](ClipboardWatcher& watcher, ClipboardWatcher::Callback callback) {
        watcher.Start(std::move(callback));
    };
    RuntimeServices runtime(hooks);
    RuntimeServicesOptions options;
    options.databasePath = L"synthetic";
    options.clipboardCapture.readText = [] { return std::optional<std::wstring>{L"same full text"}; };
    long long time = 100;
    options.clipboardCapture.now = [&] { return ++time; };
    REQUIRE(runtime.Start(options));
    int notifications = 0;
    runtime.SetClipboardChangedObserver([&] { ++notifications; });
    runtime.Clipboard().NotifyClipboardChanged();
    HistoryRepository history(*runtime.DatabaseHandle());
    const auto id = history.ListPage(0, 1, L"").front().id;
    runtime.Clipboard().NotifyClipboardChanged();
    CHECK(notifications == 2);
    const auto page = history.ListPage(0, 10, L"");
    REQUIRE(page.size() == 1);
    CHECK(page[0].id == id);
    CHECK(page[0].createdAt == 101);
    CHECK(page[0].updatedAt == 102);
    runtime.Stop();
}

TEST_CASE("internal history and edited favorite paste suppression uses exact content despite old stored keys") {
    auto database = Database::OpenInMemory();
    HistoryRepository history(*database);
    ClipboardWatcher watcher;
    const auto id = history.InsertText(L"Exact Body", L"old", false, 10);
    database->Execute("UPDATE history_items SET dedup_key = 'obsolete normalized key'");
    std::wstring current = L"Exact Body";
    ClipboardCaptureOptions options;
    options.readText = [&] { return std::optional<std::wstring>{current}; };
    options.ignoreTextDedupKey = [&](const std::wstring& key) { return watcher.ConsumeIgnoredTextCapture(key); };
    ClipboardCaptureService capture(*database, options);
    watcher.Start([] {});
    PasteService paste(history, watcher, [](const HistoryItem&) { return true; }, [] { return true; });
    REQUIRE(paste.PasteHistoryItem(id, false, 20));
    CHECK_FALSE(capture.CaptureCurrentText().Changed());
    FavoriteItem favorite;
    favorite.id = L"edited";
    favorite.kind = ItemKind::Text;
    favorite.textContent = L"Edited exact favorite";
    current = favorite.textContent;
    REQUIRE(paste.PasteFavoriteItem(favorite));
    CHECK_FALSE(capture.CaptureCurrentText().Changed());
    CHECK(history.ListPage(0, 1, L"").totalCount == 1);
    watcher.Stop();
}
