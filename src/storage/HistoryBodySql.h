#pragma once

#include "storage/Database.h"
#include <stdexcept>

namespace winclipboardx {

enum class BodyStore { History, Favorite };

// Inspection connections never run migrations. Choose the statement shape before preparing
// it: even an unreachable CASE arm referring to text_z would fail to prepare on v5.
inline bool HasPackedBodies(Database& db) {
    auto version = db.Prepare(L"PRAGMA main.user_version");
    if (!version.Step() || version.ColumnInt(0) < 0 || version.ColumnInt(0) > 7)
        throw std::runtime_error("Unsupported history body schema");
    return version.ColumnInt(0) >= 6; // v7 stabilizes favorite rowids; its packed body format is unchanged.
}

inline const wchar_t* BodyFrameSql(BodyStore store) {
    // A missing side row is not empty clipboard text. Pass an invalid (empty) frame
    // to the decoder so a dangling marker fails the read rather than becoming NULL.
    return store == BodyStore::Favorite ? L"text_z" :
        L"CASE WHEN length(text_z)=0 THEN COALESCE((SELECT frame FROM history_bodies "
        L"WHERE doc=history_items.id), X'') ELSE text_z END";
}

// Single-item reads project this value and a separate text_z IS NULL flag.
// A legacy text_content BLOB is still a raw column, even if it resembles a frame.
inline std::wstring StoredBodySql(bool packed, BodyStore store) {
    if (!packed) return L"COALESCE(text_content, '')";
    return std::wstring(L"CASE WHEN text_z IS NULL THEN COALESCE(text_content, '') ELSE ") +
           BodyFrameSql(store) + L" END";
}

inline std::wstring LogicalBodySql(bool packed, BodyStore store, const wchar_t* raw = L"text_content") {
    if (!packed) return raw;
    return std::wstring(L"CASE WHEN text_z IS NULL THEN ") + raw + L" ELSE wc_unpack(" + BodyFrameSql(store) + L") END";
}

inline std::wstring ProjectBodySql(bool packed, BodyStore store, int chars, const wchar_t* raw = L"text_content") {
    if (chars <= 0) return L"COALESCE(" + LogicalBodySql(packed, store, raw) + L", '')";
    const auto count = std::to_wstring(chars);
    if (packed && chars > 4096)
        return L"substr(COALESCE(" + LogicalBodySql(true, store, raw) + L", ''), 1, " + count + L")";
    const auto prefix = std::wstring(L"substr(COALESCE(") + raw + L", ''), 1, " + count + L")";
    if (!packed) return prefix;
    return L"CASE WHEN text_z IS NULL THEN " + prefix + L" ELSE wc_prefix(" + BodyFrameSql(store) + L", " + count + L") END";
}

}  // namespace winclipboardx
