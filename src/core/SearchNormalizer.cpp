#include "core/SearchNormalizer.h"

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <functional>
#include <limits>
#include <set>
#include <utility>
#include <string_view>

namespace winclipboardx {
namespace {

bool IsAsciiWordChar(const wchar_t ch) {
    return (ch >= L'a' && ch <= L'z') ||
        (ch >= L'0' && ch <= L'9') ||
        ch == L'_';
}

bool IsAsciiSegmentChar(const wchar_t ch) {
    return IsAsciiWordChar(ch) ||
        ch == L'+' ||
        ch == L'#' ||
        ch == L'.' ||
        ch == L'/' ||
        ch == L'\\' ||
        ch == L':' ||
        ch == L'-';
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

// Index terms never contain spaces. Store one-based offsets into the final
// string so reallocating it cannot invalidate a token or a temporary alias.
template<class Size>
struct IndexTerms {
    struct Entry {
        Size start = 0;
        Size hash = 0;
    };
    std::wstring joined;
    std::vector<Entry> slots;
    size_t count = 0;

    static size_t FreeSlot(const std::vector<Entry>& table, Size hash) {
        const auto mask = table.size() - 1;
        auto pos = hash & mask;
        while (table[pos].start) pos = (pos + 1) & mask;
        return pos;
    }

    void Grow() {
        std::vector<Entry> next(slots.empty() ? 16 : slots.size() * 2);
        for (const auto& entry : slots) {
            if (entry.start) next[FreeSlot(next, entry.hash)] = entry;
        }
        slots.swap(next);
    }

    void Add(std::wstring_view token) {
        if (token.empty()) return;
        if (slots.empty()) Grow();
        const auto hash = static_cast<Size>(std::hash<std::wstring_view>{}(token));
        const auto mask = slots.size() - 1;
        auto pos = hash & mask;
        while (slots[pos].start) {
            if (slots[pos].hash == hash) {
                const auto rest = std::wstring_view(joined).substr(slots[pos].start - 1);
                // Check the complete word and its boundary, even on a hash match.
                if (rest.size() >= token.size() && (rest.size() == token.size() || rest[token.size()] == L' ') &&
                    rest.substr(0, token.size()) == token) return;
            }
            pos = (pos + 1) & mask;
        }
        if ((count + 1) * 3 > slots.size() * 2) {
            Grow();
            pos = FreeSlot(slots, hash);
        }
        if (!joined.empty()) joined.push_back(L' ');
        slots[pos] = {static_cast<Size>(joined.size() + 1), hash};
        ++count;
        joined.append(token);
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

template<class Terms>
void AddAsciiTerms(std::wstring_view segment, Terms& terms, wchar_t* indexBuffer) {
    const bool query = !indexBuffer;
    if (std::all_of(segment.begin(), segment.end(), IsAsciiWordChar)) {
        if (query) terms.Add(std::wstring(segment) + L'*');
        else terms.Add(segment);
        return;
    }

    // Punctuation-separated pieces are searchable individually; C++/C# also
    // have aliases. In a query the alias replaces the individual prefix terms.
    constexpr auto separators = L"./\\:-";
    const auto last = segment.find_last_not_of(separators);
    if (last == segment.npos) return;
    const auto prev = last > 0 ? segment.find_last_not_of(separators, last - 1) : segment.npos;
    const bool cpp = segment[last] == L'+' && prev != segment.npos && segment[prev] == L'+';
    const bool sharp = segment[last] == L'#';
    std::wstring compact;
    size_t written = 0;
    for (size_t i = 0; i < segment.size();) {
        if (!IsAsciiWordChar(segment[i])) { ++i; continue; }
        const auto start = i++;
        while (i < segment.size() && IsAsciiWordChar(segment[i])) ++i;
        const auto word = segment.substr(start, i - start);
        if (indexBuffer) {
            terms.Add(word);
            // Only overwrite the consumed part of our local normalization buffer.
            if (written != start) std::char_traits<wchar_t>::move(indexBuffer + written, word.data(), word.size());
            written += word.size();
        } else if (cpp || sharp) compact.append(word);
        else terms.Add(std::wstring(word) + L'*');
    }
    if (indexBuffer) {
        if (written > 2) terms.Add(segment.substr(0, written));
        if (cpp || sharp) compact.assign(indexBuffer, written);
    }
    if (!compact.empty() && (cpp || sharp)) {
        compact += cpp ? L"pp" : L"sharp";
        if (query) compact.push_back(L'*');
        terms.Add(compact);
    }
}

template<class Terms>
void AddTerms(std::wstring& text, bool query, Terms& terms) {
    const std::wstring_view normalized(text);
    for (size_t i = 0; i < normalized.size();) {
        const auto start = i++;
        if (IsCjkCharacter(normalized[start])) {
            while (i < normalized.size() && IsCjkCharacter(normalized[i])) ++i;
            if (!query || i == start + 1) {
                for (auto j = start; j < i; ++j) terms.Add(normalized.substr(j, 1));
            }
            for (auto j = start; j + 1 < i; ++j) terms.Add(normalized.substr(j, 2));
        } else if (IsAsciiSegmentChar(normalized[start])) {
            while (i < normalized.size() && IsAsciiSegmentChar(normalized[i])) ++i;
            AddAsciiTerms(normalized.substr(start, i - start), terms, query ? nullptr : text.data() + start);
        }
    }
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
    std::wstring part;
    while (!input.empty()) {
        size_t end = std::min(chunk, input.size());
        while (end < input.size() && !IsWhitespaceLike(input[end])) ++end;
        part.clear();
        part.reserve(end);
        for (auto ch : input.substr(0, end))
            part.push_back(mapAscii && ch < ascii.size() ? ascii[ch] : NormalizeCodepoint(ch));
        AddTerms(part, false, terms);
        input.remove_prefix(end + (end < input.size()));
    }
}

template<class Size>
std::wstring IndexFields(std::wstring_view first, std::wstring_view second, std::wstring_view third) {
    IndexTerms<Size> terms;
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
        AddTerms(plan.normalizedQuery, true, terms);
        plan.ftsQuery = std::move(terms.joined);
    }
    return plan;
}

}  // namespace winclipboardx
