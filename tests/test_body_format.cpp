#include <doctest/doctest.h>
#include "LegacySchemaFixture.h"
#include "core/HistoryPrimeHandoff.h"
#include "storage/BodyCodec.h"
#include "storage/BodyScreen.h"
#include "storage/Database.h"
#include "storage/DataMaintenance.h"
#include "storage/Schema.h"
#include "storage/HistoryProjection.h"
#include "storage/HistoryRepository.h"
#include "storage/FavoritesRepository.h"
#include <filesystem>
#include <chrono>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <zstd.h>

namespace {
using namespace winclipboardx;
int scalar(Database& db, const wchar_t* sql) {
    auto s = db.Prepare(sql); REQUIRE(s.Step()); return s.ColumnInt(0);
}
// Freshly owned, generated data only. Never consult the active data-root locator.
struct FixtureDir {
    std::filesystem::path path;
    FixtureDir() : path(std::filesystem::temp_directory_path() /
        (L"wcx-body-format-" + std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        if (!std::filesystem::create_directory(path)) throw std::runtime_error("fixture directory collision");
    }
    ~FixtureDir() { std::error_code ec; std::filesystem::remove_all(path, ec); }
};
std::wstring sample(size_t n) {
    std::wstring s(n, L'x');
    for (size_t p=30; p<n; p+=31) s[p]=L' ';
    s.replace(253,7,L"ConNect"); s.replace(n-9,8,L"\u5165\u53e3\U0001F642tail"); return s;
}
void equalPage(const HistoryQueryPage& a, const HistoryQueryPage& b) {
    REQUIRE(a.totalCount == b.totalCount); REQUIRE(a.size() == b.size());
    for (size_t i=0;i<a.size();++i) {
        CHECK(a[i].id == b[i].id); CHECK(bool(a[i].textContent == b[i].textContent));
        CHECK(bool(a[i].searchPreview == b[i].searchPreview)); CHECK(a[i].kind == b[i].kind);
    }
}
std::string checkedFrame(std::wstring_view body) {
    // Encode code units directly so malformed UTF-16 still has a valid frame and checksum.
    std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> ctx(ZSTD_createCCtx(), ZSTD_freeCCtx);
    REQUIRE(ctx != nullptr);
    REQUIRE_FALSE(ZSTD_isError(ZSTD_CCtx_setParameter(ctx.get(), ZSTD_c_compressionLevel, 3)));
    REQUIRE_FALSE(ZSTD_isError(ZSTD_CCtx_setParameter(ctx.get(), ZSTD_c_checksumFlag, 1)));
    const size_t n = body.size() * sizeof(wchar_t);
    std::string frame(ZSTD_compressBound(n), '\0');
    const auto used = ZSTD_compress2(ctx.get(), frame.data(), frame.size(), body.data(), n);
    REQUIRE_FALSE(ZSTD_isError(used));
    frame.resize(used);
    return frame;
}

void checkUtf8Body(std::string_view bytes, std::optional<std::wstring_view> original, bool noncharacter = false) {
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    db->Execute("PRAGMA encoding='UTF-8'; CREATE TABLE bodies(body TEXT, frame BLOB)");
    REQUIRE(scalar(*db, L"SELECT encoding='UTF-8' FROM pragma_encoding") == 1);
    // Bind bytes directly so neither the client nor a UTF-16 parameter can repair malformed input.
    auto insert = db->Prepare(L"INSERT INTO bodies(body) VALUES(CAST(? AS TEXT))");
    insert.BindBlob(1, bytes);
    insert.Execute();
    db->Execute("UPDATE bodies SET frame=wc_pack_legacy(body)");
    auto row = db->Prepare(L"SELECT typeof(body)='text', CAST(body AS BLOB), body, frame IS NULL, "
                           L"CASE WHEN frame IS NULL THEN body ELSE wc_unpack(frame) END FROM bodies");
    REQUIRE(row.Step());
    REQUIRE(row.ColumnInt(0) == 1);
    REQUIRE(bool(row.ColumnBlob(1) == bytes));
    const auto native = row.ColumnText(2);
    CHECK(bool(row.ColumnText(4) == native));

    auto strict = db->Prepare(L"SELECT wc_pack(body) FROM bodies");
    // Some SQLite versions replace valid noncharacters in their UTF-16 projection.
    if (!original || (noncharacter && native != *original)) {
        CHECK(row.ColumnInt(3) == 1);
        CHECK_THROWS_AS(strict.Step(), std::runtime_error);
        return;
    }
    REQUIRE(bool(native == *original));
    REQUIRE(row.ColumnInt(3) == 0);
    REQUIRE(strict.Step());
    const auto frame = strict.ColumnBlob(0);
    CHECK(BodyFrameEquals(frame, *original, {}));
    CHECK(bool(frame == checkedFrame(*original)));
    auto unpack = db->Prepare(L"SELECT wc_unpack(?)");
    unpack.BindBlob(1, frame);
    REQUIRE(unpack.Step());
    const auto restored = unpack.ColumnText(0);
    CHECK(restored.size() == original->size());
    CHECK(bool(restored == *original));
}
}

TEST_CASE("body format: UTF-8 packing preserves complete letters at byte boundaries, BOM and NUL") {
    struct Letter { std::string_view bytes; std::wstring_view text; };
    const Letter letters[]{
        {"\xc3\xa9", L"\u00e9"}, {"\xe6\xbc\xa2", L"\u6f22"}, {"\xf0\x90\x90\x80", L"\U00010400"}
    };
    for (size_t boundary : {4096u, 8192u, 16384u, 131072u, 131072u + 4096u}) {
        for (const auto& letter : letters) {
            // Start at the boundary, split at each continuation byte, or end at the boundary.
            for (size_t before = 0; before <= letter.bytes.size(); ++before) {
                INFO("boundary=" << boundary << ", width=" << letter.bytes.size() << ", before=" << before);
                std::string bytes("\xef\xbb\xbf\0", 4);
                std::wstring original(L"\ufeff\0", 2);
                const size_t pad = boundary - before - bytes.size();
                bytes.append(pad, 'x').append(letter.bytes);
                original.append(pad, L'x').append(letter.text);
                // Exercise the same splits during conversion of a long value,
                // even when the letter occurs in its first few kilobytes.
                bytes.append(131073, 'y');
                original.append(131073, L'y');
                checkUtf8Body(bytes, original);
            }
        }
    }
}

TEST_CASE("body format: UTF-8 packing tracks byte and UTF-16 offsets across repeated mixed chunks") {
    for (const size_t units : {131071u, 131072u, 131073u}) {
        CAPTURE(units);
        std::string ascii(units, 'x');
        std::wstring wide(units, L'x');
        ascii[units - 1] = '\0';
        wide[units - 1] = L'\0';
        checkUtf8Body(ascii, wide);
    }
    std::string bytes;
    std::wstring original;
    for (size_t i = 0; i < 32769; ++i) {
        bytes += "\xc3\xa9\xe6\xbc\xa2\xf0\x90\x90\x80";
        original += L"\u00e9\u6f22\U00010400";
    }
    bytes.append("\0end", 4);
    original.append(L"\0end", 4);
    checkUtf8Body(bytes, original);
}

TEST_CASE("body format: UTF-8 packing rejects malformed bytes and legacy SQL preserves them") {
    std::string head(128 * 1024 + 4096 - 1, 'x');
    head[17] = '\0';
    size_t index = 0;
    for (const auto bad : {"\x80", "\xc0\x80", "\xe0\x80\xaf", "\xed\xa0\x80", "\xed\xbf\xbf",
                           "\xf4\x90\x80\x80", "\xe2\x28\xa1", "\xc3", "\xe6\xbc", "\xf0\x90\x90"}) {
        CAPTURE(index);
        checkUtf8Body(head + bad, std::nullopt);
        ++index;
    }
}

TEST_CASE("body format: UTF-8 packing requires lossless SQLite projection of noncharacters") {
    const std::string head(131072, 'x');
    const std::wstring wide(head.size(), L'x');
    checkUtf8Body(head + "\xef\xb7\x90", wide + wchar_t(0xfdd0), true);
    checkUtf8Body(head + "\xef\xbf\xbe", wide + wchar_t(0xfffe), true);
    checkUtf8Body(head + "\xef\xbf\xbf", wide + wchar_t(0xffff), true);
}

TEST_CASE("body format: UTF-8 packing uses the complete frame and both byte limits on large inputs") {
    const auto check = [](const std::wstring& body) {
        std::string bytes(3 * body.size(), '\0');
        const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, body.data(), static_cast<int>(body.size()),
                                          bytes.data(), static_cast<int>(bytes.size()), nullptr, nullptr);
        REQUIRE(n > 0);
        bytes.resize(n);
        const auto reference = checkedFrame(body);
        const auto logicalBytes = body.size() * sizeof(wchar_t);
        const bool beneficial = reference.size() < bytes.size() && reference.size() < logicalBytes;
        INFO("source=" << bytes.size() << ", logical=" << logicalBytes << ", frame=" << reference.size());

        auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
        db->Execute("PRAGMA encoding='UTF-8'; CREATE TABLE bodies(body TEXT, frame BLOB)");
        REQUIRE(scalar(*db, L"SELECT encoding='UTF-8' FROM pragma_encoding") == 1);
        auto insert = db->Prepare(L"INSERT INTO bodies(body) VALUES(CAST(? AS TEXT))");
        insert.BindBlob(1, bytes);
        insert.Execute();
        db->Execute("UPDATE bodies SET frame=wc_pack(body)");
        auto row = db->Prepare(L"SELECT CAST(body AS BLOB), frame IS NULL, frame, "
                               L"CASE WHEN frame IS NULL THEN body ELSE wc_unpack(frame) END FROM bodies");
        REQUIRE(row.Step());
        REQUIRE(bool(row.ColumnBlob(0) == bytes));
        REQUIRE((row.ColumnInt(1) == 0) == beneficial);
        if (beneficial) CHECK(bool(row.ColumnBlob(2) == reference));
        CHECK(bool(row.ColumnText(3) == body));
    };

