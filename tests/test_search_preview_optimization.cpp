#include <doctest/doctest.h>

#include "ReferenceSearchPreview.h"
#include "storage/BodyCodec.h"
#include "storage/Database.h"
#include "storage/SearchPreview.h"

#include <optional>
#include <stdexcept>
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

TEST_CASE("packed preview windows agree with full-field SQLite across encodings and literal boundaries") {
    for (const auto encoding : {"UTF-8", "UTF-16le", "UTF-16be"}) {
        INFO(encoding);
        auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
        db->Execute((std::string("PRAGMA encoding='") + encoding + "'").c_str());
        db->Execute("CREATE TABLE cases(original TEXT, text_z BLOB NOT NULL, note TEXT)");
        auto insert = db->Prepare(L"INSERT INTO cases VALUES(?1, wc_pack(?1), 'note Needle 中文')");
        const std::wstring pad(65536, L'x');
        std::wstring emoji;
        for (int i = 0; i < 240; ++i) emoji += L"🍬";
        int sample = 0;
        const auto check = [&](const std::wstring& body, const std::wstring& query) {
            ++sample;
            INFO("sample=" << sample);
            db->Execute("DELETE FROM cases");
            insert.Bind(1, body);
            insert.Execute();
            insert.Reset();
            const auto actual = SearchPreviewSql({L"NULL", L"note"}, query, L"text_z");
            const auto expected = test::ReferenceSearchPreviewSql({L"original", L"note"});
            auto row = db->Prepare(L"SELECT (" + actual + L") IS (" + expected + L") FROM cases");
            row.Bind(1, query);
            REQUIRE(row.Step());
            CHECK(row.ColumnInt(0) == 1);
        };
        check(pad + emoji + L"NeEdLe" + emoji + L"needle", L"needle");
        check(pad + emoji + L"中文🍬" + emoji, L"中文🍬");
        check(pad + L"\u0161aa\u0161b" + pad, L"a\u0161b"); // 'a' and U+0161 share a shift slot.
        check(pad + L"\ufeff" + std::wstring(12, L'x') + L"NEEDLE", L"needle");
        check(pad + L"%%_" + pad, L"%%_");
        check(pad + std::wstring(300, L'Q') + L"!", std::wstring(300, L'q') + L"!");
        check(pad + L'\0' + pad + L"NEEDLE", L"needle");
        check(pad + L'\0' + pad + L"中文", L"中文");
        check(pad + std::wstring(L"A\0B", 3) + pad, std::wstring(L"a\0b", 3));
        check(pad, L"needle"); // A miss must fall through to the note.
        check(pad, L"中文");
        check(pad + L"\ufffd" + pad, std::wstring(1, static_cast<wchar_t>(0xd800)));
        check(pad + L"\ufffd" + pad, L"\ufffd");
        check(pad + L"🍬" + pad, L"🍬");

        // Above the 2 MiB streaming threshold the first chunk may contain all,
        // some, or none of the literal and its trailing context.
        const std::wstring tail(1024 * 1024, L'x');
        check(emoji + L"NeEdLe" + emoji + tail, L"needle");
        check(pad.substr(0, pad.size() - 2) + L"NeEdLe" + tail, L"needle");
        check(pad.substr(1) + L"🍬中文" + tail, L"🍬中文");
        check(tail + L"\ufeff" + emoji + L"NeEdLe", L"needle");
        check(std::wstring(L"abc\0", 4) + pad + L"NeEdLe" + tail, L"needle");
        check(tail + pad, L"needle"); // The note is still the fallback on a miss.
    }
}

