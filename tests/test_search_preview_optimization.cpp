#include <doctest/doctest.h>

#include "ReferenceSearchPreview.h"
#include "storage/Database.h"
#include "storage/SearchPreview.h"

#include <optional>
#include <string>
#include <vector>

namespace {
using namespace winclipboardx;

void BindText(Database::Statement& statement, int index, const std::optional<std::wstring>& text) {
    if (text) statement.Bind(index, *text);
    else statement.Bind(index, nullptr);
}
}  // namespace

TEST_CASE("search previews preserve the first literal hit and Unicode context boundaries") {
    auto db = Database::OpenInMemory();
    db->Execute("CREATE TABLE preview_cases(body TEXT, note TEXT, title TEXT)");
    auto insert = db->Prepare(L"INSERT INTO preview_cases VALUES (?, ?, ?)");
    const std::vector<std::optional<std::wstring>> bodies{
        std::nullopt, L"", L"needle", L"NeEdLe", L"100% needle_value", L"' OR 1=1 --",
        L"ÄÉ äé İı", L"中文 needle 中文", L"😀needle🍬", std::wstring(L"before\0needle after", 19),
        std::wstring(12, L'x') + L"needle", std::wstring(13, L'x') + L"needle",
        L"needle" + std::wstring(213, L'x'), L"needle" + std::wstring(214, L'x'),
        L"needle" + std::wstring(215, L'x'),
        std::wstring(506, L'x') + L"NEEDLE", std::wstring(507, L'x') + L"NEEDLE",
        std::wstring(512, L'x') + L"NEEDLE", L"先😀NeEdLe" + std::wstring(512, L'x') + L"needle",
        std::wstring(65536, L'x') + L"needle" + std::wstring(1000, L'z'),
        L"needle" + std::wstring(65536, L'x')};
    for (const auto& body : bodies) {
        BindText(insert, 1, body);
        insert.Bind(2, std::wstring(L"second needle % _ 中文"));
        insert.Bind(3, std::wstring(L"third needle"));
        insert.Execute();
        insert.Reset();
    }
    std::wstring emoji;
    for (int index = 0; index < 240; ++index) emoji += L"🍬";
    insert.Bind(1, emoji + L"needle" + emoji);
    insert.Bind(2, nullptr); insert.Bind(3, nullptr); insert.Execute();

    for (const auto& query : std::vector<std::wstring>{L"needle", L"中文", L"%", L"_", L"missing",
            L"Ä", L"ä", L"😀", L"🍬", L"' OR 1=1 --", std::wstring(L"\0needle", 7)}) {
        const auto optimized = SearchPreviewSql({L"body", L"note", L"title"}, query);
        auto compare = db->Prepare(L"SELECT " + test::ReferenceSearchPreviewSql({L"body", L"note", L"title"}) +
                                   L", " + optimized + L", wcx_folded_instr(body, ?1) IS instr(lower(body), ?1) FROM preview_cases");
        compare.Bind(1, query);
        int compared = 0;
        while (compare.Step()) {
            INFO("case index=" << compared);
            CHECK(compare.ColumnText(0) == compare.ColumnText(1));
            CHECK(compare.ColumnInt(2) == 1);
            ++compared;
        }
        CHECK(compared == static_cast<int>(bodies.size() + 1));
    }
}

TEST_CASE("search preview expression is valid when disabled or given no source columns") {
    auto db = Database::OpenInMemory();
    for (const auto& expression : {SearchPreviewSql({L"unavailable_column"}, L""), SearchPreviewSql({}, L"x")}) {
        auto statement = db->Prepare(L"SELECT " + expression);
        REQUIRE(statement.Step());
        CHECK(statement.ColumnText(0).empty());
    }
}

TEST_CASE("px1593 folded previews read a deep body once and project only its hit window") {
    auto db = Database::OpenInMemory();
    db->Execute("CREATE TABLE preview_cases(body TEXT)");
    const auto sql = SearchPreviewSql({L"body"}, L"needle");
    auto plan = db->Prepare(L"EXPLAIN SELECT " + sql + L" FROM preview_cases");
    int cursor = -1, bodyReads = 0;
    while (plan.Step()) {
        const auto op = plan.ColumnText(1);
        if (op == L"OpenRead") cursor = plan.ColumnInt(2);
        if (op == L"Column" && plan.ColumnInt(2) == cursor && plan.ColumnInt(3) == 0) ++bodyReads;
    }
    CHECK(bodyReads == 1);

    const std::wstring prefix = std::wstring(65536, L'x') + L"😀🍬分隔";
    const auto check = [&](const std::wstring& body, const std::wstring& needle, bool bounded) {
        const auto reference = test::ReferenceSearchPreviewSql({L"body"});
        auto row = db->Prepare(L"SELECT " + sql + L" IS (" + reference + L"), "
            L"length(wcx_folded_match_window(body, ?1)), "
            L"wcx_folded_instr(body, ?1) IS instr(lower(body), ?1) FROM (SELECT ?2 AS body)");
        row.Bind(1, needle);
        row.Bind(2, body);
        REQUIRE(row.Step());
        CHECK(row.ColumnInt(0) == 1);
        CHECK(row.ColumnInt(2) == 1);
        if (bounded) {
            CHECK(row.ColumnInt(1) > 0);
            CHECK(row.ColumnInt(1) <= 13 + 221);
        }
    };
    check(prefix + L"ababABaC" + std::wstring(8192, L'z'), L"ababac", true);
    check(prefix + L"NEEDLE", L"needle", true);
    check(prefix + L"near miss only", L"needle", false);
    check(prefix + std::wstring(300, L'Q') + L"!", std::wstring(300, L'q') + L"!", false);
    check(std::wstring(1, L'\0') + prefix + L"NEEDLE", L"needle", false);
}