    // Include a low-compressibility payload. The exact ratio depends on zstd.
    unsigned state = 123;
    const auto next = [&] {
        state = state * 1664525u + 1013904223u;
        return state >> 16;
    };
    std::wstring mixed(4 * 1024 * 1024, L'x');
    for (auto& c : mixed) c = static_cast<wchar_t>(next() >> 9);
    for (size_t i = 0; i < mixed.size(); i += 4096)
        mixed.replace(i, 5, L"\0\u00e9\u6f22\U00010400", 5);
    check(mixed);
    constexpr size_t threshold = 3 * 1024 * 1024;
    for (size_t units : {threshold - 1, threshold, threshold + 1}) check(std::wstring(units, L'x'));
    std::wstring varied(5 * 1024 * 1024, L' ');
    for (size_t i = 0; i + 4 < varied.size(); i += 43) {
        varied[i] = static_cast<wchar_t>(L'a' + next() % 26);
        varied[i + 1] = static_cast<wchar_t>(L'0' + next() % 10);
        varied[i + 2] = L'\0';
        varied[i + 3] = L'\u6587';
    }
    check(varied);

    // Three UTF-8 bytes per BMP scalar make the logical UTF-16 size the tighter limit.
    std::wstring wide(256 * 1024, L'x');
    for (auto& c : wide) c = static_cast<wchar_t>(0x800 + next() % 0xd000);
    check(wide);
}

TEST_CASE("body format: packing only returns complete beneficial frames") {
    auto db = Database::OpenInMemory();
    auto pack = db->Prepare(L"SELECT wc_pack(?1), wc_pack(?1) IS NULL");
    for (const auto& body : {std::wstring{}, std::wstring(1, L'a'), sample(262145),
                            std::wstring(3, L'\0'), sample(16384)}) {
        CAPTURE(body.size());
        pack.Bind(1, body);
        REQUIRE(pack.Step());
        if (body.size() < 4) {
            CHECK(pack.ColumnInt(1) == 1);
        } else {
            REQUIRE(pack.ColumnInt(1) == 0);
            const auto frame = pack.ColumnBlob(0);
            REQUIRE(bool(frame == checkedFrame(body)));
            CHECK(BodyFrameEquals(frame, body, {}));
        }
        pack.Reset();
    }
}

TEST_CASE("body format: unpack returns exact TEXT across the ownership boundary and leading BOMs") {
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    db->Execute("PRAGMA encoding='UTF-16le'");
    REQUIRE(scalar(*db, L"SELECT encoding='UTF-16le' FROM pragma_encoding") == 1);
    auto read = db->Prepare(L"SELECT wc_unpack(?1), typeof(wc_unpack(?1))");
    const auto check = [&](const std::wstring& body) {
        read.BindBlob(1, checkedFrame(body));
        REQUIRE(read.Step());
        CHECK(read.ColumnText(1) == L"text");
        const auto result = read.ColumnText(0);
        CHECK(result.size() == body.size());
        CHECK(bool(result == body));
        read.Reset();
    };
    check(L"");
    check(std::wstring(1, L'\0'));
    for (size_t units : {131071u, 131072u, 131073u}) {
        CAPTURE(units);
        for (wchar_t first : {L'x', L'\0', wchar_t(0xfeff), wchar_t(0xfffe)}) {
            CAPTURE(static_cast<unsigned>(first));
            std::wstring body(units, L'a');
            body.front() = first;
            body[1] = L'\0';
            body[2] = 0xfeff;
            body[3] = 0xfffe;
            body[4] = 0xffff;
            body.replace(units - 3, 2, L"\U00010400");
            body.back() = L'\0';
            check(body);
        }
    }
}

TEST_CASE("body format: unpack results survive independent cursors, reset and encoding changes") {
    const auto first = sample(131073);
    auto second = sample(1024 * 1024 + 1);
    second[19] = L'\0';
    second.back() = L'Z';
    const auto a = checkedFrame(first), b = checkedFrame(second);
    struct Encoding { const char* pragma; const wchar_t* name; };
    for (const auto& encoding : {Encoding{"PRAGMA encoding='UTF-16le'", L"UTF-16le"},
                                 Encoding{"PRAGMA encoding='UTF-8'", L"UTF-8"},
                                 Encoding{"PRAGMA encoding='UTF-16be'", L"UTF-16be"}}) {
        CAPTURE(encoding.pragma);
        auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
        db->Execute(encoding.pragma);
        {
            auto actual = db->Prepare(L"PRAGMA encoding");
            REQUIRE((actual.Step() && actual.ColumnText(0) == encoding.name));
        }
        auto held = db->Prepare(L"SELECT wc_unpack(?1)");
        held.BindBlob(1, a);
        REQUIRE(held.Step());
        {
            auto other = db->Prepare(L"SELECT wc_unpack(?1)");
            other.BindBlob(1, b);
            REQUIRE(other.Step());
            other.Reset(); // Discard the row without requesting a terminated column.
            other.BindBlob(1, a);
            REQUIRE(other.Step());
            CHECK(bool(other.ColumnText(0) == first));
            REQUIRE_FALSE(other.Step());
            other.Reset();
            other.BindBlob(1, b);
            REQUIRE(other.Step()); // Finalize with an unread result.
        }
        CHECK(bool(held.ColumnText(0) == first));
        held.Reset();
        held.BindBlob(1, b);
        REQUIRE(held.Step());
        CHECK(bool(held.ColumnText(0) == second));
    }
}

TEST_CASE("body format: unpack rejects bad input and invalid large frames before delivery") {
    auto db = Database::OpenInMemory();
    const auto reject = [&](std::string_view frame) {
        auto read = db->Prepare(L"SELECT wc_unpack(?1)");
        read.BindBlob(1, frame);
        CHECK_THROWS_AS(read.Step(), std::runtime_error);
    };
    CHECK_THROWS_AS(db->Prepare(L"SELECT wc_unpack(NULL)").Step(), std::runtime_error);
    CHECK_THROWS_AS(db->Prepare(L"SELECT wc_unpack('text')").Step(), std::runtime_error);
    reject("");
    std::wstring body(131073, L'a');
    body[1] = L'\0';
    auto frame = checkedFrame(body);
    reject(frame + frame);
    reject(frame.substr(0, frame.size() - 1));
    auto partial = db->Prepare(L"SELECT wc_unpack(?1),wc_unpack(?2)");
    partial.BindBlob(1, frame);
    frame.back() ^= 1;
    partial.BindBlob(2, frame);
    CHECK_THROWS_AS(partial.Step(), std::runtime_error); // Discard the first result on a later error.
    reject(frame);
    for (wchar_t invalid : {wchar_t(0xd800), wchar_t(0xdfff)}) {
        body.back() = invalid;
        reject(checkedFrame(body)); // Valid checksum, malformed after NUL.
    }
}

TEST_CASE("body format: overlapping scalar windows match independently summarized ranges") {
    auto db = Database::OpenInMemory();
    std::wstring body;
    for (size_t block = 0; block < 540; ++block) {
        // Split letters at 256 and 256+63, with surrogate pairs at different SIMD lanes.
        auto part = std::wstring(256, L' ');
        part.replace(0, 2, L"bc");
        part.replace(61 + block % 2, 3, L"XyZ");
        part.replace(120, 4, std::to_wstring(1000 + block));
        part[255] = L'A';
        part.replace(8 + block % 16, 1, L"\U0001f642");
        body += part;
    }
    for (const std::wstring dictionary : {L"H1:", L"D1:abcxyz100101102"}) {
        const auto summary = [&](const std::wstring& value) {
            auto q = db->Prepare(L"SELECT wc_p32_summary(?1, ?2)");
            q.Bind(1, value);
            q.Bind(2, dictionary);
            REQUIRE(q.Step());
            return std::string(q.ColumnBlob(0));
        };
        std::vector<size_t> positions;
        for (size_t i = 0; i < body.size(); ++i) {
            positions.push_back(i);
            if (body[i] >= 0xd800 && body[i] <= 0xdbff) ++i;
        }
        std::string expected(65, 0);
        std::set<std::string> seen;
        for (size_t start = 0; start < positions.size(); start += 256) {
            const auto end = start + 319 < positions.size() ? positions[start + 319] : body.size();
            const auto mask = summary(body.substr(positions[start], end - positions[start]));
            REQUIRE(mask.size() == 64);
            if (!seen.insert(mask).second) continue;
            for (size_t i = 0; i < mask.size(); ++i) expected[i] |= mask[i];
            expected += mask;
        }
        CHECK(bool(summary(body) == expected));
        CHECK(summary(std::wstring(131072, L'a')).size() == 64);
        CHECK(bool(summary(wchar_t{} + body) == std::string(65, 0)));
        for (size_t tail : {1u, 2u, 62u, 63u, 64u}) {
            auto cut = body;
            cut[positions[256 + tail]] = 0;
            const auto first = summary(cut.substr(0, positions[256 + std::min<size_t>(tail, 63)]));
            const auto last = summary(cut.substr(positions[256], positions[256 + tail] - positions[256]));
            auto oracle = first;
            for (size_t i = 0; i < last.size(); ++i) oracle[i] |= last[i];
            oracle += char{};
            oracle += first;
            if (first != last) oracle += last;
            CHECK(bool(summary(cut) == oracle));
        }
    }
}

