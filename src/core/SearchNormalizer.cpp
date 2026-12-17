#include "core/SearchNormalizer.h"
#include "core/OffsetSet.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <functional>
#include <limits>
#include <set>
#include <string_view>
#include <type_traits>
#include <utility>

#if (defined(__SSE2__) || defined(_M_X64)) && WCHAR_MAX == 0xffff
#include <emmintrin.h>
#endif

namespace winclipboardx {
namespace {

// The index and query tokenizers accept the same ASCII alphabet.
enum class AsciiKind : unsigned char { Other, Separator, Word };
constexpr auto kAsciiClass = [] {
    std::array<AsciiKind, 128> table{};
    for (auto ch : std::wstring_view(L"abcdefghijklmnopqrstuvwxyz0123456789_")) table[ch] = AsciiKind::Word;
    for (auto ch : std::wstring_view(L"+#./\\:-")) table[ch] = AsciiKind::Separator;
    return table;
}();

bool IsAsciiWordChar(const wchar_t ch) {
    return ch < kAsciiClass.size() && kAsciiClass[ch] == AsciiKind::Word;
}

bool IsAsciiSegmentChar(const wchar_t ch) {
    return ch < kAsciiClass.size() && kAsciiClass[ch] != AsciiKind::Other;
}

bool IsWhitespaceLike(const wchar_t ch) {
    return ch == L' ' ||
        ch == L'\t' ||
        ch == L'\r' ||
        ch == L'\n' ||
        ch == 0x3000;
}

bool IsCjkCharacter(const wchar_t ch) {
    const auto codePoint = static_cast<std::uint32_t>(ch);
    return (codePoint >= 0x3400 && codePoint <= 0x4DBF) ||
        (codePoint >= 0x4E00 && codePoint <= 0x9FFF) ||
        (codePoint >= 0xF900 && codePoint <= 0xFAFF);
}

struct QueryTerms {
    std::set<std::wstring, std::less<>> seen;
    std::wstring joined;

    void Add(std::wstring_view token) {
        if (token.empty()) return;
        auto pos = seen.lower_bound(token);
        if (pos != seen.end() && *pos == token) return;
        seen.emplace_hint(pos, token);
        if (!joined.empty()) joined.push_back(L' ');
        joined.append(token);
    }
};

// OffsetSet compares the complete hash before calling the equality predicate.
// Reserve the high hash bit for CJK so a packed key can never be read as an
// ASCII offset. Both use the original slot size and the same low probe bits.
template<class Size>
struct IndexTerms {
    explicit IndexTerms(size_t slots) : seen(slots) {}
    std::wstring joined;
    OffsetSet<Size> seen;
    static constexpr Size kCjkTag = Size{1} << (std::numeric_limits<Size>::digits - 1);

    static std::uint32_t ShortKey(std::wstring_view token) {
        std::uint32_t word = static_cast<std::uint32_t>(token[0]);
        if (token.size() == 2) word |= static_cast<std::uint32_t>(token[1]) << 16;
        return word;
    }

    static Size MixShortKey(std::uint32_t word) {
        word *= 0x9e3779b1u;
        return word ^ (word >> 16);
    }

    void Append(std::wstring_view token) {
        if (!joined.empty()) joined.push_back(L' ');
        joined.append(token);
    }

    void AddCjk(std::wstring_view token) {
        // IsCjkCharacter admits only nonzero BMP units. Zero in the upper
        // half denotes a single, and the whole key is never the empty slot.
        const auto key = ShortKey(token);
        if (seen.Insert(MixShortKey(key) | kCjkTag, key, [key](Size stored) { return stored == key; }))
            Append(token);
    }