TEST_CASE("packed preview equality matches SQLite BINARY for both bytes across streamed UTF-16 boundaries") {
    constexpr size_t block = 128 * 1024 / sizeof(wchar_t);
    std::wstring body(2 * block + 1, L'a'); // One code unit in the last output block.
    body.front() = 0xfeff;
    body[3] = L'\0';
    body.replace(block - 1, 2, L"\U0001f642");
    auto db = Database::OpenInMemory();
    auto pack = db->Prepare(L"SELECT wc_pack(?1)");
    pack.Bind(1, body);
    REQUIRE(pack.Step());
    const auto frame = pack.ColumnBlob(0);
    REQUIRE(frame.size() > 18);
    const auto preview = DecodeBodyPreview(frame, {});
    REQUIRE(bool(preview == body));

    auto binary = db->Prepare(L"SELECT wc_unpack(?1) = ?2 COLLATE BINARY");
    const auto check = [&](const std::wstring& literal, bool match) {
        binary.BindBlob(1, frame);
        binary.Bind(2, literal);
        REQUIRE(binary.Step());
        REQUIRE((binary.ColumnInt(0) != 0) == match);
        binary.Reset();

        auto remaining = frame.substr(18);
        const auto refill = [&] {
            const auto slice = remaining.substr(0, 17);
            remaining.remove_prefix(slice.size());
            return slice;
        };
        CHECK(BodyFrameEquals(frame.substr(0, 18), literal, {}, refill) == match);
        CHECK(remaining.empty());
    };
    check(preview, true);
    for (size_t pos : {block - 1, block, block + 1, 2 * block - 1, 2 * block}) {
        // Flip one byte at a time without changing the surrogate class.
        for (int mask : {0x01, 0x100}) {
            CAPTURE(pos);
            CAPTURE(mask);
            auto changed = preview;
            changed[pos] ^= mask;
            check(changed, false);
        }
    }
}

TEST_CASE("packed preview matching preserves the first exact hit in each SIMD lane") {
    auto db = Database::OpenInMemory();
    auto compare = db->Prepare(L"SELECT wc_match_window(wc_pack(?1),?2) IS wcx_folded_match_window(?1,?2)");
    const auto check = [&](const std::wstring& body, const std::wstring& literal) {
        compare.Bind(1, body);
        compare.Bind(2, literal);
        REQUIRE(compare.Step());
        CHECK(compare.ColumnInt(0) == 1);
        compare.Reset();
    };
    for (size_t lane = 0; lane < 8; ++lane) {
        CAPTURE(lane);
        const auto pad = std::wstring(4096 + lane, L'.');
        check(pad + L"\x11" L"AbC9____1aBc9___1abc9", L"1abc9");
        check(pad + L"1abc\x19___1abc9", L"1abc9");
        check(pad + L"mIxed___mixed", L"mixed");
        check(pad + L"Mixed", L"Mixed"); // Only the field is folded for instr.
        check(pad + L"\u0161bc___ABC", L"abc");
        check(pad + L"\u4e00___\u4e20", L"\u4e20"); // Same OR-0x20 tag, distinct code units.
        check(pad + std::wstring(L"a\0B", 3) + L"later", std::wstring(L"a\0b", 3));
        check(pad + L'\0' + L"hidden", L"hidden");
        for (size_t n : {1, 2, 63, 64, 65}) {
            check(pad + std::wstring(n, L'Q') + std::wstring(9, L'.'), std::wstring(n, L'q'));
            check(pad + std::wstring(n, L'Q'), std::wstring(n, L'q'));
        }
    }
    for (size_t n : {4095, 4096, 4097}) check(std::wstring(n - 3, L'.') + L"END", L"end");
}