TEST_CASE("body format: eight-lane trigram windows match scalar masks across every lane pattern and tail") {
    auto db = Database::OpenInMemory();
    auto query = db->Prepare(L"SELECT wc_p32_summary(?1, ?2)");
    const std::wstring letters = L"ZzZ09aBxY7", lower = L"zzz09abxy7";
    const std::wstring separators = L"\u017a[\u4e2d\x10\x19_:\uff5a@/";
    std::wstring trained = L"D1:abcbcdefgfghuv0v0y";
    for (size_t i = 0; i < 8; ++i) trained += lower.substr(i, 3);
    for (unsigned i = 0; i < 32; ++i) trained += std::to_wstring(100 + i) + std::to_wstring(200 + i);

    // Each window after the first scans its middle starting at scalar 61.
    // Vary both carry lanes and all eight new lanes. Two extra grams keep
    // every D1 mask distinct even when the tested lanes contain no full gram.
    std::wstring body(256, L' ');
    for (unsigned pattern = 0; pattern < 1024; ++pattern) {
        std::wstring block(256, pattern % 2 ? L' ' : L'\u4e2d');
        block.replace(0, 2, L"cD");
        block.replace(14, 4, L"uV0y");  // Both crossings inside the 63-scalar overlap.
        block.replace(61, 4, L"EFgh");  // Both crossings at the overlap end.
        for (size_t i = 0; i < 10; ++i)
            block[61 + 6 + i] = (pattern & (1u << i)) ? letters[i] : separators[i];
        block.replace(100, 3, std::to_wstring(100 + pattern / 32));
        block.replace(104, 3, std::to_wstring(200 + pattern % 32));
        block.replace(254, 2, L"Ab");   // Both crossings at the next block start.
        block.replace(190 + pattern % 8, 4, L"Zz\U00020000Z");
        body += block;
    }
    for (const std::wstring& dictionary : {trained, std::wstring(L"H1:")}) {
        const auto summary = [&](const std::wstring& value) {
            query.Bind(1, value);
            query.Bind(2, dictionary);
            REQUIRE(query.Step());
            std::string result(query.ColumnBlob(0));
            query.Reset();
            return result;
        };
        const auto compare = [&](const std::wstring& prefix) {
            // Rebuild each whole window through the short, scalar summary.
            std::vector<size_t> positions;
            for (size_t i = 0; i < prefix.size(); ++i) {
                positions.push_back(i);
                if (prefix[i] >= 0xd800 && prefix[i] <= 0xdbff) ++i;
            }
            std::string expected(65, '\0');
            std::set<std::string> seen;
            for (size_t i = 0; i < positions.size(); i += 256) {
                const auto end = i + 319 < positions.size() ? positions[i + 319] : prefix.size();
                const auto mask = summary(prefix.substr(positions[i], end - positions[i]));
                REQUIRE(mask.size() == 64);
                if (!seen.insert(mask).second) continue;
                for (size_t j = 0; j < 64; ++j) expected[j] |= mask[j];
                expected += mask;
            }
            auto input = prefix;
            if (input.size() <= 131072) {
                input += L'\0';
                input.resize(131073, L'Z'); // A read past NUL would find a registered trigram.
            }
            CHECK(bool(summary(input) == expected));
        };
        compare(body);
        for (const auto pad : {L' ', L'\u4e2d'})
            CHECK(bool(summary(std::wstring(131073, pad)) == std::string(129, '\0')));
        for (size_t base : {0u, 256u, 319u}) {
            for (size_t tail = 0; tail < 18; ++tail) {
                CAPTURE(base);
                CAPTURE(tail);
                // The last two trigrams occur only here, so omitting a tail changes the mask.
                std::wstring prefix(base + tail, L' ');
                const auto n = std::min<size_t>(4, prefix.size());
                prefix.replace(prefix.size() - n, n, L"9aBx", n);
                compare(prefix);
            }
        }
    }
}

TEST_CASE("body format: bound masks keep exact matches and distinguish document and block evidence") {
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    db->Execute("PRAGMA encoding='UTF-16le'");
    EnsureSchema(*db);
    HistoryPageTimings timings;
    HistoryRepository history(*db, &timings);
    const auto count = [&](const std::wstring& word, int expected) {
        const auto page = history.ListPage(0, 10, word, {}, 512);
        REQUIRE(page.totalCount == expected);
        CHECK(page.size() == static_cast<size_t>(expected));
        CHECK(timings.asciiBodyPrefilter);
    };
    const auto gate = [&](const std::wstring& word) {
        const auto mask = ReadBodyScreenMask(*db, word);
        auto q = db->Prepare(L"SELECT " + BodyScreenMayContainSql(L"1", L"?1", &mask));
        if (!mask.bytes.empty()) q.BindBlob(1, mask.bytes);
        REQUIRE(q.Step());
        return q.ColumnInt(0);
    };
    // H1 hashes these two distinct trigrams to the same bit. A hit must
    // still run the literal test, including SQLite's NUL boundary.
    const auto hashed = ReadBodyScreenMask(*db, L"000");
    REQUIRE(hashed.bytes.size() == 64);
    CHECK_FALSE(hashed.checkBlocks);
    CHECK(hashed.bytes == ReadBodyScreenMask(*db, L"06h").bytes);
    auto insert = db->Prepare(L"INSERT INTO history_items(id,item_kind,text_content,dedup_key,search_terms,"
        L"order_rank,created_at,updated_at) VALUES(1,'text',?,'key','alias',1,1,1)");
    const auto body = L"000 aaa " + std::wstring(132000, L' ') + L" aab unlisted" + std::wstring(L"\0" L"06h", 4);
    insert.Bind(1, body);
    insert.Execute();
    REQUIRE(scalar(*db, L"SELECT count(*) FROM history_bodies") == 1);
    CHECK(gate(L"06h") == 1);
    count(L"06h", 0);
    count(L"000", 1);

    // Train a deterministic two-bit fixture. Both bits are in the same
    // byte, but the two trigrams never occur in one overlapping block.
    db->Execute("DELETE FROM history_body_dictionary; INSERT INTO history_body_dictionary VALUES(1,'D1:aaaaab')");
    CHECK(gate(L"aaa") == 1); // Absent evidence must defer to the body.
    count(L"aaa", 1);
    auto replace = db->Prepare(L"UPDATE history_items SET text_content=? WHERE id=1");
    replace.Bind(1, body);
    replace.Execute();
    const auto both = ReadBodyScreenMask(*db, L"aaab");
    REQUIRE(both.bytes.size() == 64);
    CHECK(both.bytes.front() == 3);
    CHECK(both.checkBlocks);
    CHECK(gate(L"aaab") == 0);
    count(L"aaab", 0);
    CHECK_FALSE(ReadBodyScreenMask(*db, L"aaaa").checkBlocks);
    CHECK(gate(L"aaaa") == 1);
    count(L"aaaa", 0);
    CHECK(ReadBodyScreenMask(*db, L"unlisted").bytes.empty());
    count(L"unlisted", 1);
    count(L"alias", 1); // FTS only.
    db->Execute("UPDATE history_body_screen SET blocks=NULL");
    CHECK(gate(L"aaab") == 1);
    count(L"aaab", 0);
    db->Execute("UPDATE history_body_screen SET blocks=zeroblob(64)");
    CHECK(gate(L"aaa") == 1);
    count(L"aaa", 1);
    db->Execute("DELETE FROM history_body_dictionary");
    CHECK(ReadBodyScreenMask(*db, L"aaa").bytes.empty());
    count(L"aaa", 1);
    db->Execute("INSERT INTO history_body_dictionary VALUES(1,'invalid')");
    CHECK(ReadBodyScreenMask(*db, L"aaa").bytes.empty());
    count(L"aaa", 1);
}

TEST_CASE("body format: validate UTF-16 across packed blocks, tails and early hits") {
    const auto project = [](std::wstring_view body) { return ProjectBodyFrame(checkedFrame(body), 64, L"x"); };
    constexpr wchar_t high = 0xd800, low = 0xdfff;
    CHECK(project(L"").prefix.empty());
    for (size_t i = 0; i < 24; ++i) {
        INFO("unit offset=" << i);
        const std::wstring head(i, L'x');
        const auto valid = head + high + low + L"\ud7ff\ue000" + std::wstring(12, L'表');
        CHECK(bool(project(valid).prefix == valid));
        CHECK_THROWS_AS(project(head + high), std::runtime_error);
        CHECK_THROWS_AS(project(head + high + std::wstring(16, L'x')), std::runtime_error);
        CHECK_THROWS_AS(project(head + low + std::wstring(16, L'x')), std::runtime_error);
        CHECK_THROWS_AS(project(head + high + high + low), std::runtime_error);
        CHECK_THROWS_AS(project(head + L'\0' + low), std::runtime_error);
    }
    const auto withNul = project(std::wstring(L"x\0hidden", 8));
    CHECK(withNul.prefix == L"x");
    CHECK(withNul.window == std::wstring(L"x\0hidden", 8));
}

