#include <doctest/doctest.h>

#include "core/SearchNormalizer.h"
#include "storage/Database.h"
#include "storage/FavoritesRepository.h"
#include "storage/HistoryBodySql.h"
#include "storage/Schema.h"

#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using namespace winclipboardx;

// SQLite heap limits affect every connection in this process. Use the serial
// fixture runner with Regression -SourceFile test_column_oom.cpp only.
bool DedicatedFixtureRun() {
    int count = 0;
    auto args = ::CommandLineToArgvW(::GetCommandLineW(), &count);
    if (!args) return false;
    bool fixtures = false, dedicated = false;
    for (int i = 1; i < count; ++i) {
        const std::wstring_view arg(args[i]);
        if (arg == L"--fixtures-only") fixtures = true;
        if (arg == L"--source-file=test_column_oom.cpp" ||
            arg == L"--source-file=test_column_oom.cpp,*/test_column_oom.cpp,*\\test_column_oom.cpp")
            dedicated = true;
    }
    ::LocalFree(args);
    return fixtures && dedicated;
}

using Limit = long long (__cdecl *)(long long);
using MemoryUsed = long long (__cdecl *)();
using ErrorString = const char* (__cdecl *)(int);

struct RestoreHeap {
    Limit hard, soft;
    long long oldHard, oldSoft;
    ~RestoreHeap() noexcept {
        hard(oldHard); // Setting the hard limit can also change the soft limit.
        soft(oldSoft);
    }
};

