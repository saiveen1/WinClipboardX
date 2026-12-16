#pragma once

#include "core/Models.h"
#include "storage/Database.h"
#include "storage/HistoryBodySql.h"
#include "storage/SearchPreview.h"

#include <utility>

namespace winclipboardx {

inline HistoryItem ReadHistoryItem(Database::Statement& row, std::wstring body) {
    HistoryItem item;
    item.id = row.ColumnInt64(0);
    item.kind = ItemKindFromStorage(row.ColumnText(1));
    item.textContent = std::move(body);
    item.imageRelPath = row.ColumnText(3);
    item.thumbRelPath = row.ColumnText(4);
    item.legacyContentType = row.ColumnText(5);
    item.sourceApp = row.ColumnText(6);
    item.dedupKey = row.ColumnText(7);
    item.pinned = row.ColumnInt(8) != 0;
    item.pasteCount = row.ColumnInt(9);
    item.orderRank = row.ColumnInt64(10);
    item.createdAt = row.ColumnInt64(11);
    item.updatedAt = row.ColumnInt64(12);
    const auto importedLegacyId = row.ColumnInt64(13);
    if (importedLegacyId != 0) item.importedLegacyId = importedLegacyId;
    item.importedLegacyUuid = row.ColumnText(14);
    item.searchPreview = row.ColumnText(15);
    return item;
}

inline HistoryItem ReadHistoryItem(Database::Statement& row) {
    return ReadHistoryItem(row, row.ColumnText(2));
}

inline std::wstring HistorySearchPreviewSql(bool packed, std::wstring_view query, const wchar_t* body) {
    return SearchPreviewSql({body, L"image_rel_path", L"thumb_rel_path"}, query,
                            packed ? BodyFrameSql(BodyStore::History) : nullptr);
}

inline std::wstring HistoryRowSql(const std::wstring& text, const std::wstring& preview, bool clipped,
                                  bool indexedMetadata, bool includeRawFlag = false) {
    const auto dedupKey = clipped ? L"''" : L"COALESCE(dedup_key, '')";
    const auto metadata = indexedMetadata ? L"?4, paste_count, ?5, ?6, ?7" : L"is_pinned, paste_count, order_rank, created_at, updated_at";
    return
        L"SELECT id, item_kind, " + text + L", COALESCE(image_rel_path, ''), "
        L"COALESCE(thumb_rel_path, ''), COALESCE(legacy_content_type, ''), COALESCE(source_app, ''), "
        + dedupKey + L", " + metadata + L", "
        L"COALESCE(imported_legacy_id, 0), COALESCE(imported_legacy_uuid, ''), " +
        preview + (includeRawFlag ? L", text_z IS NULL FROM history_items " : L" FROM history_items ");
}

inline std::wstring HistorySelectSql(bool packed, int textPreviewLength, std::wstring_view previewQuery = {},
                                    const wchar_t* body = L"text_content", bool indexedMetadata = false) {
    return HistoryRowSql(ProjectBodySql(packed, BodyStore::History, textPreviewLength, body),
                         HistorySearchPreviewSql(packed, previewQuery, body), textPreviewLength > 0, indexedMetadata);
}

// The v5 read-only performance probes also construct raw projection statements directly.
inline std::wstring BaseHistorySelectSql(int length, std::wstring_view query = {},
                                        const wchar_t* raw = L"text_content", bool indexedMetadata = false) {
    return HistorySelectSql(false, length, query, raw, indexedMetadata);
}

}  // namespace winclipboardx