TEST_CASE("body format: packed ASCII matching agrees with LIKE at every lane and NUL boundary") {
    auto db = Database::OpenInMemory();
    auto query = db->Prepare(L"SELECT wc_contains(wc_pack(?1),?2), ?1 LIKE ('%' || ?2 || '%')");
    const auto check = [&](const std::wstring& body, const std::wstring& word) {
        query.Bind(1, body);
        query.Bind(2, word);
        REQUIRE(query.Step());
        CHECK(query.ColumnInt(0) == query.ColumnInt(1));
        query.Reset();
    };
    const std::wstring tail(256, L'.'); // Ensure wc_pack always yields a frame.
    for (const auto& word : std::vector<std::wstring>{L"1", L"a", L"2Z", L"3A9", L"AbC123", L"9" + std::wstring(62, L'z') + L"8"}) {
        auto mixed = word;
        for (auto& c : mixed) {
            if (c >= L'A' && c <= L'Z') c += 32;
            else if (c >= L'a' && c <= L'z') c -= 32;
        }
        for (size_t lane = 0; lane < 8; ++lane) {
            const auto head = tail + std::wstring(lane, L'.');
            check(head + mixed, word);
            check(head + mixed + tail, word);
            check(head + mixed + L'\0' + tail, word);
            check(head + L'\0' + mixed + tail, word);
            check(head + mixed.substr(0, mixed.size() / 2) + L'\0' + mixed + tail, word);
            auto decoy = mixed;
            decoy[0] = static_cast<wchar_t>(decoy[0] & ~0x20);
            if (mixed[0] <= L'9') check(head + decoy + tail, word);
            decoy = mixed;
            decoy.back() = static_cast<wchar_t>(decoy.back() & ~0x20);
            if (mixed.back() <= L'9') check(head + decoy + tail, word);
        }
    }
    check(tail + L"ab\x11" L"cd", L"ab1cd");
    check(tail + L"a表cAbC", L"abc");
    for (const auto& word : std::vector<std::wstring>{L"", L"a_b", L"表", std::wstring(65, L'z')}) {
        auto invalid = db->Prepare(L"SELECT wc_contains(wc_pack(?1),?2)");
        invalid.Bind(1, tail);
        invalid.Bind(2, word);
        CHECK_THROWS_AS(invalid.Step(), std::runtime_error);
    }
}

TEST_CASE("body format: large packed predicates span output chunks and still validate the tail") {
    auto db = Database::OpenInMemory();
    auto query = db->Prepare(L"SELECT wc_contains(wc_pack(?1),?2), ?1 LIKE ('%' || ?2 || '%')");
    const auto compare = [&](const std::wstring& text, const std::wstring& word, int expected) {
        query.Bind(1, text);
        query.Bind(2, word);
        REQUIRE(query.Step());
        CHECK(query.ColumnInt(0) == expected);
        CHECK(query.ColumnInt(0) == query.ColumnInt(1));
        query.Reset();
    };
    constexpr size_t chunk = 65536;
    std::wstring body(16 * chunk + 1, L'.');
    const std::wstring longest = L"1" + std::wstring(62, L'Q') + L"9";
    body.replace(chunk - 63, 64, longest);
    body.replace(2 * chunk - 1, 2, L"\U0001f60a");
    body.replace(5 * chunk - 1, 6, L"NeEdLe");
    body.back() = L'Z';
    compare(body, L"1" + std::wstring(62, L'q') + L"9", 1);
    compare(body, L"needle", 1);
    compare(body, L"z", 1);
    compare(body, L"absent", 0);
    // A NUL in the final incomplete start group must stop all later chunks,
    // including when the zero is outside the last complete SIMD comparison.
    for (size_t back : {1, 2, 7, 8, 9, 62, 63, 64, 65, 71, 72, 73}) {
        CAPTURE(back);
        auto terminated = body;
        terminated[4 * chunk - back] = L'\0';
        terminated.replace(6 * chunk, 64, L"a" + std::wstring(62, L'y') + L"b");
        compare(terminated, L"needle", 0);
        compare(terminated, L"z", 0);
        compare(terminated, L"a" + std::wstring(62, L'Y') + L"b", 0);
    }
    body[chunk - 63] = L'\x11'; // Digit lookalike at the beginning of the carry.
    compare(body, longest, 0);
    body[5 * chunk] = L'\0';
    compare(body, L"needle", 0);
    compare(body, L"z", 0);
    body.replace(3, 6, L"needle");
    compare(body, L"needle", 1);

    // A valid checksum on invalid UTF-16 must fail even after an early hit or NUL.
    const auto rejects = [&](const std::string& frame) {
        constexpr wchar_t hex[] = L"0123456789abcdef";
        std::wstring blob = L"X'";
        for (unsigned char byte : frame) {
            blob += hex[byte >> 4];
            blob += hex[byte & 15];
        }
        blob += L"'";
        auto broken = db->Prepare(L"SELECT wc_contains(" + blob + L",'needle')");
        CHECK_THROWS_AS(broken.Step(), std::runtime_error);
        auto prefix = db->Prepare(L"SELECT wc_prefix(" + blob + L",512)");
        CHECK_THROWS_AS(prefix.Step(), std::runtime_error);
        auto window = db->Prepare(L"SELECT wc_match_window(" + blob + L",'needle')");
        CHECK_THROWS_AS(window.Step(), std::runtime_error);
        auto miss = db->Prepare(L"SELECT wc_match_window(" + blob + L",'absent')");
        CHECK_THROWS_AS(miss.Step(), std::runtime_error);
    };
    auto frame = checkedFrame(body);
    rejects(frame + frame);
    rejects(frame.substr(0, frame.size() - 1));
    frame.back() ^= 1;
    rejects(frame);
    body.back() = 0xd800;
    rejects(checkedFrame(body));
    body[0] = L'\0';
    body.back() = 0xdc00;
    rejects(checkedFrame(body));
}

TEST_CASE("body format: a finished list prefix still validates split surrogate pairs and the tail") {
    auto db = Database::OpenInMemory();
    auto sql = db->Prepare(L"SELECT wc_prefix(wc_pack(?1),?2),substr(?1,1,?2)");
    std::wstring text(3 * 16384 + 1, L'x');
    text.replace(510, 2, L"\U0001f642");
    text.replace(16383, 2, L"\U0001f600");
    text.replace(32767, 2, L"\U0001f60a");
    for (int end : {0, 32, 16384 * 3}) {
        auto body = text;
        body[end] = L'\0';
        for (int chars : {0, 1, 511, 512, 4096}) {
            sql.Bind(1, body);
            sql.Bind(2, chars);
            REQUIRE(sql.Step());
            CHECK(bool(sql.ColumnText(0) == sql.ColumnText(1)));
            sql.Reset();
        }
    }
}

TEST_CASE("body format: large SQL predicates observe the active job across moves and retries") {
    auto owner = Database::OpenInMemory();
    owner->Execute("CREATE TABLE packed AS SELECT wc_pack('needle'||hex(zeroblob(600000))) AS frame");
    const auto sql = L"SELECT wc_contains(frame,'needle') FROM packed";
    int checks = 0;
    owner->SetCancellationCheck([&] { return ++checks == 4; });
    Database moved(std::move(*owner));
    auto target = Database::OpenInMemory();
    *target = std::move(moved);
    auto clone = target->Clone();
    CHECK(scalar(*clone, sql) == 1);
    CHECK(checks == 0);
    const auto run = [&] {
        auto statement = target->Prepare(sql);
        if (!statement.Step()) throw std::runtime_error("Missing predicate result");
        return statement.ColumnInt(0);
    };
    // This one-row statement is too short to rely on the VM's 1000-step poll.
    CHECK_THROWS_WITH(run(), "Failed to step SQLite statement: Body search cancelled");
    CHECK(checks == 4); // The first chunk matched; tail validation must remain interruptible.
    target->SetCancellationCheck([]() -> bool { throw std::runtime_error("callback detail"); });
    CHECK_THROWS_WITH(run(), "Failed to step SQLite statement: Body search cancelled");
    target->SetCancellationCheck([&] { ++checks; return false; });
    CHECK(run() == 1);
    CHECK(checks > 4);
    const int previous = checks;
    target->SetCancellationCheck({});
    CHECK(run() == 1);
    CHECK(checks == previous);
}

TEST_CASE("body format: an obsolete large prefix stops during tail validation and retries cleanly") {
    auto db = Database::OpenInMemory();
    db->Execute("CREATE TABLE packed AS SELECT wc_pack('abc'||hex(zeroblob(600000))) AS frame");
    const auto read = [&](int length) {
        auto sql = db->Prepare(L"SELECT wc_prefix(frame,?1) FROM packed");
        sql.Bind(1, length);
        if (!sql.Step()) throw std::runtime_error("Missing prefix result");
        return sql.ColumnText(0);
    };
    for (int length : {0, 3, 512, 4096}) {
        int checks = 0;
        db->SetCancellationCheck([&] { return ++checks == 4; });
        CHECK_THROWS_WITH(read(length), "Failed to step SQLite statement: Body prefix cancelled");
        db->SetCancellationCheck({});
        CHECK(checks == 4);
        CHECK(bool(read(length) == (L"abc" + std::wstring(4096, L'0')).substr(0, length)));
    }
}

TEST_CASE("body format: obsolete SQL match windows stop on early hits, late hits and misses") {
    auto db = Database::OpenInMemory();
    db->Execute("CREATE TABLE packed AS SELECT wc_pack('Early'||hex(zeroblob(600000))||'Late') AS frame");
    const auto read = [&](const std::wstring& word) {
        auto sql = db->Prepare(L"SELECT wc_match_window(frame,?1) FROM packed");
        sql.Bind(1, word);
        if (!sql.Step()) throw std::runtime_error("Missing match window");
        return sql.ColumnText(0);
    };
    for (const auto* word : {L"early", L"late", L"absent"}) {
        int checks = 0;
        db->SetCancellationCheck([&] { return ++checks == 4; });
        CHECK_THROWS_WITH(read(word), "Failed to step SQLite statement: History page read cancelled");
        db->SetCancellationCheck({});
        CHECK(checks == 4);
    }
    CHECK(bool(read(L"early") == L"Early" + std::wstring(216, L'0')));
    CHECK(bool(read(L"late") == std::wstring(13, L'0') + L"Late"));
    CHECK(read(L"absent").empty());
}

