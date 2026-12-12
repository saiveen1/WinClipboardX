#pragma once

#include <initializer_list>
#include <string>
#include <string_view>

namespace winclipboardx {

// ?1 is the normalized literal. SQLite's built-in lower() only folds ASCII:
// a CJK/emoji/punctuation-only needle does not require copying and folding the body.
// When supplied, packedFrame is the alternative to the first (raw body) column only.
inline std::wstring SearchPreviewSql(std::initializer_list<const wchar_t*> columns, std::wstring_view query,
                                     const wchar_t* packedFrame = nullptr) {
    if (query.empty() || columns.size() == 0) return L"''";
    const bool fold = query.find_first_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ") != query.npos;
    std::wstring sql = L"COALESCE(";
    for (const auto column : columns) {
        std::wstring value(column);
        const bool windowed = fold || packedFrame;
        if (fold) value = L"wcx_folded_match_window(" + value + L", ?1)";
        if (packedFrame) {
            value = L"CASE WHEN text_z IS NULL THEN " + value + L" ELSE wc_match_window(" + packedFrame + L", ?1) END";
            packedFrame = nullptr;
        }
        // Keep the window behind a flattening barrier: instr and substr share one frame decode.
        const auto source = windowed ? std::wstring(L"v") : value;
        const auto positions = windowed
            ? std::wstring(L"SELECT v, ") + (fold ? L"wcx_folded_instr" : L"instr") + L"(v, ?1) AS p FROM (SELECT " +
                value + L" AS v LIMIT -1 OFFSET 0)"
            : L"SELECT instr(" + value + L", ?1) AS p";
        sql += L"(SELECT CASE WHEN p > 0 THEN (CASE WHEN p > 13 THEN '…' ELSE '' END) || "
            L"substr(snippet, 1, 220) || (CASE WHEN length(snippet) > 220 THEN '…' ELSE '' END) END "
            L"FROM (SELECT p, CASE WHEN p > 0 THEN substr(" + source + L", max(1, p - 12), 221) END AS snippet "
            L"FROM (" + positions + L" LIMIT -1 OFFSET 0) LIMIT -1 OFFSET 0)), ";
    }
    return sql + L"'')";
}

}  // namespace winclipboardx
