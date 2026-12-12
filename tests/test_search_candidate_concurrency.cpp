#include <doctest/doctest.h>

#include "LegacySchemaFixture.h"
#include "storage/Database.h"
#include "storage/HistoryRepository.h"
#include "storage/FavoritesRepository.h"

#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace {
struct CandidateTestDirectory {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        (L"winclipboardx-candidate-race-" + std::to_wstring(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    CandidateTestDirectory() {
        if (!std::filesystem::create_directory(path)) throw std::runtime_error("Fixture directory already exists");
    }
    ~CandidateTestDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};
}

TEST_CASE_TEMPLATE("px1593 sparse pages return count rows and favorite groups from one WAL snapshot",
                   Packed, std::false_type, std::true_type) {
    using namespace winclipboardx;
    CandidateTestDirectory directory;
    auto db = Database::OpenFile((directory.path / L"synthetic.db").wstring(),
                                 {DatabaseOpenMode::ReadWriteCreate, Packed::value});
    if (!Packed::value) test::CreateLegacyV5Fixture(*db);
    db->Execute("PRAGMA journal_mode=WAL");
    db->Execute(
        "WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<600) "
        "INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'text','noise','fixture','noise',x,x,x FROM n");
    db->Execute(
        "WITH RECURSIVE n(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM n WHERE x<600) "
        "INSERT INTO favorites(id,title,note,item_kind,text_content,group_name,search_terms,order_rank,created_at,updated_at) "
        "SELECT 'noise-'||x,'noise','','text','noise','group','noise',x,x,x FROM n");
    HistoryRepository history(*db);
    FavoritesRepository favorites(*db);
    const auto match = history.InsertText(L"prefixinsidewordvalue", L"", false, 1000);
    favorites.InsertText(L"match", L"kept", L"", L"prefixinsidewordvalue", L"group", 1000);
    auto writer = db->Clone();
    bool modified = false;

    // Commit on a second connection while the reader is scanning its old snapshot.
    SUBCASE("history text no longer matches") {
        db->SetCancellationCheck([&] {
            if (!modified) {
                auto update = writer->Prepare(L"UPDATE history_items SET text_content='changed' WHERE id=?");
                update.Bind(1, match);
                update.Execute();
                modified = true;
            }
            return false;
        });
        const auto page = history.ListPage(0, 50, L"wordval", ItemKind::Text);
        db->SetCancellationCheck({});
        CHECK(modified);
        CHECK(page.totalCount == 1);
        REQUIRE(page.size() == 1);
        CHECK(page.front().id == match);
        CHECK(page.front().textContent == L"prefixinsidewordvalue");
        const auto next = history.ListPage(0, 50, L"wordval", ItemKind::Text);
        CHECK(next.totalCount == 0);
        CHECK(next.empty());
    }

    SUBCASE("medium filtered IDs and projected fields share the snapshot across a writer commit") {
        db->Execute("UPDATE history_items SET text_content='noise before '||hex(zeroblob(35000)), "
            "source_app='before',paste_count=3 WHERE id IN (599,600)");
        // Only a large raw text_content BLOB is classified as fullLarge. Packed rows have no raw column.
        {
            auto shape = db->Prepare(Packed::value
                ? L"SELECT count(*) FROM history_items WHERE id IN (599,600) AND text_content IS NULL AND length(text_z)>0"
                : L"SELECT count(*) FROM history_items WHERE id IN (599,600) AND length(CAST(text_content AS BLOB))>65536");
            REQUIRE(shape.Step());
            REQUIRE(shape.ColumnInt(0) == 2);
        }
        HistoryPageTimings timing;
        HistoryRepository reader(*db, &timing);
        REQUIRE(reader.ListPage(0, 0, L"noise", {}, 512).totalCount == 600);
        db->SetCancellationCheck([&] {
            const auto& projected = Packed::value ? timing.sparse.fullOther : timing.sparse.fullLarge;
            if (!modified && timing.sparse.filteredOrder && projected.rows == 1) {
                writer->Execute("UPDATE history_items SET text_content='noise after',source_app='after',paste_count=9 WHERE id=599");
                modified = true;
            }
            return false;
        });
        const auto old = reader.ListPage(0, 2, L"noise", {}, 512);
        db->SetCancellationCheck({});
        REQUIRE(modified);
        REQUIRE(old.size() == 2);
        CHECK(old[1].id == 599);
        CHECK(old[1].textContent.find(L"noise before") == 0);
        CHECK(old[1].searchPreview.find(L"noise before") == 0);
        CHECK(old[1].sourceApp == L"before");
        CHECK(old[1].pasteCount == 3);
        const auto next = reader.ListPage(1, 1, L"noise", {}, 512);
        REQUIRE(next.size() == 1);
        CHECK(next.front().id == 599);
        CHECK(next.front().textContent == L"noise after");
        CHECK(next.front().searchPreview == L"noise after");
        CHECK(next.front().sourceApp == L"after");
        CHECK(next.front().pasteCount == 9);
    }

    SUBCASE("favorite moved out of the selected group") {
        SUBCASE("cached groups") { favorites.SearchPage(0, 0, L""); }
        SUBCASE("uncached groups") {}
        db->SetCancellationCheck([&] {
            if (!modified) {
                writer->Execute("UPDATE favorites SET group_name='moved' WHERE id='match'");
                modified = true;
            }
            return false;
        });
        const auto page = favorites.SearchPage(0, 50, L"wordval", L"group");
        db->SetCancellationCheck({});
        CHECK(modified);
        CHECK(page.totalCount == 1);
        REQUIRE(page.size() == 1);
        CHECK(page.front().id == L"match");
        CHECK(page.front().groupName == L"group");
        CHECK(page.groupNames == std::vector<std::wstring>{L"group"});
        const auto next = favorites.SearchPage(0, 50, L"wordval", L"group");
        CHECK(next.totalCount == 0);
        CHECK(next.empty());
        CHECK(next.groupNames == std::vector<std::wstring>{L"group", L"moved"});
    }

    SUBCASE("cancelled pages leave the caller's writes and rollback intact") {
        db->Execute("BEGIN");
        const auto id = history.InsertText(L"temporary", L"", false, 2000);
        favorites.InsertText(L"temp", L"temporary", L"", L"temporary", L"temp", 2000);
        db->SetCancellationCheck([] { return true; });
        CHECK_THROWS_AS(history.ListPage(0, 50, L"temporary"), std::runtime_error);
        CHECK_THROWS_AS(favorites.SearchPage(0, 50, L"temporary"), std::runtime_error);
        db->SetCancellationCheck({});
        REQUIRE_FALSE(db->IsAutocommit());
        REQUIRE(history.ListPage(0, 50, L"temporary").totalCount == 1);
        REQUIRE(favorites.SearchPage(0, 50, L"temporary").totalCount == 1);
        db->Execute("ROLLBACK");
        CHECK_FALSE(history.GetById(id));
        CHECK(history.ListPage(0, 50, L"temporary").totalCount == 0);
        const auto rolledBack = favorites.SearchPage(0, 50, L"temporary");
        CHECK(rolledBack.totalCount == 0);
        CHECK(rolledBack.groupNames == std::vector<std::wstring>{L"group"});
    }
}