TEST_CASE("body format: large projections preserve deep hits and validate beyond early ones") {
    constexpr size_t boundary = 65536, threshold = 1024 * 1024;
    auto db = Database::OpenInMemory();
    auto reference = db->Prepare(L"SELECT substr(?1,1,512), wcx_folded_match_window(?1, ?2)");
    const auto check = [&](const std::wstring& body, const std::wstring& query, bool bounded) {
        const auto result = ProjectBodyFrame(checkedFrame(body), 512, query);
        reference.Bind(1, body);
        reference.Bind(2, query);
        REQUIRE(reference.Step());
        CHECK(result.boundedScratch == bounded);
        CHECK(bool(result.prefix == reference.ColumnText(0)));
        CHECK(bool(result.window == reference.ColumnText(1)));
        reference.Reset();
    };
    std::wstring body(threshold, L'a');
    body.replace(511, 2, L"🍬");
    body.replace(1024, 6, L"NeEdLe");
    body.replace(boundary - 1, 2, L"🍬");
    check(body, L"needle", false);
    body += L'z';
    check(body, L"needle", true);
    check(body, L"absent", true);
    check(body, L"🍬a", true);
    const auto frame = checkedFrame(body);
    const auto active = [] { return false; };
    CHECK(bool(DecodeBodyPreview(frame, active) == body));
    int previewChecks = 0;
    CHECK_THROWS_WITH(DecodeBodyPreview(frame, [&] { return ++previewChecks == 3; }), "History preview read cancelled");
    CHECK(previewChecks == 3);
    REQUIRE(TryPrimeBodyFrame(frame, 512, L"needle", active));
    int checks = 0;
    CHECK_FALSE(TryPrimeBodyFrame(frame, 512, L"needle", [&] { return ++checks == 3; }));
    CHECK(checks == 3); // Interrupted in the tail, after the hit but before the checksum.
    CHECK_FALSE(TryPrimeBodyFrame(frame, 512, L"absent", active));
    auto corrupt = frame;
    corrupt.back() ^= 1;
    CHECK_THROWS_AS(DecodeBodyPreview(corrupt, active), std::runtime_error);
    CHECK_THROWS_AS(DecodeBodyPreview(frame + frame, active), std::runtime_error);
    CHECK_THROWS_AS(DecodeBodyPreview(std::string_view(frame).substr(0, frame.size() - 1), active), std::runtime_error);
    CHECK_THROWS_AS(ProjectBodyFrame(corrupt, 512, L"needle"), std::runtime_error);
    CHECK_THROWS_AS(TryPrimeBodyFrame(corrupt, 512, L"needle", active), std::runtime_error);
    // A matching successor can keep the tail running, but never bypass integrity checks.
    HistoryPrimeHandoff handoff;
    handoff.SetSuccessor(L"NeEDLe");
    CHECK_FALSE(handoff.CanFinish());
    int checkpoints = 0;
    const auto superseded = [&] { return ++checkpoints >= 3 && !handoff.CanFinish(); };
    CHECK_THROWS_AS(TryPrimeBodyFrame(corrupt, 512, L"need", superseded, &handoff), std::runtime_error);
    CHECK(checkpoints > 3);
    auto malformed = body;
    malformed[boundary] = L'x'; // High surrogate at the end of the first chunk.
    CHECK_THROWS_AS(DecodeBodyPreview(checkedFrame(malformed), active), std::runtime_error);
    CHECK_THROWS_AS(ProjectBodyFrame(checkedFrame(malformed), 512, L"needle"), std::runtime_error);
    malformed = body;
    malformed.back() = 0xdc00;
    CHECK_THROWS_AS(DecodeBodyPreview(checkedFrame(malformed), active), std::runtime_error);
    CHECK_THROWS_AS(ProjectBodyFrame(checkedFrame(malformed), 512, L"needle"), std::runtime_error);
    for (auto offset : {boundary - 100, boundary - 2, boundary + 1, threshold - 5}) {
        std::wstring deep(threshold + 1, L'x');
        deep.replace(offset, 6, L"NeEdLe");
        check(deep, L"needle", true);
        CHECK_FALSE(TryPrimeBodyFrame(checkedFrame(deep), 512, L"needle", active));
    }
    body[0] = L'\0';
    check(body, L"needle", true);
}

TEST_CASE("body format: rewindable chunks bound deep windows and replay NUL-sensitive hits") {
    auto db = Database::OpenInMemory();
    auto reference = db->Prepare(L"SELECT substr(?1,1,512), wcx_folded_match_window(?1,'needle')");
    std::wstring text(17 * 65536, L'x');
    text.replace(511, 2, L"\U0001f642");
    text.replace(65535, 2, L"\U0001f600");
    text.replace(12 * 65536 - 2, 6, L"NeEdLe");
    int rewinds = 0;
    const auto run = [&](bool allowReplay, bool corrupt, bool cancel) {
        auto frame = checkedFrame(text);
        std::string slice(37, '\0');
        size_t offset = 0;
        rewinds = 0;
        const auto read = [&] {
            const auto size = frame.copy(slice.data(), slice.size(), offset);
            offset += size;
            return std::string_view(slice.data(), size);
        };
        std::function<void()> rewind;
        if (allowReplay) rewind = [&] {
            ++rewinds;
            offset = 0;
            if (corrupt) frame.back() ^= 1;
        };
        const auto first = read();
        const auto result = ProjectBodyFrame(first, 512, L"needle", [&] { return cancel && rewinds; }, read, false, rewind);
        CHECK(offset == frame.size());
        reference.Bind(1, text);
        REQUIRE(reference.Step());
        CHECK(bool(result.prefix == reference.ColumnText(0)));
        CHECK(bool(result.window == reference.ColumnText(1)));
        reference.Reset();
        return result.boundedScratch;
    };
    CHECK(run(true, false, false));
    CHECK(rewinds == 0);
    CHECK_FALSE(run(false, false, false));
    CHECK(rewinds == 0);
    text[2 * 65536] = L'\0';
    CHECK_FALSE(run(true, false, false));
    CHECK(rewinds == 1);
    CHECK_THROWS_AS(run(true, true, false), std::runtime_error);
    CHECK_THROWS_WITH(run(true, false, true), "History page read cancelled");
    CHECK(rewinds == 1);
}

TEST_CASE("body format: an alternate continuation requires a complete checked first block window") {
    std::wstring body(1024 * 1024 + 1, L'.');
    body.replace(0, 6, L"aaaaBb"); // The alternate starts inside the first occurrence.
    body.replace(1024, 5, L"aaa7x");
    const auto project = [](std::string_view frame) { return ProjectBodyFrame(frame, 512, L"aaa", {}, {}, true); };
    const auto frame = checkedFrame(body);
    const auto result = project(frame);
    CHECK(result.continuation == L'b');
    CHECK(result.continuationWindow == ProjectBodyFrame(frame, 512, L"aaab").window);
    CHECK(ProjectBodyFrame(frame, 512, L"aaa").continuationWindow.empty());
    auto corrupt = frame;
    corrupt.back() ^= 1;
    CHECK_THROWS_AS(project(corrupt), std::runtime_error);
    CHECK_THROWS_WITH(ProjectBodyFrame(frame, 512, L"aaa", [n=0]() mutable { return ++n == 3; }, {}, true),
                      "History page read cancelled");
    body.replace(0, 6, L"aaa...");
    CHECK(project(checkedFrame(body)).continuation == L'7');
    body.replace(1024, 5, L".....");
    body.replace(65500, 5, L"aaa7x");
    CHECK(project(checkedFrame(body)).continuationWindow.empty()); // Context crosses the block.
    body.replace(1024, 5, L"aaa7x");
    body[33] = L'\0';
    CHECK(project(checkedFrame(body)).continuationWindow.empty());
}

TEST_CASE("body format: exact comparison checks every byte and validates past a mismatch") {
    std::wstring text(180000, L'a');
    text[11] = 0;
    text.replace(65535, 2, L"\U0001f642");
    text.back() = L'末';
    const auto packed = checkedFrame(text);
    REQUIRE(packed.size() > 24);
    const auto compare = [](std::string_view data, std::wstring_view expected) {
        const auto head = data.substr(0, 24);
        data.remove_prefix(head.size());
        return BodyFrameEquals(head, expected, {}, [&] {
            const auto part = data.substr(0, 17);
            data.remove_prefix(part.size());
            return part;
        });
    };
    CHECK(compare(packed, text));
    CHECK(BodyFrameEquals(packed, text, {}));
    auto other = text;
    other.back() = L'_';
    CHECK_FALSE(compare(packed, other));
    CHECK_FALSE(compare(packed, std::wstring_view(text).substr(1)));
    other.front() = L'!';
    auto corrupt = packed;
    corrupt.back() ^= 1;
    CHECK_THROWS_AS(compare(corrupt, other), std::runtime_error);
    CHECK_THROWS_AS(compare(packed + packed, other), std::runtime_error);
    CHECK_THROWS_AS(compare(std::string_view(packed).substr(0, packed.size() - 1), other), std::runtime_error);
    auto bad = text;
    bad.back() = 0xd800;
    CHECK_THROWS_AS(compare(checkedFrame(bad), other), std::runtime_error);
    int polls = 0;
    CHECK_THROWS_WITH(BodyFrameEquals(packed, other, [&] { return ++polls == 3; }),
                      "History comparison cancelled");
    CHECK(compare(packed, text));
}

