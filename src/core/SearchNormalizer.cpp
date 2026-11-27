#include "core/SearchNormalizer.h"

#include <algorithm>
#include <cstdint>
#include <cwctype>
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

// Look up borrowed slices first: repeated words and CJK pairs allocate nothing.
struct OrderedTerms {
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

void AddAsciiTerms(std::wstring_view segment, bool query, OrderedTerms& terms) {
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
    for (size_t i = 0; i < segment.size();) {
        if (!IsAsciiWordChar(segment[i])) { ++i; continue; }
        const auto start = i++;
        while (i < segment.size() && IsAsciiWordChar(segment[i])) ++i;
        const auto word = segment.substr(start, i - start);
        if (!query) terms.Add(word);
        else if (!cpp && !sharp) terms.Add(std::wstring(word) + L'*');
        if (!query || cpp || sharp) compact.append(word);
    }
    if (!query && compact.size() > 2) terms.Add(compact);
    if (!compact.empty() && (cpp || sharp)) {
        compact += cpp ? L"pp" : L"sharp";
        if (query) compact.push_back(L'*');
        terms.Add(compact);
    }
}

void AddTerms(std::wstring_view normalized, bool query, OrderedTerms& terms) {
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
            AddAsciiTerms(normalized.substr(start, i - start), query, terms);
        }
    }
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
    OrderedTerms terms;
    AddTerms(Normalize(input), false, terms);
    return std::move(terms.joined);
}

std::wstring SearchNormalizer::BuildCombinedIndexTerms(
    const std::wstring& first, const std::wstring& second, const std::wstring& third) {
    OrderedTerms terms;
    AddTerms(Normalize(first), false, terms);
    if (second != first) AddTerms(Normalize(second), false, terms);
    if (third != first && third != second) AddTerms(Normalize(third), false, terms);
    return std::move(terms.joined);
}

SearchQueryPlan SearchNormalizer::BuildQueryPlan(const std::wstring& input) {
    SearchQueryPlan plan;
    plan.normalizedQuery = Normalize(input);
    if (!plan.normalizedQuery.empty()) {
        plan.likePattern = L"%" + plan.normalizedQuery + L"%";
        OrderedTerms terms;
        AddTerms(plan.normalizedQuery, true, terms);
        plan.ftsQuery = std::move(terms.joined);
    }
    return plan;
}

}  // namespace winclipboardx