    void Add(std::wstring_view token) {
        if (token.empty()) return;
        const Size hash = token.size() <= 2 ? MixShortKey(ShortKey(token))
                                            : static_cast<Size>(std::hash<std::wstring_view>{}(token));
        const auto start = joined.size() + (joined.empty() ? 1 : 2);
        const bool inserted = seen.Insert(hash & ~kCjkTag, static_cast<Size>(start), [&](Size stored) {
            const auto rest = std::wstring_view(joined).substr(stored - 1);
            // Check the entire word and its boundary, even on a hash match.
            return rest.size() >= token.size() && (rest.size() == token.size() || rest[token.size()] == L' ') &&
                   rest.substr(0, token.size()) == token;
        });
        if (inserted) Append(token);
    }
};

wchar_t NormalizeCodepoint(wchar_t ch) {
    if (ch >= 0xFF01 && ch <= 0xFF5E) ch -= 0xFEE0;
    switch (ch) {
        case L'。': return L'.';
        case L'【': return L'[';
        case L'】': return L']';
        case L'、': return L'/';
        default: return ch > 127 || (ch >= L'A' && ch <= L'Z') ? std::towlower(ch) : ch;
    }
}

void AddQuerySegment(std::wstring_view segment, QueryTerms& terms) {
    if (std::all_of(segment.begin(), segment.end(), IsAsciiWordChar)) {
        terms.Add(std::wstring(segment) + L'*');
        return;
    }
    // In a query, C++ and C# aliases replace the individual prefix terms.
    constexpr auto separators = L"./\\:-";
    const auto last = segment.find_last_not_of(separators);
    if (last == segment.npos) return;
    const auto prev = last > 0 ? segment.find_last_not_of(separators, last - 1) : segment.npos;
    const bool cpp = segment[last] == L'+' && prev != segment.npos && segment[prev] == L'+';
    const bool sharp = segment[last] == L'#';
    std::wstring compact;
    for (size_t i = 0; i < segment.size();) {
        if (!IsAsciiWordChar(segment[i])) { ++i; continue; }
        const auto start = i++;
        while (i < segment.size() && IsAsciiWordChar(segment[i])) ++i;
        const auto word = segment.substr(start, i - start);
        if (cpp || sharp) compact.append(word);
        else terms.Add(std::wstring(word) + L'*');
    }
    if (!compact.empty()) {
        compact += cpp ? L"pp*" : L"sharp*";
        terms.Add(compact);
    }
}

// Emit each word as we scan it. Compact only the consumed part of the
// normalization buffer so the input and following segments stay intact.
template<class Size>
size_t AddIndexSegment(std::wstring& source, size_t offset, IndexTerms<Size>& terms) {
    // The string terminator bounds the scan. Embedded NUL ends only this segment.
    auto* const text = source.data() + offset;
    size_t i = 0, written = 0;
    // Separators do not count when recognizing a trailing ++ or #.
    wchar_t last = 0, prev = 0;
    for (;;) {
        const auto ch = text[i];
        if (IsAsciiWordChar(ch)) {
            const auto start = i++;
            while (IsAsciiWordChar(text[i])) ++i;
            const std::wstring_view word(text + start, i - start);
            terms.Add(word);
            if (start != written) std::char_traits<wchar_t>::move(text + written, word.data(), word.size());
            written += word.size();
            last = 0;
        } else if (IsAsciiSegmentChar(ch)) {
            if (ch == L'+' || ch == L'#') {
                prev = last;
                last = ch;
            }
            ++i;
        } else break;
    }
    if (written > 2 && written != i) terms.Add(std::wstring_view(text, written));
    if (written && (last == L'#' || (last == L'+' && prev == L'+'))) {
        const std::wstring_view suffix = last == L'#' ? L"sharp" : L"pp";
        // Reuse only consumed punctuation. A short '#' suffix can leave too
        // little space before the next token or the string terminator.
        if (suffix.size() <= i - written) {
            std::char_traits<wchar_t>::copy(text + written, suffix.data(), suffix.size());
            terms.Add({text, written + suffix.size()});
        } else {
            std::wstring alias;
            alias.reserve(written + suffix.size());
            alias.append(text, written).append(suffix);
            terms.Add(alias);
        }
    }
    return i;
}

template<class Terms>
void AddTerms(std::wstring& text, Terms& terms) {
    constexpr bool query = std::is_same_v<Terms, QueryTerms>;
    const std::wstring_view normalized(text);
    for (size_t i = 0; i < normalized.size();) {
        const auto start = i++;
        if (IsCjkCharacter(normalized[start])) {
            if constexpr (query) {
                while (i < normalized.size() && IsCjkCharacter(normalized[i])) ++i;
                if (i == start + 1) terms.Add(normalized.substr(start, 1));
                for (auto j = start; j + 1 < i; ++j) terms.Add(normalized.substr(j, 2));
            } else {
                // Emit singles while finding the end, then pairs in a second
                // pass. Both loops establish the exact view lengths.
                i = start;
                do {
                    terms.AddCjk({normalized.data() + i, 1});
                    ++i;
                } while (i < normalized.size() && IsCjkCharacter(normalized[i]));
                for (auto j = start; j + 1 < i; ++j) terms.AddCjk({normalized.data() + j, 2});
            }
        } else if (IsAsciiSegmentChar(normalized[start])) {
            if constexpr (query) {
                while (i < normalized.size() && IsAsciiSegmentChar(normalized[i])) ++i;
                AddQuerySegment(normalized.substr(start, i - start), terms);
            } else {
                i = start + AddIndexSegment(text, start, terms);
            }
        }
    }
}

size_t IndexChunkEnd(std::wstring_view input, size_t end) {
    while (end < input.size()) {
#if (defined(__SSE2__) || defined(_M_X64)) && WCHAR_MAX == 0xffff
        if (input.size() - end >= 8) {
            __m128i ch;
            std::memcpy(&ch, input.data() + end, sizeof(ch));
            // Whitespace is U+3000 or at most U+0020. Check possible hits exactly.
            const auto low = _mm_cmpeq_epi16(_mm_subs_epu16(ch, _mm_set1_epi16(0x20)), _mm_setzero_si128());
            const auto wide = _mm_cmpeq_epi16(ch, _mm_set1_epi16(0x3000));
            if (!_mm_movemask_epi8(_mm_or_si128(low, wide))) {
                end += 8;
                continue;
            }
        }
#endif
        if (IsWhitespaceLike(input[end])) break;
        ++end;
    }
    return end;
}

#if (defined(__SSE2__) || defined(_M_X64)) && WCHAR_MAX == 0xffff
__m128i LowerAscii(__m128i value) {
    const auto upper = _mm_and_si128(_mm_cmpgt_epi16(value, _mm_set1_epi16(L'A' - 1)),
                                     _mm_cmpgt_epi16(_mm_set1_epi16(L'Z' + 1), value));
    return _mm_or_si128(value, _mm_and_si128(upper, _mm_set1_epi16(0x20)));
}

bool TryLowerAsciiBlock(const wchar_t* input, wchar_t* out) {
    __m128i a, b;
    std::memcpy(&a, input, sizeof(a));
    std::memcpy(&b, input + 8, sizeof(b));
    const auto high = _mm_srli_epi16(_mm_or_si128(a, b), 7);
    if (_mm_movemask_epi8(_mm_cmpeq_epi16(high, _mm_setzero_si128())) != 0xffff) return false;
    a = LowerAscii(a);
    b = LowerAscii(b);
    std::memcpy(out, &a, sizeof(a));
    std::memcpy(out + 8, &b, sizeof(b));
    return true;
}
#endif

// Borrow only complete chunks with the exact spelling
// that the normalizer would produce. A cache hit proves one code unit, not
// its low byte. Collisions merely repeat the locale check.
bool UnchangedCjkRun(std::wstring_view field) {
    std::array<wchar_t, 256> unchanged{};
    for (const auto ch : field) {
        auto& known = unchanged[static_cast<unsigned char>(ch)];
        if (ch && known == ch) continue;
        if (!IsCjkCharacter(ch) || NormalizeCodepoint(ch) != ch) return false;
        known = ch;
    }
    return true;
}

template<class Size>
void AddIndexField(std::wstring_view input, IndexTerms<Size>& terms) {
    // Split only at whitespace. A compound or CJK run can span the target
    // size and must stay intact to preserve aliases, pairs and term order.
    constexpr size_t chunk = 4096;
    const bool mapAscii = input.size() >= chunk;
    std::array<wchar_t, 128> ascii;
    if (mapAscii) {
        // Read the casing rules once per field so later locale changes are respected.
        for (size_t i = 0; i < ascii.size(); ++i) ascii[i] = NormalizeCodepoint(static_cast<wchar_t>(i));
    }
#if (defined(__SSE2__) || defined(_M_X64)) && WCHAR_MAX == 0xffff
    // Some locales map even ASCII capitals differently. Check once per field.
    constexpr std::wstring_view lower = L"abcdefghijklmnopqrstuvwxyz";
    const bool standard = mapAscii && std::equal(lower.begin(), lower.end(), ascii.begin() + L'A');
#endif
    std::wstring part;
    while (!input.empty()) {
        const auto end = IndexChunkEnd(input, std::min(chunk, input.size()));
        const auto field = input.substr(0, end);
        input.remove_prefix(end + (end < input.size()));
        if (end >= 64 * 1024) {
            if (IsCjkCharacter(field.front()) && UnchangedCjkRun(field)) {
                // Keep every first-seen single before the first pair.
                for (size_t i = 0; i < end; ++i) terms.AddCjk(field.substr(i, 1));
                for (size_t i = 1; i < end; ++i) terms.AddCjk(field.substr(i - 1, 2));
                continue;
            }
            if (std::all_of(field.begin(), field.end(), IsAsciiWordChar)) {
                terms.Add(field);
                continue;
            }
        }
        // Keep the terminator at the used length, including after a shorter chunk.
        part.resize(end);
        auto* out = part.data();
        if (mapAscii) {
            for (size_t i = 0; i < end;) {
                auto stop = end;
#if (defined(__SSE2__) || defined(_M_X64)) && WCHAR_MAX == 0xffff
                if (standard && end - i >= 16) {
                    if (TryLowerAsciiBlock(field.data() + i, out + i)) {
                        i += 16;
                        continue;
                    }
                    stop = i + 16;
                }
#endif
                // Use the same mapping for mixed blocks, partial tails and scalar builds.
                for (; i < stop; ++i) {
                    const auto ch = field[i];
                    out[i] = ch < ascii.size() ? ascii[ch] : NormalizeCodepoint(ch);
                }
            }
        } else {
            for (auto ch : field) *out++ = NormalizeCodepoint(ch);
        }
        AddTerms(part, terms);
    }
}

template<class Size>
std::wstring IndexFields(std::wstring_view first, std::wstring_view second, std::wstring_view third) {
    // Avoid several tiny reallocations without pre-sizing for very long fields.
    const bool reserve = first.size() >= 64 && first.size() <= 8192;
    IndexTerms<Size> terms(reserve ? (first.size() >= 1024 ? 128 : 32) : 0);
    if (reserve) terms.joined.reserve(std::min<size_t>(first.size(), 256));
    AddIndexField(first, terms);
    if (second != first) AddIndexField(second, terms);
    if (third != first && third != second) AddIndexField(third, terms);
    return std::move(terms.joined);
}

}  // namespace

std::wstring SearchNormalizer::Normalize(const std::wstring& input) {
    std::wstring normalized;
    normalized.reserve(input.size());
    bool pendingSpace = false;
    for (auto raw : input) {
        const auto ch = NormalizeCodepoint(raw);
        if (IsWhitespaceLike(ch)) {
            pendingSpace = !normalized.empty();
        } else {
            if (pendingSpace) normalized.push_back(L' ');
            pendingSpace = false;
            normalized.push_back(ch);
        }
    }
    return normalized;
}

std::wstring SearchNormalizer::BuildIndexTerms(const std::wstring& input) {
    return BuildCombinedIndexTerms(input);
}

std::wstring SearchNormalizer::BuildCombinedIndexTerms(
    const std::wstring& first, const std::wstring& second, const std::wstring& third) {
    // Per unit, CJK singles and pairs use at most five output units including
    // spaces. Eight also covers ASCII pieces, compact aliases and "sharp".
    constexpr size_t compactLimit = std::numeric_limits<std::uint32_t>::max() / 8 / 3;
    if (std::max({first.size(), second.size(), third.size()}) <= compactLimit)
        return IndexFields<std::uint32_t>(first, second, third);
    return IndexFields<size_t>(first, second, third);
}

SearchQueryPlan SearchNormalizer::BuildQueryPlan(const std::wstring& input) {
    SearchQueryPlan plan;
    plan.normalizedQuery = Normalize(input);
    if (!plan.normalizedQuery.empty()) {
        plan.likePattern = L"%" + plan.normalizedQuery + L"%";
        QueryTerms terms;
        AddTerms(plan.normalizedQuery, terms);
        plan.ftsQuery = std::move(terms.joined);
    }
    return plan;
}

}  // namespace winclipboardx
