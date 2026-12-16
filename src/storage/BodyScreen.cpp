#include "BodyScreen.h"
#include "Database.h"
#include "core/OffsetSet.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

#if (defined(__SSE2__) || defined(_M_X64)) && WCHAR_MAX == 0xffff
#include <cstring>
#include <emmintrin.h>
#ifdef _MSC_VER
#include <intrin.h>
#endif
#endif

struct sqlite3_context;
struct sqlite3_value;

namespace winclipboardx {
namespace {
using Scalar = void (*)(sqlite3_context*, int, sqlite3_value**);
using Destroy = void (*)(void*);
constexpr int kText = 3, kBlob = 4;
constexpr int kRadix = 36, kDomain = kRadix * kRadix * kRadix, kSlots = 512;
constexpr size_t kBlock = 256, kOverlap = 63, kLongBytes = 256 * 1024;
using Mask = std::array<unsigned char, kSlots / 8>;
constexpr char kAlphabet[] = "0123456789abcdefghijklmnopqrstuvwxyz";

// Only DLL exports are process-wide. All dictionary data comes from the current
// SQL snapshot, so clone/open/rollback never requires rebuilding C++ state.
template<class T> T Proc(HMODULE m, const char* name) {
    const auto p = GetProcAddress(m, name);
    if (!p) throw std::runtime_error(std::string("Missing SQLite symbol: ") + name);
    return reinterpret_cast<T>(p);
}
struct Api {
    HMODULE module;
    int (*create)(sqlite3*, const char*, int, int, void*, Scalar, Scalar, void (*)(sqlite3_context*), Destroy);
    int (*type)(sqlite3_value*);
    const unsigned char* (*text)(sqlite3_value*);
    const void* (*text16)(sqlite3_value*);
    const void* (*blob)(sqlite3_value*);
    int (*bytes)(sqlite3_value*);
    int (*bytes16)(sqlite3_value*);
    void (*resultBlob)(sqlite3_context*, const void*, int, Destroy);
    void (*resultInt)(sqlite3_context*, int);
    void (*nomem)(sqlite3_context*);
    void (*error)(sqlite3_context*, const char*, int);
    void* (*getAux)(sqlite3_context*, int);
    void (*setAux)(sqlite3_context*, int, void*, Destroy);
};
const Api& Exports(HMODULE module = nullptr) {
    static const Api a{module,
        Proc<decltype(Api::create)>(module, "sqlite3_create_function_v2"),
        Proc<decltype(Api::type)>(module, "sqlite3_value_type"),
        Proc<decltype(Api::text)>(module, "sqlite3_value_text"),
        Proc<decltype(Api::text16)>(module, "sqlite3_value_text16"),
        Proc<decltype(Api::blob)>(module, "sqlite3_value_blob"),
        Proc<decltype(Api::bytes)>(module, "sqlite3_value_bytes"),
        Proc<decltype(Api::bytes16)>(module, "sqlite3_value_bytes16"),
        Proc<decltype(Api::resultBlob)>(module, "sqlite3_result_blob"),
        Proc<decltype(Api::resultInt)>(module, "sqlite3_result_int"),
        Proc<decltype(Api::nomem)>(module, "sqlite3_result_error_nomem"),
        Proc<decltype(Api::error)>(module, "sqlite3_result_error"),
        Proc<decltype(Api::getAux)>(module, "sqlite3_get_auxdata"),
        Proc<decltype(Api::setAux)>(module, "sqlite3_set_auxdata")};
    return a;
}
int Digit(wchar_t c) noexcept {
    static constexpr auto map = [] {
        std::array<signed char, 128> values{};
        for (auto& v : values) v = -1;
        for (int i = 0; i < 10; ++i) values['0' + i] = static_cast<signed char>(i);
        for (int i = 0; i < 26; ++i) values['A' + i] = values['a' + i] = static_cast<signed char>(i + 10);
        return values;
    }();
    return c < map.size() ? map[c] : -1;
}
template<class F> void VisitGrams(std::wstring_view s, F visit) {
    // Keep the last digit to slide one position without dividing by 36 squared.
    int tail = 0, previous = 0, count = 0;
    for (wchar_t c : s) {
        if (!c) break; // SQLite's default LIKE sees only the prefix before NUL.
        const int d = Digit(c);
        if (d < 0) { tail = previous = count = 0; continue; }
        const int key = tail * kRadix + d;
        if (count == 2) visit(key); else ++count;
        tail = previous * kRadix + d;
        previous = d;
    }
}
// Summary clips long bodies at the first NUL before splitting them into windows.
// Only ASCII can form a trigram, so both halves of a surrogate pair are separators.
template<class F> void VisitWindowGrams(std::wstring_view text, F visit) {
#if (defined(__SSE2__) || defined(_M_X64)) && WCHAR_MAX == 0xffff
    static_assert(kDomain <= 65536);
    const auto zero = _mm_setzero_si128();
    auto previousValid = zero;
    auto previousDigits = zero;
    size_t pos = 0;
    for (; text.size() - pos >= 8; pos += 8) {
        __m128i units;
        std::memcpy(&units, text.data() + pos, sizeof(units));
        // Test digits before folding: U+0010..U+0019 would otherwise become digits.
        const auto number = _mm_sub_epi16(units, _mm_set1_epi16('0'));
        const auto letter = _mm_sub_epi16(_mm_or_si128(units, _mm_set1_epi16(0x20)), _mm_set1_epi16('a'));
        const auto isNumber = _mm_cmpeq_epi16(_mm_subs_epu16(number, _mm_set1_epi16(9)), zero);
        const auto isLetter = _mm_cmpeq_epi16(_mm_subs_epu16(letter, _mm_set1_epi16(25)), zero);
        const auto valid = _mm_or_si128(isNumber, isLetter);
        const auto digits = _mm_or_si128(_mm_and_si128(number, isNumber),
                                         _mm_and_si128(_mm_add_epi16(letter, _mm_set1_epi16(10)), isLetter));

        // Low two bits come from the previous group. Bit i of starts names
        // the trigram ending at current lane i, including both crossing cases.
        const unsigned lanes = _mm_movemask_epi8(_mm_packs_epi16(previousValid, valid)) >> 6;
        unsigned starts = lanes & (lanes >> 1) & (lanes >> 2);
        if (starts) {
            const auto first = _mm_or_si128(_mm_srli_si128(previousDigits, 12), _mm_slli_si128(digits, 4));
            const auto second = _mm_or_si128(_mm_srli_si128(previousDigits, 14), _mm_slli_si128(digits, 2));
            const auto keys = _mm_add_epi16(digits, _mm_add_epi16(
                _mm_mullo_epi16(first, _mm_set1_epi16(kRadix * kRadix)),
                _mm_mullo_epi16(second, _mm_set1_epi16(kRadix))));
            alignas(16) std::uint16_t values[8];
            std::memcpy(values, &keys, sizeof(keys));
            do {
#ifdef _MSC_VER
                unsigned long lane;
                _BitScanForward(&lane, starts);
#else
                const auto lane = __builtin_ctz(starts);
#endif
                visit(values[lane]);
                starts &= starts - 1;
            } while (starts);
        }
        previousValid = valid;
        previousDigits = digits;
    }
    if (pos == text.size()) return;
    // Two old units complete crossing triples but cannot repeat an emitted one.
    if (pos) text.remove_prefix(pos - 2);
#endif
    VisitGrams(text, visit);
}
std::wstring Train(Database& db) {
    std::vector<long long> frequency(kDomain);
    std::vector<bool> seen(kDomain);
    std::vector<int> touched;
    auto rows = db.Prepare(L"SELECT text_content FROM history_items WHERE item_kind='text' AND typeof(text_content)='text'");
    while (rows.Step()) {
        touched.clear();
        VisitGrams(rows.ColumnText(0), [&](int key) {
            if (!seen[key]) { seen[key] = true; touched.push_back(key); ++frequency[key]; }
        });
        for (int key : touched) seen[key] = false;
    }
    std::vector<int> keys;
    for (int i = 0; i < kDomain; ++i) if (frequency[i]) keys.push_back(i);
    if (keys.empty()) return L"H1:"; // No private seed needed: hash every possible gram.
    const auto n = (std::min)(keys.size(), static_cast<size_t>(kSlots));
    std::partial_sort(keys.begin(), keys.begin() + n, keys.end(), [&](int x, int y) {
        return frequency[x] != frequency[y] ? frequency[x] > frequency[y] : x < y;
    });
    std::wstring result = L"D1:";
    for (size_t i = 0; i < n; ++i) {
        const int g = keys[i];
        result += kAlphabet[g / (kRadix * kRadix)];
        result += kAlphabet[(g / kRadix) % kRadix];
        result += kAlphabet[g % kRadix];
    }
    return result;
}
struct Dictionary {
    bool hashed = false;
    std::vector<short> slots;
    bool Decode(std::string_view s) {
        if (s == "H1:") { hashed = true; return true; }
        if (s.substr(0, 3) != "D1:" || s.size() <= 3 || s.size() > 3 + kSlots * 3 || s.size() % 3) return false;
        slots.assign(kDomain, -1);
        for (size_t i = 3; i < s.size(); i += 3) {
            int g = 0;
            for (size_t j = i; j < i + 3; ++j) {
                int d = Digit(static_cast<unsigned char>(s[j]));
                if (d < 0 || s[j] != kAlphabet[d]) return false;
                g = g * kRadix + d;
            }
            if (slots[g] >= 0) return false;
            slots[g] = static_cast<short>((i - 3) / 3);
        }
        return true;
    }
    template<bool Window> void Include(Mask& bits, std::wstring_view text) const {
        const auto scan = [&](auto visit) {
            if constexpr (Window) VisitWindowGrams(text, visit);
            else VisitGrams(text, visit);
        };
        if (hashed) {
            scan([&bits](int g) {
                const auto slot = (static_cast<uint32_t>(g) * 2654435761u) >> 23;
                bits[slot >> 3] |= static_cast<unsigned char>(1u << (slot & 7));
            });
        } else {
            scan([&bits, table = slots.data()](int g) {
                const int slot = table[g];
                if (slot >= 0) bits[slot >> 3] |= static_cast<unsigned char>(1u << (slot & 7));
            });
        }
    }
    Mask Bits(std::wstring_view text) const {
        Mask bits{};
        Include<false>(bits, text);
        return bits;
    }
};

// Both UDFs use (text, dictionary). SQLite can discard auxdata at any time;
// retain the new object until after use, then hand ownership to the VM.
template<class F> void WithDictionary(sqlite3_context* ctx, sqlite3_value** v, F run) noexcept {
    const auto& a = Exports();
    try {
        if (a.type(v[0]) != kText || a.type(v[1]) != kText) return; // NULL = unknown
        std::unique_ptr<Dictionary> owned;
        auto* dict = static_cast<const Dictionary*>(a.getAux(ctx, 1));
        if (!dict) {
            auto* p = reinterpret_cast<const char*>(a.text(v[1]));
            if (!p) throw std::bad_alloc();
            owned = std::make_unique<Dictionary>();
            if (!owned->Decode({p, static_cast<size_t>(a.bytes(v[1]))})) return;
            dict = owned.get();
        }
        static_assert(sizeof(wchar_t) == 2, "SQLite native UTF-16 required");
        const auto* p = static_cast<const wchar_t*>(a.text16(v[0]));
        if (!p) throw std::bad_alloc();
        run(*dict, std::wstring_view(p, static_cast<size_t>(a.bytes16(v[0])) / 2));
        if (owned) a.setAux(ctx, 1, owned.release(), [](void* d) { delete static_cast<Dictionary*>(d); });
    } catch (const std::bad_alloc&) { a.nomem(ctx); }
      catch (...) { a.error(ctx, "Body screen could not be built", -1); }
}
void ReturnBlob(sqlite3_context* ctx, const unsigned char* p, size_t n) {
    Exports().resultBlob(ctx, p, static_cast<int>(n), reinterpret_cast<Destroy>(static_cast<intptr_t>(-1)));
}
// Advance by Unicode scalar positions, as in the reference implementation. An
// unpaired surrogate is a single non-ASCII separator, never part of a gram.
size_t Advance(std::wstring_view text, size_t pos, size_t count) {
    while (pos < text.size() && count) {
#if (defined(__SSE2__) || defined(_M_X64)) && WCHAR_MAX == 0xffff
        if (count >= 8 && text.size() - pos >= 8) {
            __m128i units;
            std::memcpy(&units, text.data() + pos, sizeof(units));
            const auto high = _mm_cmpeq_epi16(_mm_srli_epi16(units, 10), _mm_set1_epi16(0xd800 >> 10));
            if (!_mm_movemask_epi8(high)) {
                pos += 8;
                count -= 8;
                continue;
            }
        }
#endif
        --count;
        const auto c = text[pos++];
        if (c >= 0xd800 && c <= 0xdbff && pos < text.size() && text[pos] >= 0xdc00 && text[pos] <= 0xdfff) ++pos;
    }
    return pos;
}
void Summary(sqlite3_context* ctx, int, sqlite3_value** v) noexcept {
    WithDictionary(ctx, v, [&](const Dictionary& dict, std::wstring_view text) {
        if (text.size() <= kLongBytes / 2) {
            const auto bits = dict.Bits(text);
            ReturnBlob(ctx, bits.data(), bits.size());
            return;
        }
        text = text.substr(0, text.find(L'\0'));
        Mask doc{};
        // An extra marker byte distinguishes a qualifying but NUL-leading body
        // (zero windows, empty BLOB) from a short body (no block summary, NULL).
        std::vector<unsigned char> result(doc.size() + 1);
        static_assert(kOverlap >= 2 && kOverlap < kBlock);
        // Input length is bounded by SQLite's signed 32-bit byte count.
        // Each 256 scalars adds at most 64 bytes after the 65-byte header.
        OffsetSet<std::uint32_t> seen;
        Mask overlap{};
        size_t shared = 0; // End of the prefix already represented by overlap.
        for (size_t start = 0, next; start < text.size(); start = next) {
            next = Advance(text, shared, start ? kBlock - kOverlap : kBlock);
            const auto end = Advance(text, next, kOverlap);
            auto mask = overlap;
            // Trigrams are ASCII only. Two UTF-16 units on each side cover
            // every crossing gram, even when a boundary is near a surrogate pair.
            const auto from = shared - start >= 2 ? shared - 2 : start;
            const auto to = std::min(end, next + 2);
            dict.Include<true>(mask, text.substr(from, to - from));
            overlap = {};
            dict.Include<true>(overlap, text.substr(next, end - next));
            shared = end;
            for (size_t i = 0; i < mask.size(); ++i) mask[i] |= overlap[i];
            const std::string_view bytes(reinterpret_cast<const char*>(mask.data()), mask.size());
            const auto hash = static_cast<std::uint32_t>(std::hash<std::string_view>{}(bytes));
            if (!seen.Insert(hash, static_cast<std::uint32_t>(result.size()), [&](std::uint32_t offset) {
                return std::equal(mask.begin(), mask.end(), result.data() + offset);
            })) continue;
            for (size_t i = 0; i < doc.size(); ++i) doc[i] |= mask[i];
            result.insert(result.end(), mask.begin(), mask.end());
        }
        std::copy(doc.begin(), doc.end(), result.begin());
        ReturnBlob(ctx, result.data(), result.size());
    });
}
void Need(sqlite3_context* ctx, int, sqlite3_value** v) noexcept {
    WithDictionary(ctx, v, [&](const Dictionary& dict, std::wstring_view q) {
        if (q.size() < 3 || q.size() > 64 || !std::all_of(q.begin(), q.end(), [](wchar_t c) { return Digit(c) >= 0; })) return;
        const auto mask = dict.Bits(q);
        if (mask != Mask{}) ReturnBlob(ctx, mask.data(), mask.size());
    });
}
void Possible(sqlite3_context* ctx, int, sqlite3_value** v) noexcept {
    const auto& a = Exports();
    if (a.type(v[0]) != kBlob || a.type(v[1]) != kBlob || a.bytes(v[1]) != sizeof(Mask)) {
        a.resultInt(ctx, 1); return;
    }
    int bytes = a.bytes(v[0]);
    if (bytes <= 0 || bytes % sizeof(Mask)) { a.resultInt(ctx, 1); return; }
    const auto* masks = static_cast<const unsigned char*>(a.blob(v[0]));
    const auto* need = static_cast<const unsigned char*>(a.blob(v[1]));
    if (!masks || !need) { a.nomem(ctx); return; }
    for (size_t offset = 0; offset < static_cast<size_t>(bytes); offset += sizeof(Mask)) {
        size_t i = 0;
        while (i < sizeof(Mask) && (masks[offset+i] & need[i]) == need[i]) ++i;
        if (i == sizeof(Mask)) { a.resultInt(ctx, 1); return; }
    }
    a.resultInt(ctx, 0);
}

// OFFSET prevents subquery flattening: generate the potentially expensive
// summary once, split it into separately readable document and block columns.
std::string InsertEvidence(bool trigger) {
    const std::string prefix = trigger ? "NEW." : "h.";
    return "INSERT INTO history_body_screen(doc,bits,blocks) "
           "SELECT doc,substr(payload,1,64),CASE WHEN length(payload)=65 THEN X'' WHEN length(payload)>65 THEN substr(payload,66) END FROM (SELECT " +
        prefix + "id AS doc,wc_p32_summary(" + prefix + "text_content,(SELECT spec FROM history_body_dictionary WHERE singleton=1)) AS payload " +
        (trigger ? "" : "FROM history_items AS h ") + "WHERE " + prefix + "item_kind='text' AND typeof(" + prefix +
        "text_content)='text' LIMIT -1 OFFSET 0) WHERE payload IS NOT NULL;";
}
} // namespace

void RegisterBodyScreen(sqlite3* db, HMODULE module) {
    const auto& a = Exports(module);
    if (a.module != module) throw std::runtime_error("Inconsistent SQLite module for body screen");
    const auto add = [&](const char* name, Scalar f) {
        // SQLITE_UTF16 | SQLITE_DETERMINISTIC | SQLITE_INNOCUOUS; summaries run inside triggers.
        if (a.create(db, name, 2, 4 | 0x800 | 0x200000, nullptr, f, nullptr, nullptr, nullptr) != 0)
            throw std::runtime_error("Cannot register body screen function");
    };
    add("wc_p32_summary", Summary);
    add("wc_p32_need", Need);
    add("wc_p32_possible", Possible);
}
void CreateBodyScreen(Database& db) {
    const auto dictionary = Train(db);
    db.Execute("CREATE TABLE history_body_dictionary(singleton INTEGER PRIMARY KEY CHECK(singleton=1),spec TEXT NOT NULL);"
               "CREATE TABLE history_body_screen(doc INTEGER PRIMARY KEY,bits BLOB NOT NULL CHECK(length(bits)=64),"
               "blocks BLOB CHECK(length(blocks)%64=0));");
    auto write = db.Prepare(L"INSERT INTO history_body_dictionary(singleton,spec) VALUES(1,?)");
    write.Bind(1, dictionary);
    write.Execute();
    // A changed mapping cannot be paired with existing masks, even via REPLACE.
    db.Execute("CREATE TRIGGER history_body_dictionary_bi BEFORE INSERT ON history_body_dictionary WHEN EXISTS(SELECT 1 FROM history_body_dictionary) BEGIN SELECT RAISE(ABORT,'Body dictionary is immutable'); END;"
               "CREATE TRIGGER history_body_dictionary_bu BEFORE UPDATE ON history_body_dictionary BEGIN SELECT RAISE(ABORT,'Body dictionary is immutable'); END;"
               "CREATE TRIGGER history_body_dictionary_ad AFTER DELETE ON history_body_dictionary BEGIN DELETE FROM history_body_screen; END;"
               "CREATE TRIGGER history_body_screen_ad AFTER DELETE ON history_items BEGIN DELETE FROM history_body_screen WHERE doc=OLD.id; END;"
               "CREATE TRIGGER history_body_screen_id BEFORE UPDATE OF id,rowid,_rowid_,oid ON history_items WHEN OLD.id<>NEW.id BEGIN DELETE FROM history_body_screen WHERE doc IN(OLD.id,NEW.id); END;");
    db.Execute(InsertEvidence(false).c_str());
}
std::string BodyScreenRefreshSql() {
    return "DELETE FROM history_body_screen WHERE doc=NEW.id;" + InsertEvidence(true);
}

BodyScreenMask ReadBodyScreenMask(Database& db, const std::wstring& word) {
    auto query = db.Prepare(L"SELECT COALESCE(wc_p32_need(?1,"
                            L"(SELECT spec FROM history_body_dictionary WHERE singleton=1)),X'')");
    query.Bind(1, word);
    if (!query.Step()) return {};
    const auto bytes = query.ColumnBlob(0);
    if (bytes.size() != sizeof(Mask)) return {};
    BodyScreenMask mask{std::string(bytes)};
    // Summary ORs the block masks into the document mask. A single
    // required bit present in the document is present in some block.
    bool found = false;
    for (unsigned char byte : mask.bytes) {
        if (!byte) continue;
        if (found || (byte & (byte - 1))) {
            mask.checkBlocks = true;
            break;
        }
        found = true;
    }
    return mask;
}

std::wstring BodyScreenMayContainSql(const std::wstring& idExpr, const std::wstring& literalExpr,
                                    const BodyScreenMask* mask) {
    if (mask) {
        if (mask->bytes.empty()) return L"1";
        const auto check = mask->checkBlocks
            ? L"CASE WHEN NOT wc_p32_possible(bits,:body_mask) THEN 0 ELSE wc_p32_possible(blocks,:body_mask) END"
            : L"wc_p32_possible(bits,:body_mask)";
        return std::wstring(L"COALESCE((SELECT ") + check + L" FROM history_body_screen WHERE doc=(" + idExpr + L")),1)";
    }
    // CASE avoids loading a long block BLOB if the independent document mask excludes the literal.
    return L"COALESCE((SELECT CASE WHEN required IS NULL THEN 1 WHEN NOT wc_p32_possible(wc_p32_row.bits,required) THEN 0 "
           L"ELSE wc_p32_possible(wc_p32_row.blocks,required) END FROM history_body_screen AS wc_p32_row CROSS JOIN "
           L"(SELECT wc_p32_need(" + literalExpr + L",(SELECT spec FROM history_body_dictionary WHERE singleton=1)) AS required "
           L"LIMIT 1 OFFSET 0) WHERE wc_p32_row.doc=(" + idExpr + L")),1)";
}
} // namespace winclipboardx
