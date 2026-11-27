#pragma once

#include <initializer_list>
#include <string>
#include <string_view>

namespace winclipboardx {

// ?1 is the normalized literal. SQLite's built-in lower() only folds ASCII:
// a CJK/emoji/punctuation-only needle does not require copying and folding the body.
inline std::wstring SearchPreviewSql(std::initializer_list<const wchar_t*> columns, std::wstring_view query) {
    if (query.empty() || columns.size() == 0) return L"''";
    const bool fold = query.find_first_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ") != query.npos;
    std::wstring sql = L"COALESCE(";
    for (const auto column : columns) {
        const std::wstring value(column);
        // On a folded hit rebase SQLite's character operations onto its context, not the full body.
        const auto source = fold ? std::wstring(L"v") : value;
        const auto positions = fold
            ? L"SELECT v, wcx_folded_instr(v, ?1) AS p FROM (SELECT wcx_folded_match_window(" + value +
                L", ?1) AS v LIMIT -1 OFFSET 0)"
            : L"SELECT instr(" + value + L", ?1) AS p";
        sql += L"(SELECT CASE WHEN p > 0 THEN (CASE WHEN p > 13 THEN '…' ELSE '' END) || "
            L"substr(snippet, 1, 220) || (CASE WHEN length(snippet) > 220 THEN '…' ELSE '' END) END "
            L"FROM (SELECT p, CASE WHEN p > 0 THEN substr(" + source + L", max(1, p - 12), 221) END AS snippet "
            L"FROM (" + positions + L" LIMIT -1 OFFSET 0) LIMIT -1 OFFSET 0)), ";
    }
    return sql + L"'')";
}

}  // namespace winclipboardx