TEST_CASE("column OOM: failed reads preserve favorite content and index terms" *
          doctest::skip(!DedicatedFixtureRun())) {
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    db->Execute("PRAGMA temp_store=MEMORY; PRAGMA encoding='UTF-16le'");
    EnsureSchema(*db);
    {
        auto encoding = db->Prepare(L"PRAGMA encoding");
        REQUIRE((encoding.Step() && encoding.ColumnText(0) == L"UTF-16le"));
        auto control = db->Prepare(L"SELECT NULL, '', 'ok', X''");
        REQUIRE(control.Step());
        REQUIRE(control.ColumnText(0).empty());
        REQUIRE(control.ColumnText(1).empty());
        REQUIRE(control.ColumnText(2) == L"ok");
        REQUIRE(control.ColumnBlob(3).empty());
        control.Reset();
    }

    // Match Database::LoadApi after it has opened the isolated connection.
    // Never load a second engine or fall through to its limits on a missing export.
    auto module = ::GetModuleHandleW(L"winsqlite3.dll");
    if (!module) module = ::GetModuleHandleW(L"sqlite3.dll");
    if (!module) {
        std::puts("[column-oom] SKIP: no already-loaded SQLite module");
        return;
    }
    const auto hard = reinterpret_cast<Limit>(::GetProcAddress(module, "sqlite3_hard_heap_limit64"));
    const auto soft = reinterpret_cast<Limit>(::GetProcAddress(module, "sqlite3_soft_heap_limit64"));
    const auto used = reinterpret_cast<MemoryUsed>(::GetProcAddress(module, "sqlite3_memory_used"));
    const auto errorString = reinterpret_cast<ErrorString>(::GetProcAddress(module, "sqlite3_errstr"));
    if (!hard || !soft || !used || !errorString) {
        std::printf("[column-oom] SKIP: missing SQLite exports:%s%s%s%s\n",
                    hard ? "" : " sqlite3_hard_heap_limit64", soft ? "" : " sqlite3_soft_heap_limit64",
                    used ? "" : " sqlite3_memory_used", errorString ? "" : " sqlite3_errstr");
        return;
    }
    if (used() == 0) {
        std::puts("[column-oom] SKIP: SQLite memory accounting is disabled");
        return;
    }

    FavoritesRepository favorites(*db);
    const std::wstring id = L"fixture", before = L"original", after = L"renamed", note = L"note";
    std::wstring body(256 * 1024, L' '); // 512 KiB UTF-16, tiny compressed frame and index.
    body.replace(body.size() - 16, 16, L"uniqueeditmarker");
    favorites.InsertText(id, before, note, body, L"fixture", 1);
    REQUIRE(bool(SearchNormalizer::BuildCombinedIndexTerms(after, note, body) !=
                 SearchNormalizer::BuildCombinedIndexTerms(after, note)));
    const auto checkStored = [&](const std::wstring& title) {
        auto row = db->Prepare(L"SELECT title,note,search_terms,text_content IS NULL,"
                               L"typeof(text_z)='blob',length(text_z) FROM favorites WHERE id=?");
        row.Bind(1, id);
        REQUIRE(row.Step());
        REQUIRE(bool(row.ColumnText(0) == title));
        REQUIRE(bool(row.ColumnText(1) == note));
        REQUIRE(bool(row.ColumnText(2) == SearchNormalizer::BuildCombinedIndexTerms(title, note, body)));
        REQUIRE((row.ColumnInt(3) && row.ColumnInt(4) && row.ColumnInt(5) > 0 && row.ColumnInt(5) < 65536));
    };
    checkStored(before);

    // Use exactly the title-only edit projection. A column argument avoids
    // constant folding wc_unpack(?) and an eager copy of the constant result.
    REQUIRE(HasPackedBodies(*db));
    auto read = db->Prepare(L"SELECT " + ProjectBodySql(true, BodyStore::Favorite, 0) +
                            L" FROM favorites WHERE id = ?");
    const auto checkFullRead = [&] {
        read.Bind(1, id);
        REQUIRE(read.Step());
        REQUIRE(bool(read.ColumnText(0) == body));
        read.Reset();
    };
    checkFullRead();
    read.Bind(1, id);
    REQUIRE(read.Step()); // The result exists. No column accessor has touched it yet.

    const auto withLimitedHeap = [&](auto&& operation) {
        constexpr long long headroom = 64 * 1024;
        const auto oldHard = hard(-1), oldSoft = soft(-1), current = used();
        REQUIRE((oldHard >= 0 && oldSoft >= 0 && current > 0));
        REQUIRE(current <= (std::numeric_limits<long long>::max)() - headroom);
        const auto cap = current + headroom;
        REQUIRE_MESSAGE((!oldHard || oldHard > cap), "Refusing to raise an existing SQLite limit");
        bool armed = false, threw = false;
        {
            RestoreHeap restore{hard, soft, oldHard, oldSoft};
            armed = hard(cap) == oldHard && hard(-1) == cap;
            if (armed) {
                try { operation(); }
                catch (const std::bad_alloc&) { threw = true; }
            }
        }
        REQUIRE((hard(-1) == oldHard && soft(-1) == oldSoft));
        REQUIRE(armed);
        return threw;
    };
    const bool threw = withLimitedHeap([&] { (void)read.ColumnText(0); });

    // The driver has no public native handle. sqlite3_reset reports the
    // deferred statement error even when ColumnText swallowed the null pointer.
    constexpr int noMemory = 7; // SQLITE_NOMEM
    std::string resetError;
    try {
        read.Reset();
    } catch (const std::runtime_error& error) {
        resetError = error.what();
    }
    const auto* reason = errorString(noMemory);
    REQUIRE(reason != nullptr);
    REQUIRE_MESSAGE((resetError == std::string("Failed to reset SQLite statement: ") + reason),
                    "No verified deferred SQLITE_NOMEM. A missed injection is not a pass.");
    REQUIRE_MESSAGE(threw, "ColumnText silently accepted a failed read");

    // A title-only edit needs the entire body for its search terms. If the
    // read fails, neither the title nor its existing index should change.
    checkFullRead();
    REQUIRE(withLimitedHeap([&] { (void)favorites.UpdateTitleAndNote(id, after, note); }));
    REQUIRE(db->IsAutocommit());
    checkStored(before);
    checkFullRead();

    auto blob = db->Prepare(L"SELECT zeroblob(524288)");
    REQUIRE(blob.Step());
    size_t received = 0;
    const auto failed = withLimitedHeap([&] { received = blob.ColumnBlob(0).size(); });
    // Some engines materialize the BLOB before Step returns.
    REQUIRE((failed || received == 524288));
    if (failed) CHECK_THROWS_AS(blob.Reset(), std::runtime_error);
    else blob.Reset();

    REQUIRE(favorites.UpdateTitleAndNote(id, after, note));
    checkStored(after);
    checkFullRead();
    std::puts("[column-oom] VERIFIED: deferred SQLITE_NOMEM propagated, limits and reads recovered, edit preserved terms");
}
} // namespace
