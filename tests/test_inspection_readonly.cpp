#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

#include "storage/Database.h"

namespace winclipboardx::test {
namespace {

std::wstring TestPath(const wchar_t* filename) {
    // The suite's private profile supplies and finally removes this directory.
    const auto path = std::filesystem::temp_directory_path() / filename;
    REQUIRE_FALSE(std::filesystem::exists(path));
    return path.wstring();
}

std::unique_ptr<Database> CreateWalStore(const std::wstring& path) {
    auto writer = Database::OpenFile(path, {DatabaseOpenMode::ReadWriteCreate, false});
    writer->Execute("CREATE TABLE probe(value INTEGER); INSERT INTO probe VALUES(42)");
    return writer;
}

bool HasSidecar(const std::wstring& path) {
    return std::filesystem::exists(path + L"-wal") || std::filesystem::exists(path + L"-shm");
}

}  // namespace

TEST_CASE("inspection reads a closed WAL database without creating sidecars") {
    const auto path = TestPath(L"inspection # % 中.db");
    CreateWalStore(path).reset();
    REQUIRE_FALSE(HasSidecar(path));
    {
        auto db = Database::OpenForInspection(path);
        auto clone = db->Clone();
        auto stmt = clone->Prepare(L"SELECT value FROM probe");
        REQUIRE(stmt.Step());
        CHECK(stmt.ColumnInt(0) == 42);
        CHECK_THROWS_AS(clone->Execute("INSERT INTO probe VALUES(1)"), std::runtime_error);
        CHECK_THROWS_AS(db->BackupToFile(path + L".backup"), std::runtime_error);
        CHECK_FALSE(std::filesystem::exists(path + L".backup"));
        CHECK_FALSE(HasSidecar(path));
    }
    CHECK_FALSE(HasSidecar(path));
}

TEST_CASE("inspection statements cannot retain a finished job through a deferred close") {
    const auto path = TestPath(L"inspection-deferred.db");
    CreateWalStore(path).reset();
    auto db = Database::OpenForInspection(path);
    auto statement = db->Prepare(L"SELECT wc_contains(wc_pack('needle'||hex(zeroblob(600000))),'needle')");
    auto prefix = db->Prepare(L"SELECT wc_prefix(wc_pack('needle'||hex(zeroblob(600000))),6)");
    auto window = db->Prepare(L"SELECT wc_match_window(wc_pack('needle'||hex(zeroblob(600000))),'needle')");
    const std::weak_ptr<int> job = [&] {
        auto token = std::make_shared<int>(0);
        db->SetCancellationCheck([token] { return true; });
        return std::weak_ptr<int>(token);
    }();
    REQUIRE_FALSE(job.expired());
    db.reset();
    CHECK(job.expired());
    REQUIRE(statement.Step());
    CHECK(statement.ColumnInt(0) == 1);
    REQUIRE(prefix.Step());
    CHECK(prefix.ColumnText(0) == L"needle");
    REQUIRE(window.Step());
    CHECK(window.ColumnText(0).size() == 221);
    CHECK_FALSE(HasSidecar(path));
}

TEST_CASE("inspection does not create missing databases or repair a pending journal or WAL") {
    const auto path = TestPath(L"inspection-missing.db");
    CHECK_THROWS_WITH(Database::OpenForInspection(path), "Could not pin the SQLite database for inspection");
    CHECK_FALSE(std::filesystem::exists(path));
    CHECK_FALSE(HasSidecar(path));

    CreateWalStore(path).reset();
    for (const auto* suffix : {L"-journal", L"-wal"}) {
        const std::filesystem::path sidecar(path + suffix);
        { std::ofstream out(sidecar, std::ios::binary); out << "fixture sentinel"; REQUIRE(out.good()); }
        CHECK_THROWS_AS(Database::OpenForInspection(path), std::runtime_error);
        {
            std::ifstream in(sidecar, std::ios::binary);
            CHECK(std::string(std::istreambuf_iterator<char>(in), {}) == "fixture sentinel");
        }
        REQUIRE(std::filesystem::remove(sidecar));
    }
    CHECK_FALSE(HasSidecar(path));
}

TEST_CASE("inspection refuses a writable WAL shared-memory node in the same process") {
    const auto path = TestPath(L"inspection-local-writer.db");
    auto writer = CreateWalStore(path);
    REQUIRE(HasSidecar(path));
    CHECK_THROWS_AS(Database::OpenForInspection(path), std::runtime_error);
    writer.reset();
    CHECK_FALSE(HasSidecar(path));
}

}  // namespace winclipboardx::test