TEST_CASE("packed preview rolling windows preserve first hits and exact scalar context across chunks") {
    auto db = Database::OpenInMemory();
    auto query = db->Prepare(L"SELECT wc_match_window(wc_pack(?1),?2) IS wcx_folded_match_window(?1,?2)");
    const auto check = [&](const std::wstring& text, const std::wstring& word) {
        query.Bind(1, text);
        query.Bind(2, word);
        REQUIRE(query.Step());
        CHECK(query.ColumnInt(0) == 1);
        query.Reset();
    };
    constexpr size_t block = 65536;
    const std::wstring tail(17 * block, L'.');
    std::wstring pairs;
    for (int i = 0; i < 240; ++i) pairs += L"\U0001f600";
    for (size_t back : {0, 1, 5, 6, 7, 220, 221, 222, 435, 440, 441, 442, 443}) {
        CAPTURE(back);
        const auto before = std::wstring(3 * block - back - pairs.size(), L'.') + pairs;
        check(before + L"NeEdLe" + pairs + L"later needle" + tail, L"needle");
        check(before + L"\U0001f642中文" + pairs + tail, L"\U0001f642中文");
    }
    const std::wstring split(2 * block - 120, L'x');
    for (int length : {220, 221, 222, 500}) {
        check(split + std::wstring(length, L'Q') + tail, std::wstring(length, L'q'));
    }
    check(tail + L"late", L"late");
    check(tail, L"absent");
    check(std::wstring(L"a\0", 2) + tail + L"late", L"late");
    for (size_t lane = 0; lane < 8; ++lane) {
        CAPTURE(lane);
        auto before = std::wstring(2 * block, L'x');
        before[block + lane] = L'\0';
        before.replace(block + (lane < 4 ? 5 : 0), 2, L"\U0001f600");
        check(before + L"late" + tail, L"late");
    }
    check(split + L'\0' + tail + L"late", L"late");
    check(split + std::wstring(L"a\0B", 3) + tail, std::wstring(L"a\0b", 3));
}

TEST_CASE("packed preview returns only the hit window and evaluates the frame once per excerpt") {
    auto db = Database::OpenInMemory();
    db->Execute("CREATE TABLE cases(text_z BLOB NOT NULL)");
    auto insert = db->Prepare(L"INSERT INTO cases VALUES(wc_pack(?))");
    size_t padding = 0;
    SUBCASE("direct frame") { padding = 131072; }
    SUBCASE("streamed frame") { padding = 1024 * 1024; }
    const auto body = std::wstring(padding, L'x') + L"NeEdLe" + std::wstring(512, L'界');
    insert.Bind(1, body);
    insert.Execute();
    auto sizes = db->Prepare(L"SELECT wc_utf16_bytes(wc_unpack(text_z)), wc_utf16_bytes(wc_match_window(text_z,'needle')), "
                              L"wc_match_window(text_z,'absent') IS NULL FROM cases");
    REQUIRE(sizes.Step());
    CHECK(sizes.ColumnInt(0) == static_cast<int>(2 * body.size()));
    CHECK(sizes.ColumnInt(1) == 2 * (13 + 221));
    CHECK(sizes.ColumnInt(2) == 1);
    const auto calls = [&](const std::wstring& expression, const wchar_t* function) {
        auto plan = db->Prepare(L"EXPLAIN SELECT " + expression + L" FROM cases");
        int count = 0;
        while (plan.Step()) if (plan.ColumnText(5) == function) ++count;
        return count;
    };
    for (const std::wstring query : {L"needle", L"界"}) {
        const auto before = SearchPreviewSql({L"wc_unpack(text_z)"}, query);
        const auto after = SearchPreviewSql({L"NULL"}, query, L"text_z");
        CHECK(calls(before, L"wc_unpack(1)") == (query == L"界" ? 2 : 1));
        CHECK(calls(after, L"wc_match_window(2)") == 1);
        CHECK(calls(after, L"wc_unpack(1)") == 0);
    }
    // Change the last checksum byte without truncating the frame. The first scalar already matches.
    auto corrupt = db->Prepare(L"SELECT wc_match_window(CAST(substr(text_z,1,length(text_z)-1) || "
        L"CASE substr(text_z,-1) WHEN X'00' THEN X'01' ELSE X'00' END AS BLOB), 'x') FROM cases");
    CHECK_THROWS_AS(corrupt.Step(), std::runtime_error);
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
