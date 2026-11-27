#include <doctest/doctest.h>

#include "storage/Database.h"
#include "storage/HistoryRepository.h"
#include "storage/Schema.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <optional>
#include <stdexcept>

namespace {
using namespace winclipboardx;

struct MappingDirectory {
    std::filesystem::path path;
    MappingDirectory() {
        static std::atomic<unsigned> nextId{0};
        path = std::filesystem::temp_directory_path() /
            (L"winclipboardx-mapping-" + std::to_wstring(
                std::chrono::steady_clock::now().time_since_epoch().count()) + L"-" +
             std::to_wstring(nextId.fetch_add(1)));
        std::filesystem::create_directories(path);
    }
    ~MappingDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

std::optional<long long> MappingLimit(Database& db) {
    auto query = db.Prepare(L"PRAGMA mmap_size");
    if (!query.Step()) return std::nullopt;
    return query.ColumnInt64(0);
}
}  // namespace

TEST_CASE("read only file mapping is bounded can be disabled and preserves connection policies") {
    MappingDirectory directory;
    const auto path = (directory.path / L"synthetic.db").wstring();
    auto writer = Database::OpenFile(path);
    HistoryRepository history(*writer);
    history.InsertText(L"synthetic needle", L"", false, 1);
    writer->Execute("PRAGMA wal_checkpoint(TRUNCATE)");
    const auto writerDefault = MappingLimit(*writer);

    auto reader = Database::OpenFile(path, {DatabaseOpenMode::ReadOnly, false});
    const auto configured = MappingLimit(*reader);
    // Compare with the runtime's supported limit: mmap-less SQLite builds may return zero or no row.
    reader->Execute("PRAGMA mmap_size=134217728");
    CHECK(configured == MappingLimit(*reader));
    if (configured) CHECK(*configured <= 134217728);
    CHECK(MappingLimit(*writer) == writerDefault);
    writer->Execute("PRAGMA mmap_size=1048576");
    ConfigureDatabaseConnection(*writer, true);
    const auto writableLimit = MappingLimit(*writer);
    CHECK((!writableLimit || *writableLimit == 0));

    reader->Execute("PRAGMA mmap_size=0");
    const auto disabled = MappingLimit(*reader);
    CHECK((!disabled || *disabled == 0));
    HistoryRepository readHistory(*reader);
    REQUIRE(readHistory.ListPage(0, 10, L"needle").size() == 1);
    CHECK_THROWS_AS(reader->Execute("DELETE FROM history_items"), std::runtime_error);
    auto timeout = reader->Prepare(L"PRAGMA busy_timeout");
    REQUIRE(timeout.Step());
    CHECK(timeout.ColumnInt(0) == 5000);
}

TEST_CASE("mapped readers observe WAL changes after their snapshot and release file mappings on close") {
    MappingDirectory directory;
    const auto file = directory.path / L"synthetic.db";
    {
        auto writer = Database::OpenFile(file.wstring());
        HistoryRepository history(*writer);
        const auto id = history.InsertText(L"original needle", L"", false, 1);
        writer->Execute("PRAGMA wal_checkpoint(TRUNCATE)");
        auto reader = Database::OpenFile(file.wstring(), {DatabaseOpenMode::ReadOnly, false});
        HistoryRepository readHistory(*reader);
        const auto originalToken = reader->ChangeToken();
        REQUIRE(readHistory.ListPage(0, 10, L"eedl").totalCount == 1);

        reader->Execute("BEGIN");
        REQUIRE(readHistory.GetById(id)->textContent == L"original needle");
        writer->Execute("UPDATE history_items SET text_content='changed' WHERE id=1");
        CHECK(readHistory.GetById(id)->textContent == L"original needle");
        reader->Execute("COMMIT");
        CHECK_FALSE(reader->ChangeToken() == originalToken);
        CHECK(readHistory.GetById(id)->textContent == L"changed");
        CHECK(readHistory.ListPage(0, 10, L"eedl").totalCount == 0);
        CHECK(readHistory.ListPage(0, 10, L"needle").totalCount == 1); // Original FTS still matches.
        CHECK(readHistory.ListPage(0, 10, L"chang").totalCount == 1);
        writer->Execute("PRAGMA wal_checkpoint(TRUNCATE)");
        CHECK(readHistory.GetById(id)->textContent == L"changed");
    }
    const auto renamed = directory.path / L"closed.db";
    CHECK_NOTHROW(std::filesystem::rename(file, renamed));
    CHECK(std::filesystem::exists(renamed));
}

TEST_CASE("shared memory readonly connections retain their non mapped behavior") {
    auto owner = Database::OpenInMemory();
    HistoryRepository history(*owner);
    history.InsertText(L"shared memory item", L"", false, 1);
    auto reader = owner->Clone({DatabaseOpenMode::ReadOnly, false});
    REQUIRE(reader);
    const auto limit = MappingLimit(*reader);
    CHECK((!limit || *limit == 0));
    HistoryRepository readHistory(*reader);
    CHECK(readHistory.ListPage(0, 10, L"memory").totalCount == 1);
}