TEST_CASE("body format: incremental prime reads only needed slices and accepts exactly one complete frame") {
    constexpr size_t capacity = 256 * 1024;
    std::wstring body(520000, L' ');
    unsigned state = 123;
    for (auto& c : body) {
        state = state * 1664525u + 1013904223u;
        c = static_cast<wchar_t>(0x400 + (state >> 20));
    }
    body.replace(20, 10, L"Connection");
    body.replace(65535, 2, L"\U0001f60a");
    body.replace(490000, 6, L"Needle");
    const auto frame = checkedFrame(body);
    REQUIRE(frame.size() > 2 * capacity);
    const auto expected = ProjectBodyFrame(frame, 512, L"conn");
    size_t readBytes = 0;
    const auto prime = [&](std::string_view data, size_t slice, std::wstring_view word = L"conn", bool abandon = false) {
        std::string buffer(slice, '\0');
        readBytes = 0;
        const auto read = [&]() -> std::string_view {
            const auto n = data.copy(buffer.data(), slice, readBytes);
            readBytes += n;
            return {buffer.data(), n};
        };
        HistoryPrimeHandoff handoff;
        handoff.SetSuccessor(L"connect");
        const auto first = read();
        return TryPrimeBodyFrame(first, 512, word, [&] { return abandon && handoff.CanFinish(); }, &handoff, read);
    };
    for (size_t slice : {capacity, size_t(65003), frame.size() - 2}) {
        const auto result = prime(frame, slice);
        REQUIRE(result);
        CHECK(result->boundedScratch);
        CHECK(result->prefix == expected.prefix);
        CHECK(result->window == expected.window);
        CHECK(readBytes == frame.size());
    }
    CHECK_FALSE(prime(frame, capacity, L"absent"));
    CHECK(readBytes == capacity);
    CHECK_FALSE(prime(frame, capacity, L"conn", true));
    CHECK(readBytes == capacity);
    CHECK_THROWS_AS(prime(frame + frame, frame.size()), std::runtime_error); // More data after a slice boundary.
    CHECK_THROWS_AS(prime(frame + "x", capacity), std::runtime_error);
    CHECK_THROWS_AS(prime(std::string_view(frame).substr(0, frame.size() - 2), capacity), std::runtime_error);
    auto corrupt = frame;
    corrupt.back() ^= 1;
    CHECK_THROWS_AS(prime(corrupt, capacity), std::runtime_error);
    const auto page = [&](std::string_view data, std::wstring_view word, bool cancel = false) {
        std::string buffer(capacity, '\0');
        readBytes = 0;
        const auto read = [&]() -> std::string_view {
            const auto n = data.copy(buffer.data(), capacity, readBytes);
            readBytes += n;
            return {buffer.data(), n};
        };
        const auto first = read();
        int checks = 0;
        return ProjectBodyFrame(first, 512, word, [&] { return cancel && ++checks == 3; }, read);
    };
    for (const auto* word : {L"conn", L"needle", L"absent"}) {
        const auto direct = ProjectBodyFrame(frame, 512, word);
        const auto sliced = page(frame, word);
        CHECK(sliced.prefix == direct.prefix);
        CHECK(sliced.window == direct.window);
        CHECK(readBytes == frame.size());
        CHECK_THROWS_WITH(page(frame, word, true), "History page read cancelled");
        CHECK(readBytes < frame.size());
    }
    CHECK_THROWS_WITH(ProjectBodyFrame(frame, 512, L"conn", [] { return true; }), "History page read cancelled");
    CHECK_THROWS_AS(page(corrupt, L"conn"), std::runtime_error);
    CHECK_THROWS_AS(page(frame + frame, L"conn"), std::runtime_error);
    CHECK_THROWS_AS(page(std::string_view(frame).substr(0, frame.size() - 2), L"conn"), std::runtime_error);
    const auto preview = [&](std::string_view data, size_t cut) {
        const auto first = data.substr(0, cut);
        data.remove_prefix(first.size());
        return DecodeBodyPreview(first, {}, [&] {
            const auto part = data.substr(0, 8191);
            data.remove_prefix(part.size());
            return part;
        });
    };
    CHECK(bool(preview(frame, 18) == body));
    CHECK_THROWS_AS(preview(corrupt, capacity), std::runtime_error);
    CHECK_THROWS_AS(preview(frame + frame, frame.size()), std::runtime_error);
    CHECK_THROWS_AS(preview(std::string_view(frame).substr(0, frame.size() - 2), 18), std::runtime_error);
    body.back() = 0xd800;
    CHECK_THROWS_AS(prime(checkedFrame(body), capacity), std::runtime_error);
    CHECK_THROWS_AS(page(checkedFrame(body), L"conn"), std::runtime_error);
    CHECK_THROWS_AS(preview(checkedFrame(body), capacity), std::runtime_error);
}

namespace {
void seedFullReads(Database& db) {
    db.Execute("INSERT INTO history_items(id,item_kind,dedup_key,image_rel_path,thumb_rel_path,legacy_content_type,"
               "source_app,is_pinned,paste_count,order_rank,created_at,updated_at,imported_legacy_id,imported_legacy_uuid) "
               "VALUES(1,'text','key','image','thumb','legacy','app',1,7,41,42,43,44,'uuid');"
               "INSERT INTO favorites(id,item_kind,title,image_rel_path,thumb_rel_path,order_rank,created_at,updated_at) "
               "VALUES('f','text','title','image','thumb',1,2,3)");
}

void setFullReadBlobs(Database& db, std::string_view bytes, bool raw) {
    for (const auto table : {L"history_items", L"favorites"}) {
        auto row = db.Prepare(std::wstring(L"UPDATE ") + table + (raw ? L" SET text_content=?" : L" SET text_z=?"));
        row.BindBlob(1, bytes);
        REQUIRE(row.ExecuteChanges() == 1);
    }
}

void moveFullReadToSide(Database& db) {
    db.Execute("INSERT OR REPLACE INTO history_bodies(doc,frame) SELECT id,text_z FROM history_items;"
               "UPDATE history_items SET text_z=X''");
}
}

TEST_CASE("body format: full history and favorite paste agree with the original SQL projections") {
    struct Encoding { const char* pragma; const wchar_t* name; };
    const Encoding encodings[]{{"PRAGMA encoding='UTF-8'", L"UTF-8"}, {"PRAGMA encoding='UTF-16le'", L"UTF-16le"},
                               {"PRAGMA encoding='UTF-16be'", L"UTF-16be"}};
    for (const auto& encoding : encodings) {
        CAPTURE(encoding.pragma);
        auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
        db->Execute(encoding.pragma);
        test::CreateLegacyV5Fixture(*db);
        {
            auto actual = db->Prepare(L"PRAGMA encoding");
            REQUIRE(actual.Step());
            REQUIRE(bool(actual.ColumnText(0) == encoding.name));
        }
        seedFullReads(*db);
        HistoryRepository history(*db);
        FavoritesRepository favorites(*db);
        const auto compare = [&](bool packed) {
            // Keep the old whole-row SELECT as the oracle, including SQLite's
            // own UTF-16 projection of raw BLOBs and decoded noncharacters.
            auto old = db->Prepare(HistorySelectSql(packed, 0) + L"WHERE id=1");
            REQUIRE(old.Step());
            const auto item = history.GetById(1);
            REQUIRE(item.has_value());
            CHECK(bool(item->textContent == old.ColumnText(2)));
            CHECK((item->id == 1 && item->kind == ItemKindFromStorage(old.ColumnText(1))));
            CHECK((item->imageRelPath == L"image" && item->thumbRelPath == L"thumb"));
            CHECK((item->legacyContentType == L"legacy" && item->sourceApp == L"app" && item->dedupKey == L"key"));
            CHECK((item->pinned && item->pasteCount == 7 && item->orderRank == 41));
            CHECK((item->createdAt == 42 && item->updatedAt == 43 && item->importedLegacyId == 44));
            CHECK((item->importedLegacyUuid == L"uuid" && item->searchPreview.empty()));

            auto favorite = db->Prepare(L"SELECT id,item_kind," + ProjectBodySql(packed, BodyStore::Favorite, 0) +
                L",COALESCE(image_rel_path,''),COALESCE(thumb_rel_path,'') FROM favorites WHERE id='f'");
            REQUIRE(favorite.Step());
            const auto paste = favorites.GetForPaste(L"f");
            REQUIRE(paste.has_value());
            CHECK((paste->id == favorite.ColumnText(0) && paste->kind == ItemKindFromStorage(favorite.ColumnText(1))));
            CHECK(bool(paste->textContent == favorite.ColumnText(2)));
            CHECK((paste->imageRelPath == favorite.ColumnText(3) && paste->thumbRelPath == favorite.ColumnText(4)));
        };
        compare(false);
        const auto raw = checkedFrame(sample(4096));
        setFullReadBlobs(*db, raw, true);
        compare(false);
        test::MigrateV5FixtureToV6(*db);
        REQUIRE(scalar(*db, L"SELECT typeof(text_content)='blob' AND text_z IS NULL FROM history_items") == 1);
        REQUIRE(scalar(*db, L"SELECT typeof(text_content)='blob' AND text_z IS NULL FROM favorites") == 1);
        compare(true); // A valid frame in text_content is still a raw BLOB.
        setFullReadBlobs(*db, std::string_view("a\0b", 3), true);
        compare(true);
        db->Execute("UPDATE history_items SET text_content='short'; UPDATE favorites SET text_content='short'");
        compare(true);
        db->Execute("UPDATE history_items SET item_kind='image',text_content=NULL;"
                    "UPDATE favorites SET item_kind='image',text_content=NULL");
        compare(true);
        db->Execute("UPDATE history_items SET item_kind='text'; UPDATE favorites SET item_kind='text'");
        compare(true);

        const auto checkFrame = [&](const std::wstring& text) {
            setFullReadBlobs(*db, checkedFrame(text), false);
            compare(true);
            moveFullReadToSide(*db);
            compare(true);
        };
        checkFrame(L"");
        auto large = sample(150000);
        large[512] = L'\0';
        large.replace(65535, 2, L"\U0001f642");
        checkFrame(large + L"\U0001f3ff");
        checkFrame(L"\ufeff" + large);
        checkFrame(wchar_t(0xfffe) + large);
        for (const auto tail : {L"\ufdd0", L"\ufdef", L"\ufffe", L"\uffff", L"\U0001fffe", L"\U0010ffff"})
            checkFrame(std::wstring(L"a\0b", 3) + tail);
        // Move the exceptional units across every lane, including a low
        // surrogate at the start of a new group. The skin tone is ordinary.
        for (size_t offset = 0; offset < 8; ++offset) {
            CAPTURE(offset);
            const auto head = std::wstring(7 + offset, L'a') + wchar_t{};
            checkFrame(head + L"\ufdd0" + std::wstring(10, L'b'));
            checkFrame(head + L"\U0001ffff" + std::wstring(10, L'c'));
            checkFrame(head + L"\U0001f3ff" + std::wstring(10, L'd'));
        }
        CHECK_FALSE(history.GetById(2).has_value());
        CHECK_FALSE(favorites.GetForPaste(L"missing").has_value());
    }
}

