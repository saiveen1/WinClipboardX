#pragma once

#include "core/Models.h"
#include "storage/Database.h"

#include <initializer_list>
#include <string>

namespace winclipboardx::test {
// Use SQLite's full-field semantics, not the product's windowed search. The
// LIMIT/OFFSET barriers compute each original and its native match position
// once per field, even when the value expression decodes a packed body.
inline std::wstring ReferenceSearchPreviewSql(std::initializer_list<const wchar_t*> columns) {
    if (columns.size() == 0) return L"''";
    std::wstring sql = L"COALESCE(";
    for (const auto column : columns) {
        sql += L"(SELECT CASE WHEN p > 0 THEN "
            L"(CASE WHEN p > 13 THEN '…' ELSE '' END) || "
            L"substr(v, max(1, p - 12), 220) || "
            L"(CASE WHEN length(v) >= max(1, p - 12) + 220 THEN '…' ELSE '' END) END "
            L"FROM (SELECT v, instr(lower(v), ?1) AS p FROM (SELECT COALESCE(";
        sql += column;
        sql += L", '') AS v LIMIT 1 OFFSET 0) LIMIT 1 OFFSET 0)), ";
    }
    return sql + L"'')";
}

// The reference SELECT supplies the 16 projected columns in HistoryItem order.
inline bool HistoryProjectionMatches(Database::Statement& expected, const HistoryItem& actual) {
    const auto importedId = expected.ColumnInt64(13);
    return actual.id == expected.ColumnInt64(0) &&
        actual.kind == (expected.ColumnText(1) == L"image" ? ItemKind::Image : ItemKind::Text) &&
        actual.textContent == expected.ColumnText(2) &&
        actual.imageRelPath == expected.ColumnText(3) &&
        actual.thumbRelPath == expected.ColumnText(4) &&
        actual.legacyContentType == expected.ColumnText(5) &&
        actual.sourceApp == expected.ColumnText(6) &&
        actual.dedupKey == expected.ColumnText(7) &&
        actual.pinned == (expected.ColumnInt(8) != 0) &&
        actual.pasteCount == expected.ColumnInt(9) &&
        actual.orderRank == expected.ColumnInt64(10) &&
        actual.createdAt == expected.ColumnInt64(11) &&
        actual.updatedAt == expected.ColumnInt64(12) &&
        (importedId == 0 ? !actual.importedLegacyId.has_value()
                         : actual.importedLegacyId.has_value() && *actual.importedLegacyId == importedId) &&
        actual.importedLegacyUuid == expected.ColumnText(14) &&
        actual.searchPreview == expected.ColumnText(15);
}
}  // namespace winclipboardx::test
