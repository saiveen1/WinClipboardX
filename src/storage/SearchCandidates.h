#pragma once

#include "core/SearchNormalizer.h"
#include "storage/Database.h"
#include "storage/HistoryBodySql.h"
#include "storage/BodyScreen.h"

#include <vector>

namespace winclipboardx {

// Keep a main-database cursor on SQLITE_ROW until the whole page has been read.
// This pins even a cache hit to its token's snapshot without owning the caller's transaction.
inline Database::Statement PinPageSnapshot(Database& db) {
    auto cursor = db.Prepare(L"SELECT EXISTS(SELECT 1 FROM main.sqlite_master)");
    cursor.Step();
    return cursor;
}

inline constexpr int kSparsePageIdLimit = 512;

inline void ReadSearchMatches(Database::Statement& statement, int& count, std::vector<long long>& ids,
                              int retainedLimit = kSparsePageIdLimit) {
    while (statement.Step()) {
        ++count;
        if (count <= retainedLimit) ids.push_back(statement.ColumnInt64(0));
        else if (count == retainedLimit + 1) std::vector<long long>{}.swap(ids);
    }
}

inline std::wstring AppendMatchedRowIds(std::wstring sql, const wchar_t* column,
                                       const std::vector<long long>& ids) {
    sql += std::wstring(L"WHERE ") + column + L" IN (";
    for (size_t index = 0; index < ids.size(); ++index) {
        if (index != 0) sql += L",";
        sql += std::to_wstring(ids[index]);
    }
    return sql + L") ";
}

inline bool IsAsciiSearchWord(const std::wstring& query) {
    return !query.empty() && query.find_first_not_of(L"abcdefghijklmnopqrstuvwxyz0123456789") == query.npos;
}

inline bool UsePackedLiteral(const SearchQueryPlan& plan, bool packed) {
    return packed && plan.normalizedQuery.size() <= 64 && IsAsciiSearchWord(plan.normalizedQuery);
}

// Only the body branch can be ruled out by a screen. FTS (including normalized
// aliases), title/note and path branches retain their original union semantics.
inline std::wstring BodyMatchSql(const SearchQueryPlan& plan, bool packed, BodyStore store, bool rawPrefilter = false,
                                 const BodyScreenMask* mask = nullptr) {
    if (UsePackedLiteral(plan, packed)) {
        std::wstring sql = L"CASE WHEN :body_literal IS NOT NULL ";
        if (store == BodyStore::History && plan.normalizedQuery.size() >= 3)
            sql += L"AND (" + BodyScreenMayContainSql(L"history_items.id", L":body_literal", mask) + L") ";
        sql += L"THEN CASE WHEN text_z IS NULL THEN ";
        if (rawPrefilter) sql += L"wcx_may_contain_ascii_word(text_content, :body_literal) AND ";
        return sql + L"COALESCE(text_content, '') LIKE ? ELSE wc_contains(" + BodyFrameSql(store) +
            L", :body_literal) END ELSE 0 END";
    }
    return std::wstring(rawPrefilter ? L"wcx_may_contain_ascii_word(text_content, ?) AND " : L"") +
        L"COALESCE(" + LogicalBodySql(packed, store) + L", '') LIKE ?";
}

inline void BindBodyMatch(Database::Statement& row, int& bind, const SearchQueryPlan& plan, bool packed,
                          bool rawPrefilter = false, const BodyScreenMask* mask = nullptr) {
    if (UsePackedLiteral(plan, packed) || rawPrefilter) row.Bind(bind++, plan.normalizedQuery);
    if (mask && !mask->bytes.empty()) row.BindBlob(bind++, mask->bytes);
    row.Bind(bind++, plan.likePattern);
}

// Both FTS word-prefix and literal LIKE matches can only shrink on this extension.
inline bool IsAsciiWordExtension(const std::wstring& oldQuery, const std::wstring& newQuery) {
    return !oldQuery.empty() && newQuery.size() > oldQuery.size() &&
        newQuery.compare(0, oldQuery.size(), oldQuery) == 0 && IsAsciiSearchWord(newQuery);
}

// BuildIndexTerms emits every BMP CJK character and adjacent pair. For a query
// made entirely from those characters, every literal LIKE match is already a
// MATCH candidate. Mixed text and LIKE wildcards must retain the fallback scan.
inline bool CanUseCjkFtsCandidates(const SearchQueryPlan& plan) {
    if (plan.normalizedQuery.empty() || plan.ftsQuery.empty()) {
        return false;
    }
    for (const auto ch : plan.normalizedQuery) {
        if (!((ch >= 0x3400 && ch <= 0x4DBF) ||
              (ch >= 0x4E00 && ch <= 0x9FFF) ||
              (ch >= 0xF900 && ch <= 0xFAFF))) {
            return false;
        }
    }
    return true;
}

// Empty paths used to be COALESCE'd to ''. Keep that behavior for patterns that
// might match the empty string (including SQLite LIKE's embedded-NUL terminator).
inline const wchar_t* SearchPathPredicate(const SearchQueryPlan& plan) {
    if (plan.normalizedQuery.find(L'%') != std::wstring::npos || plan.normalizedQuery.find(L'\0') != std::wstring::npos)
        return L"(COALESCE(image_rel_path, '') LIKE ? OR COALESCE(thumb_rel_path, '') LIKE ?)";
    return L"((image_rel_path IS NOT NULL AND image_rel_path LIKE ?) OR "
           L"(thumb_rel_path IS NOT NULL AND thumb_rel_path LIKE ?))";
}

inline bool HasBroadFtsMatches(
    Database& db, const SearchQueryPlan& plan, const wchar_t* ftsTable, int threshold = 1024) {
    if (plan.ftsQuery.empty()) {
        return false;
    }
    // Broad queries are faster using the existing order index: materializing and
    // sorting most history IDs costs more than the original short-circuit scan.
    // Bound the probe rather than counting the entire FTS match set a second time.
    auto statement = db.Prepare(std::wstring(L"SELECT 1 FROM ") + ftsTable +
        L" WHERE " + ftsTable + L" MATCH ? LIMIT 1 OFFSET ?");
    statement.Bind(1, plan.ftsQuery);
    statement.Bind(2, threshold);
    return statement.Step();
}

}  // namespace winclipboardx
