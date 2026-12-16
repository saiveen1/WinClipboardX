#include <doctest/doctest.h>

#include "app/ClipboardCaptureService.h"
#include "app/RuntimeServices.h"
#include "core/ContentFingerprint.h"
#include "core/PasteService.h"
#include "storage/FavoritesRepository.h"

#include <optional>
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