TEST_CASE("body format: full reads reject invalid frames wherever the original SQL rejects them") {
    auto db = Database::OpenInMemory();
    seedFullReads(*db);
    HistoryRepository history(*db);
    FavoritesRepository favorites(*db);
    const auto rejectHistory = [&] {
        auto old = db->Prepare(HistorySelectSql(true, 0) + L"WHERE id=1");
        CHECK_THROWS_AS(old.Step(), std::runtime_error);
        CHECK_THROWS_AS(history.GetById(1), std::runtime_error);
    };
    const auto rejectBoth = [&] {
        rejectHistory();
        CHECK_THROWS_AS(favorites.GetById(L"f"), std::runtime_error);
        CHECK_THROWS_AS(favorites.GetForPaste(L"f"), std::runtime_error);
    };
    db->Execute("UPDATE history_items SET text_z='not a blob'; UPDATE favorites SET text_z='not a blob'");
    rejectBoth();
    setFullReadBlobs(*db, {}, false); // Missing side frame and empty favorite frame.
    rejectBoth();
    const auto rejectFrame = [&](std::string_view bytes) {
        setFullReadBlobs(*db, bytes, false);
        rejectBoth();
        moveFullReadToSide(*db);
        rejectHistory();
    };
    auto body = sample(150000);
    auto frame = checkedFrame(body);
    auto noChecksum = frame;
    noChecksum[4] ^= 4;
    noChecksum.resize(noChecksum.size() - 4); // Otherwise valid, with no trailing checksum.
    rejectFrame(noChecksum);
    rejectFrame(frame + frame);
    rejectFrame(std::string_view(frame).substr(0, frame.size() - 1));
    frame.back() ^= 1;
    rejectFrame(frame);
    body.back() = 0xd800;
    rejectFrame(checkedFrame(body)); // A valid checksum cannot repair invalid UTF-16.
}

TEST_CASE("body format: migrate v5, compare ordered queries, restore complete history and favorite independently") {
    using namespace winclipboardx;
    FixtureDir tmp;
    const auto path=(tmp.path/L"generated.sqlite").wstring();
    auto db=Database::OpenFile(path,{DatabaseOpenMode::ReadWriteCreate,false});
    db->Execute("PRAGMA encoding='UTF-16le'"); test::CreateLegacyV5Fixture(*db);
    const auto large=sample(150000), medium=sample(4096);
    const std::vector<std::wstring> terms={L"",L"con",L"conn",L"connect",L"absent",L"\u5165\u53e3",L"c_n%",L"%",L"tail",L"legacy.png"};
    std::vector<HistoryQueryPage> before;
    long long id;
    {
        HistoryRepository h(*db); FavoritesRepository f(*db);
        id=h.InsertText(large,L"",false,2); h.InsertText(medium,L"",true,1);
        h.InsertText(L"short",L"",false,3); h.InsertImage(L"legacy.png",L"",L"img",false,4);
        f.ToggleFromHistory(h,id,4);
        // Force LIKE-only answers for the literal, including one across a window boundary.
        db->Execute("UPDATE history_items SET search_terms='' WHERE item_kind='text'");
        for (const auto& q:terms) before.push_back(h.ListPage(0,10,q,std::nullopt,512));
    }
    db.reset(); const auto originalSize=std::filesystem::file_size(path);
    db=Database::OpenFile(path); REQUIRE(scalar(*db,L"PRAGMA user_version")==kCurrentSchemaVersion);
    REQUIRE(scalar(*db,L"SELECT count(*) FROM history_bodies")==1);
    REQUIRE(scalar(*db,L"SELECT count(*) FROM history_items WHERE typeof(text_z)='blob' AND length(text_z)>0")==1);
    REQUIRE(scalar(*db,L"SELECT count(*) FROM favorites WHERE text_content IS NULL AND length(text_z)>0")==1);
    // Measure the actual product upgrade after close/checkpoint, without a test-side VACUUM.
    db.reset(); CHECK(std::filesystem::file_size(path)<originalSize);
    db=Database::OpenFile(path); HistoryRepository h(*db); FavoritesRepository f(*db);
    for (size_t i=0;i<terms.size();++i) equalPage(before[i],h.ListPage(0,10,terms[i],std::nullopt,512));
    auto found=h.FindExactText(large); REQUIRE(found); CHECK(found->id==id);
    auto full=h.LoadSharedPreviewText(id); REQUIRE(full); CHECK(bool(*full==large));
    auto fav=f.GetBySourceHistoryId(id); REQUIRE(fav); CHECK(bool(fav->textContent==large));
    { auto writer=db->Clone(); auto q=writer->Prepare(L"UPDATE history_items SET text_content=? WHERE id=?");
      q.Bind(1, std::wstring(145000,L'y')+L" newword"); q.Bind(2,id); q.Execute(); }
    const auto changed=h.ListPage(0,10,L"newword"); REQUIRE(changed.size()==1); CHECK(changed[0].id==id);
    CHECK(scalar(*db,L"SELECT wc_p32_possible(bits,wc_p32_need('connect',(SELECT spec FROM history_body_dictionary))) "
                     L"FROM history_body_screen WHERE doc=(SELECT doc FROM history_bodies)")==0);
    const auto old=h.ListPage(0,10,L"connect"); REQUIRE(old.size()==1); CHECK(old[0].id!=id);
    { auto q=db->Prepare(L"UPDATE history_items SET text_content=? WHERE id=?"); q.Bind(1,large); q.Bind(2,id); q.Execute(); }
    auto backup=(tmp.path/L"export.sqlite").wstring(); db->BackupToFile(backup);
    { auto copy=Database::OpenForInspection(backup); auto item=HistoryRepository(*copy).GetById(id);
      REQUIRE(item); CHECK(bool(item->textContent==large)); }
    CHECK(h.DeleteById(id)); CHECK(scalar(*db,L"SELECT count(*) FROM history_bodies")==0);
    REQUIRE(f.GetById(fav->id)); CHECK(bool(f.GetById(fav->id)->textContent==large));
    CHECK_FALSE(db->Prepare(L"PRAGMA foreign_key_check").Step());
    db->Execute("INSERT INTO history_fts(history_fts,rank) VALUES('integrity-check',1)");
    db->Execute("INSERT INTO favorites_fts(favorites_fts,rank) VALUES('integrity-check',1)");
}

TEST_CASE("body format: a failed migration rolls back layout, rows and version before clean retry") {
    using namespace winclipboardx;
    FixtureDir tmp; auto path=(tmp.path/L"interrupted.sqlite").wstring();
    auto db=Database::OpenFile(path,{DatabaseOpenMode::ReadWriteCreate,false});
    test::CreateLegacyV5Fixture(*db);
    const auto body=sample(140000); HistoryRepository(*db).InsertText(body,L"",false,1);
    HistoryRepository(*db).InsertText(body,L"",false,2);
    db->Execute("CREATE TRIGGER inject_failure BEFORE UPDATE ON history_items WHEN OLD.id=2 "
                "BEGIN SELECT RAISE(ABORT,'fixture migration fault'); END");
    db.reset(); CHECK_THROWS_AS(Database::OpenFile(path),std::runtime_error);
    db=Database::OpenFile(path,{DatabaseOpenMode::ReadWrite,false});
    CHECK(scalar(*db,L"PRAGMA user_version")==5);
    CHECK(scalar(*db,L"SELECT count(*) FROM pragma_table_info('history_items') WHERE name='text_z'")==0);
    CHECK(scalar(*db,L"SELECT count(*) FROM sqlite_master WHERE name='history_bodies'")==0);
    auto match=db->Prepare(L"SELECT count(*) FROM history_items WHERE text_content=?"); match.Bind(1,body);
    REQUIRE(match.Step()); CHECK(match.ColumnInt(0)==2); match.Reset();
    db->Execute("DROP TRIGGER inject_failure"); EnsureSchema(*db);
    CHECK(scalar(*db,L"PRAGMA user_version")==kCurrentSchemaVersion); CHECK(scalar(*db,L"SELECT count(*) FROM history_bodies")==2);
    const auto merged=DataMaintenanceService(*db).MergeExactTextHistory(); CHECK(merged.removedRows==1);
    REQUIRE(scalar(*db,L"SELECT count(*) FROM history_bodies")==1);
    auto survivor=HistoryRepository(*db).FindExactText(body); REQUIRE(survivor); CHECK(bool(survivor->textContent==body));
    db->Execute(("PRAGMA user_version=" + std::to_string(kCurrentSchemaVersion+1)).c_str());
    CHECK_THROWS_AS(EnsureSchema(*db),std::runtime_error);
    CHECK(scalar(*db,L"PRAGMA user_version")==kCurrentSchemaVersion+1);
}

