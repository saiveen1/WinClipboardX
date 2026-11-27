#pragma once

// Probe only. This is not a production search API and does not return a total.
#include "core/SearchNormalizer.h"
#include "storage/HistoryProjection.h"
#include "storage/HistoryRepository.h"
#include "storage/SearchCandidates.h"

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace winclipboardx::prefix_first_page_experiment {

inline SearchQueryPlan CheckedPlan(std::wstring_view query) {
    if (query.size() < 3 || query.size() > 64 ||
        !std::all_of(query.begin(), query.end(), [](wchar_t ch) {
            return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
                   (ch >= L'0' && ch <= L'9');
        })) throw std::invalid_argument("probe query must be 3-64 ASCII letters or digits");
    return SearchNormalizer::BuildQueryPlan(std::wstring(query));
}

struct OrderedPhases { double idsMs = 0, fieldsMs = 0; };

// Caller supplies a strictly read-only Database (normally OpenForInspection).
// ListOrder, no kind filter, offset zero; same preview length as ListPage.
inline std::vector<HistoryItem> PrefixFirstPageExperiment(
    Database& db, std::wstring_view query, int limit, int textPreviewLength,
    OrderedPhases* phases = nullptr) {
    using Clock = std::chrono::steady_clock;
    if (phases) *phases = {};
    const auto start = phases ? Clock::now() : Clock::time_point{};
    if (limit < 0) throw std::invalid_argument("negative page limit");
    const auto plan = CheckedPlan(query);
    if (limit == 0) return {};
    // AppendHistoryFilters is private to HistoryRepository.cpp. This is its
    // unfiltered ASCII branch, with native LIKE retained for all encodings.
    auto predicate = std::wstring(L"WHERE ((item_kind = 'text' AND (");
    if (!plan.ftsQuery.empty()) predicate += L"id IN (SELECT rowid FROM history_fts WHERE history_fts MATCH ?) OR ";
    predicate += L"COALESCE(text_content, '') LIKE ?)) OR ";
    predicate += SearchPathPredicate(plan);
    predicate += L") ORDER BY is_pinned DESC, order_rank DESC, updated_at DESC, id DESC LIMIT ?";
    if (phases) {
        // Keep the same snapshot alive after the ID statement reaches SQLITE_DONE.
        auto snapshot = PinPageSnapshot(db);
        auto ordered = db.Prepare(L"SELECT id FROM history_items INDEXED BY idx_history_items_order " + predicate);
        int bind = 1;
        if (!plan.ftsQuery.empty()) ordered.Bind(bind++, plan.ftsQuery);
        ordered.Bind(bind++, plan.likePattern);
        ordered.Bind(bind++, plan.likePattern);
        ordered.Bind(bind++, plan.likePattern);
        ordered.Bind(bind, limit);
        std::vector<long long> ids;
        while (ordered.Step()) ids.push_back(ordered.ColumnInt64(0));
        const auto fieldsStart = Clock::now();
        phases->idsMs = std::chrono::duration<double, std::milli>(fieldsStart - start).count();

        auto encoding = db.Prepare(L"PRAGMA main.encoding");
        const auto storeEncoding = encoding.Step() ? encoding.ColumnText(0) : std::wstring{};
        const auto body = L"CASE WHEN ?2 IS NOT NULL AND typeof(text_content)='text' THEN ?2 ELSE text_content END";
        auto row = db.Prepare(BaseHistorySelectSql(textPreviewLength, plan.normalizedQuery, body) + L"WHERE id=?3");
        std::vector<HistoryItem> items;
        items.reserve(ids.size());
        for (const auto id : ids) {
            const auto prefix = db.TryHistoryProjectionPrefix(id, textPreviewLength, plan.normalizedQuery, storeEncoding);
            row.Bind(1, plan.normalizedQuery);
            if (!prefix.empty()) row.Bind(2, prefix); else row.Bind(2, nullptr);
            row.Bind(3, id);
            if (!row.Step()) throw std::runtime_error("History row missing in pinned snapshot");
            items.push_back(ReadHistoryItem(row));
            row.Reset();
        }
        phases->fieldsMs = std::chrono::duration<double, std::milli>(Clock::now() - fieldsStart).count();
        return items;
    }
    auto statement = db.Prepare(BaseHistorySelectSql(textPreviewLength, plan.normalizedQuery) + predicate);
    int bind = 1;
    statement.Bind(bind++, plan.normalizedQuery);
    if (!plan.ftsQuery.empty()) statement.Bind(bind++, plan.ftsQuery);
    statement.Bind(bind++, plan.likePattern);
    statement.Bind(bind++, plan.likePattern);
    statement.Bind(bind++, plan.likePattern);
    statement.Bind(bind, limit);
    std::vector<HistoryItem> items;
    while (statement.Step()) items.push_back(ReadHistoryItem(statement));
    return items;
}

inline bool SameHistoryItem(const HistoryItem& a, const HistoryItem& b) {
    return a.id == b.id && a.kind == b.kind && a.textContent == b.textContent &&
        a.imageRelPath == b.imageRelPath && a.thumbRelPath == b.thumbRelPath &&
        a.legacyContentType == b.legacyContentType && a.sourceApp == b.sourceApp &&
        a.dedupKey == b.dedupKey && a.pinned == b.pinned && a.pasteCount == b.pasteCount &&
        a.orderRank == b.orderRank && a.createdAt == b.createdAt && a.updatedAt == b.updatedAt &&
        a.importedLegacyId == b.importedLegacyId && a.importedLegacyUuid == b.importedLegacyUuid &&
        a.searchPreview == b.searchPreview;
}

struct Comparison {
    int baselineCount = 0;
    size_t baselineRows = 0;
    size_t candidateRows = 0;
    bool equal = false; // all 16 fields, including identity and order
};

// Does not log or retain any content or identifiers. Requires a fresh autocommit
// inspection connection, and pins one main-db read cursor throughout both reads.
inline Comparison CompareFirst50(Database& db, std::wstring_view query, int textPreviewLength, bool ordered = false) {
    CheckedPlan(query);
    auto readOnly = db.Prepare(L"PRAGMA query_only");
    if (!readOnly.Step() || readOnly.ColumnInt(0) != 1 || !db.IsAutocommit())
        throw std::runtime_error("comparison requires an autocommit query-only inspection connection");
    auto snapshot = PinPageSnapshot(db);
    HistoryRepository baseline(db);
    const auto expected = baseline.ListPage(0, 50, std::wstring(query), {}, textPreviewLength);
    OrderedPhases phases;
    const auto actual = PrefixFirstPageExperiment(db, query, 50, textPreviewLength, ordered ? &phases : nullptr);
    const bool equal = expected.items.size() == actual.size() &&
        std::equal(expected.items.begin(), expected.items.end(), actual.begin(), SameHistoryItem);
    return {expected.totalCount, expected.items.size(), actual.size(), equal};
}

struct Coverage {
    Comparison medium;
    Comparison sparse;
    Comparison zero;
    bool mediumCovered = false; // 513-2048 total matches
    bool sparseCovered = false; // 1-512 total matches
    bool zeroCovered = false;
};

// Fixed, non-private probes. Count is checked, not assumed. The connection must
// be OpenForInspection; all three comparisons share the same pinned snapshot.
// The caller reports only these counts/flags and must treat uncovered as such.
inline Coverage CompareFixedCohorts(Database& db, int textPreviewLength, bool ordered = false) {
    auto readOnly = db.Prepare(L"PRAGMA query_only");
    if (!readOnly.Step() || readOnly.ColumnInt(0) != 1 || !db.IsAutocommit())
        throw std::runtime_error("coverage requires an autocommit query-only inspection connection");
    auto snapshot = PinPageSnapshot(db);
    Coverage result;
    result.medium = CompareFirst50(db, L"con", textPreviewLength, ordered);
    result.sparse = CompareFirst50(db, L"connect", textPreviewLength, ordered);
    result.zero = CompareFirst50(db, L"wcxprobezero987654321xyz", textPreviewLength, ordered);
    result.mediumCovered = result.medium.baselineCount >= 513 && result.medium.baselineCount <= 2048;
    result.sparseCovered = result.sparse.baselineCount >= 1 && result.sparse.baselineCount <= 512;
    result.zeroCovered = result.zero.baselineCount == 0;
    return result;
}

} // namespace winclipboardx::prefix_first_page_experiment