TEST_CASE("body format: threshold, update, nested rollback, missing and corrupt frames") {
    using namespace winclipboardx;
    auto db=Database::OpenInMemory(); HistoryRepository h(*db);
    const std::wstring boundary(131072,L'a'); const auto id=h.InsertText(boundary,L"",false,10);
    CHECK(scalar(*db,L"SELECT count(*) FROM history_bodies")==0);
    const auto update=[&](const std::wstring& s){auto q=db->Prepare(L"UPDATE history_items SET text_content=? WHERE id=?");q.Bind(1,s);q.Bind(2,id);q.Execute();};
    const auto large=boundary+L'b'; update(large); REQUIRE(scalar(*db,L"SELECT count(*) FROM history_bodies")==1);
    db->Execute("SAVEPOINT check_body"); update(L"xy"); CHECK(scalar(*db,L"SELECT count(*) FROM history_bodies")==0);
    db->Execute("ROLLBACK TO check_body; RELEASE check_body"); auto value=h.ReadPreviewText(id); REQUIRE(value); CHECK(bool(*value==large));
    db->Execute("SAVEPOINT corrupt; UPDATE history_bodies SET frame=x'1234'"); CHECK_THROWS_AS(h.GetById(id),std::runtime_error);
    CHECK_THROWS_AS(h.LoadSharedPreviewText(id), std::runtime_error);
    db->Execute("ROLLBACK TO corrupt; RELEASE corrupt; SAVEPOINT missing; DELETE FROM history_bodies");
    CHECK_THROWS_AS(h.LoadSharedPreviewText(id), std::runtime_error);
    CHECK_THROWS_AS(h.GetById(id),std::runtime_error); db->Execute("ROLLBACK TO missing; RELEASE missing");
    auto nul=sample(4096); nul+=L'\0'; nul+=L"hiddenneedle"; update(nul);
    auto text=h.ReadPreviewText(id); REQUIRE(text); CHECK(bool(*text==nul));
    CHECK(scalar(*db,L"SELECT wc_contains(text_z,'hiddenneedle') FROM history_items")==0);
    update(L"short"); CHECK(scalar(*db,L"SELECT text_z IS NULL AND text_content='short' FROM history_items")==1);
}

TEST_CASE("body format: legacy unusual storage classes round trip without normalization") {
    using namespace winclipboardx;
    for (const auto enc : {"PRAGMA encoding='UTF-8'", "PRAGMA encoding='UTF-16le'", "PRAGMA encoding='UTF-16be'"}) {
        auto db=Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate,false});
        db->Execute(enc); test::CreateLegacyV5Fixture(*db);
        db->Execute("INSERT INTO history_items(id,item_kind,text_content,dedup_key,order_rank,created_at,updated_at) VALUES"
            "(1,'text',NULL,'k',0,0,0),(2,'text',x'0000FF','k',0,0,0),(3,'text',CAST(x'FF' AS TEXT)||printf('%01024d',1),'k',0,0,0),"
            "(4,'text',printf('%02048d',0),'k',0,0,0)");
        db->Execute("CREATE TEMP TABLE oracle AS SELECT id,typeof(text_content) AS t,hex(CAST(text_content AS BLOB)) AS v FROM history_items");
        EnsureSchema(*db);
        CHECK(scalar(*db,L"SELECT count(*) FROM (SELECT id,CASE WHEN text_z IS NULL THEN text_content ELSE wc_unpack(text_z) END AS b FROM history_items) "
              L"JOIN oracle USING(id) WHERE typeof(b)=t AND hex(CAST(b AS BLOB))=v")==4);
    }
}

TEST_CASE("schema 7 preserves sparse favorite FTS hits, stored bytes and triggers through compaction") {
    using namespace winclipboardx;
    FixtureDir tmp;
    const auto path = (tmp.path/L"sparse-v6.sqlite").wstring();
    auto db = Database::OpenFile(path,{DatabaseOpenMode::ReadWriteCreate,false});
    test::CreateLegacyV5Fixture(*db);
    test::MigrateV5FixtureToV6(*db);
    db->Execute(
        "INSERT INTO history_items(id,item_kind,dedup_key,order_rank,created_at,updated_at) VALUES(21,'image','key',1,1,1);"
        "INSERT INTO favorites(rowid,id,title,item_kind,text_content,search_terms,order_rank,created_at,updated_at) VALUES"
        "(-9,NULL,'a','text',x'00FF','needle',1,1,1),(5,NULL,'b','image',NULL,'needle',3,1,1),"
        "(11,x'00FF','c','text',printf('%04096d',0),'needle',2,1,1),"
        "(27,'deleted','d','image',NULL,'needle',4,1,1),(4000000000,'last','e','image',NULL,'other',4,1,1);"
        "DELETE FROM favorites WHERE rowid=27; UPDATE favorites SET source_history_id=21 WHERE rowid=11");
    const auto hits = [&](const std::wstring& term) {
        std::vector<long long> result;
        auto q = db->Prepare(L"SELECT f.rowid FROM favorites_fts JOIN favorites f ON f.rowid=favorites_fts.rowid "
            L"WHERE favorites_fts MATCH ? ORDER BY f.order_rank DESC,f.rowid");
        q.Bind(1,term); while (q.Step()) result.push_back(q.ColumnInt64(0));
        return result;
    };
    const auto frame = [&] {
        auto q = db->Prepare(L"SELECT hex(text_z) FROM favorites WHERE rowid=11 AND text_content IS NULL");
        REQUIRE(q.Step()); return q.ColumnText(0);
    };
    const auto stored = frame(); REQUIRE_FALSE(stored.empty());
    const auto before = hits(L"needle"); const std::vector<long long> ordered{5,11,-9}; REQUIRE(before == ordered);
    const auto fragment = [&] { db->Execute("CREATE TABLE scratch(x); INSERT INTO scratch VALUES(zeroblob(1048576)); DROP TABLE scratch"); };
    fragment();
    db.reset(); const auto originalSize = std::filesystem::file_size(path);
    db = Database::OpenFile(path); // Normal v6 open: migration commits, then VACUUM once despite holes.
    REQUIRE(scalar(*db,L"PRAGMA user_version") == 7); CHECK(std::filesystem::file_size(path) < originalSize);
    CHECK_FALSE(CompactBodyStore(*db)); CHECK(hits(L"needle") == before); CHECK(frame() == stored);
    CHECK(scalar(*db,L"SELECT count(*) FROM favorites WHERE fts_id=rowid AND fts_id IN(-9,5,11,4000000000)")==4);
    CHECK(scalar(*db,L"SELECT count(*) FROM favorites WHERE id IS NULL")==2);
    CHECK(scalar(*db,L"SELECT count(*) FROM favorites WHERE rowid=-9 AND text_content IS x'00FF'")==1);
    CHECK(scalar(*db,L"SELECT count(*) FROM favorites WHERE id IS x'00FF' AND source_history_id=21")==1);
    CHECK_THROWS_AS(db->Execute("UPDATE favorites SET id=x'00FF' WHERE rowid=5"), std::runtime_error);
    fragment(); db.reset(); db = Database::OpenFile(path); // A v7 reopen must not consume this opportunity.
    db->Execute("BEGIN"); CHECK_THROWS_AS(CompactBodyStore(*db),std::runtime_error); db->Execute("ROLLBACK");
    REQUIRE(CompactBodyStore(*db)); CHECK(hits(L"needle") == before); CHECK(frame() == stored);
    db->Execute("INSERT INTO favorites(fts_id,id,title,item_kind,text_content,search_terms,order_rank,created_at,updated_at) "
        "VALUES(61,'new','new','text',printf('%04096d',1),'fresh',0,0,0)");
    CHECK(hits(L"fresh") == std::vector<long long>{61});
    CHECK(scalar(*db,L"SELECT text_content IS NULL AND length(text_z)>0 FROM favorites WHERE rowid=61")==1);
    db->Execute("UPDATE favorites SET fts_id=62 WHERE fts_id=61");
    CHECK(hits(L"fresh") == std::vector<long long>{62});
    db->Execute("UPDATE favorites SET search_terms='changed',text_content='short' WHERE rowid=62");
    CHECK(hits(L"fresh").empty()); CHECK(hits(L"changed") == std::vector<long long>{62});
    CHECK(scalar(*db,L"SELECT text_z IS NULL AND text_content='short' FROM favorites WHERE fts_id=62")==1);
    db->Execute("DELETE FROM favorites WHERE fts_id=62; DELETE FROM history_items WHERE id=21");
    CHECK(hits(L"changed").empty()); CHECK(hits(L"needle") == before);
    CHECK(scalar(*db,L"SELECT source_history_id IS NULL FROM favorites WHERE rowid=11")==1);
    db->Execute("INSERT INTO favorites_fts(favorites_fts,rank) VALUES('integrity-check',1)");
}

TEST_CASE("schema 7 refuses unknown favorite layouts and never compacts implicit favorite rowids") {
    using namespace winclipboardx;
    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate,false});
    test::CreateLegacyV5Fixture(*db);
    db->Execute("ALTER TABLE favorites ADD COLUMN unrecognized BLOB; "
        "INSERT INTO favorites(rowid,id,title,item_kind,order_rank,created_at,updated_at,unrecognized) "
        "VALUES (17,NULL,'a','image',0,0,0,x'00FF')");
    CHECK_THROWS_AS(EnsureSchema(*db),std::runtime_error);
    CHECK(scalar(*db,L"PRAGMA user_version")==5);
    CHECK(scalar(*db,L"SELECT count(*) FROM favorites WHERE rowid=17 AND id IS NULL AND unrecognized IS x'00FF'")==1);
    db->Execute("PRAGMA user_version=7"); // A forged version alone cannot authorize VACUUM.
    CHECK_THROWS_AS(EnsureSchema(*db),std::runtime_error);
    CHECK_THROWS_AS(CompactBodyStore(*db),std::runtime_error);
}
