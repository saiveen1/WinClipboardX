#include "../live_database.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "../ReferenceSearchPreview.h"
#include "app/AppPaths.h"
#include "app/DataRootLocator.h"
#include "storage/FavoritesRepository.h"

namespace winclipboardx::test {
namespace {
void Require(bool condition) {
    if (!condition) throw std::runtime_error("live data invariant failed");
}

int Scalar(Database& db, const wchar_t* sql) {
    auto statement = db.Prepare(sql);
    Require(statement.Step());
    return statement.ColumnInt(0);
}

constexpr std::wstring_view kSearchWord = L"connect";
constexpr int kPageLimit = 12;
constexpr int kFreshLimit = 50;
constexpr int kLastPageCheckLimit = 512;

struct ReferenceMatches {
    int count = 0;
    std::vector<long long> firstIds;
    std::deque<long long> lastIds;
};

// For these literal ASCII prefixes only, a longer native LIKE hit implies all
// shorter ones for the same value. Use a balanced CASE to test three patterns per
// value, preserving SQLite's handling of NULLs, non-TEXT values and embedded NULs.
std::wstring PrefixLengthSql(const wchar_t* value, size_t lo = 0, size_t hi = kSearchWord.size()) {
    if (lo == hi) return std::to_wstring(lo);
    const auto mid = (lo + hi + 1) / 2;
    return std::wstring(L"CASE WHEN ") + value + L" LIKE '%" + std::wstring(kSearchWord.substr(0, mid)) +
        L"%' THEN " + PrefixLengthSql(value, mid, hi) + L" ELSE " + PrefixLengthSql(value, lo, mid - 1) + L" END";
}

auto ReadReferenceMatches(Database& db, const std::wstring& body) {
    std::array<ReferenceMatches, kSearchWord.size()> result;
    // FTS memberships are separate native MATCH queries, not inferred from LIKE
    // or from any other FTS prefix. SQLite keeps those rowid sets in memory only.
    std::wstring ftsMask = L"0";
    for (size_t i = 0; i < result.size(); ++i) {
        ftsMask += L" + ((h.id IN (SELECT rowid FROM history_fts WHERE history_fts MATCH '" +
            std::wstring(kSearchWord.substr(0, i + 1)) + L"*')) << " + std::to_wstring(i) + L")";
    }
    // LIMIT/OFFSET prevents flattening the correlated one-row SELECT. The full
    // original is decoded once, consumed inside that row, and never sorted or
    // returned to C++; the outer cursor carries only IDs and match scalars.
    auto rows = db.Prepare(L"SELECT h.id, CASE WHEN h.item_kind='text' THEN (SELECT " +
        PrefixLengthSql(L"original") + L" FROM (SELECT " + body + L" AS original LIMIT 1 OFFSET 0)) ELSE 0 END, "
        L"max(" + PrefixLengthSql(L"h.image_rel_path") + L", " + PrefixLengthSql(L"h.thumb_rel_path") + L"), "
        L"CASE WHEN h.item_kind='text' THEN " + ftsMask + L" ELSE 0 END "
        L"FROM history_items AS h NOT INDEXED "
        L"ORDER BY h.is_pinned DESC, h.order_rank DESC, h.updated_at DESC, h.id DESC");
    while (rows.Step()) {
        const auto id = rows.ColumnInt64(0);
        const auto likeLength = std::max(rows.ColumnInt(1), rows.ColumnInt(2));
        const auto fts = rows.ColumnInt(3);
        for (size_t i = 0; i < result.size(); ++i) {
            if (likeLength <= static_cast<int>(i) && !(fts & (1 << i))) continue;
            auto& matches = result[i];
            ++matches.count;
            const size_t capacity = i == 2 ? 2049 : i + 1 == result.size() ? kLastPageCheckLimit : kPageLimit;
            if (matches.firstIds.size() < capacity) matches.firstIds.push_back(id);
            if (i < 2) {
                matches.lastIds.push_back(id);
                if (matches.lastIds.size() > 9) matches.lastIds.pop_front();
            }
        }
    }
    Require(!db.IsCancellationRequested());
    return result;
}
} // namespace

// The only live handle in the functional suite. Never expose it (or its path) to fixtures.
void CheckDatabase(const std::filesystem::path& path) {
    auto db = Database::OpenForInspection(path.wstring());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    db->SetCancellationCheck([deadline, reported=false]() mutable {
        if (std::chrono::steady_clock::now() < deadline) return false;
        if (!reported) { std::cerr << "[real/read-only] inspection deadline reached\n"; reported=true; }
        return true;
    });
    Require(Scalar(*db, L"PRAGMA query_only") == 1);
    // Enforce RAM-only SQLite sort/MATCH scratch before pinning the snapshot.
    Require(Scalar(*db, L"SELECT sqlite_compileoption_used('TEMP_STORE=0')") == 0);
    db->Execute("PRAGMA temp_store=MEMORY");
    Require(Scalar(*db, L"PRAGMA temp_store") == 2);
    // Leave a read cursor on SQLITE_ROW: one snapshot without disabling the autocommit candidate cache.
    auto snapshot = db->Prepare(L"SELECT 1 FROM main.sqlite_master LIMIT 1");
    Require(snapshot.Step() && db->IsAutocommit());
    const int version = Scalar(*db, L"PRAGMA user_version");
    Require(version == 5 || version == 6 || version == 7);
    // v6 and v7 share the body layout. Keep the oracle independent of repository
    // SQL and body screens, and qualify the correlated side lookup.
    const auto historyBody = [version](const std::wstring& alias) {
        const auto raw = alias + L".text_content";
        const auto packed = alias + L".text_z";
        return version == 5 ? raw : L"(CASE WHEN " + packed + L" IS NULL THEN " + raw +
            L" WHEN length(" + packed + L")>0 THEN wc_unpack(" + packed +
            L") ELSE wc_unpack((SELECT frame FROM history_bodies WHERE doc=" + alias + L".id)) END)";
    };
    const auto favoriteBody = [version](const std::wstring& alias) {
        const auto raw = alias + L".text_content";
        const auto packed = alias + L".text_z";
        return version == 5 ? raw : L"(CASE WHEN " + packed + L" IS NULL THEN " + raw +
            L" ELSE wc_unpack(" + packed + L") END)";
    };
    const auto body = historyBody(L"h");
    const auto favBody = favoriteBody(L"f");
    HistoryRepository history(*db);
    FavoritesRepository favorites(*db);
    constexpr int limit = kPageLimit;
    const auto checkPage = [limit](const auto& page, int count, int offset) {
        Require(page.totalCount == count);
        Require(static_cast<int>(page.size()) == std::clamp(count - offset, 0, limit));
    };

    std::cerr << "[real/read-only] history, images and pagination\n";
    const int count = Scalar(*db, L"SELECT count(*) FROM history_items");
    auto ids = db->Prepare(L"SELECT id FROM history_items ORDER BY is_pinned DESC, order_rank DESC, updated_at DESC, id DESC LIMIT 24");
    for (int offset : {0, limit}) {
        const auto page = history.ListPage(offset, limit, L"", std::nullopt, 512);
        checkPage(page, count, offset);
        for (const auto& row : page) Require(ids.Step() && ids.ColumnInt64(0) == row.id);
    }
    Require(!ids.Step());
    if (version >= 6 && count > kFreshLimit) {
        // Verify the deepest complete aligned page without decoding any skipped rows in the oracle.
        const int offset = ((count - kFreshLimit) / kFreshLimit) * kFreshLimit;
        const auto deep = history.ListPage(offset, kFreshLimit, L"", {}, 512);
        Require(deep.totalCount == count && deep.size() == kFreshLimit);
        auto order = db->Prepare(L"SELECT id FROM history_items ORDER BY is_pinned DESC,order_rank DESC,updated_at DESC,id DESC LIMIT ? OFFSET ?");
        order.Bind(1, kFreshLimit);
        order.Bind(2, offset);
        auto prefix = db->Prepare(L"SELECT substr(COALESCE(" + body + L",''),1,512) FROM history_items h WHERE id=?");
        for (const auto& item : deep) {
            Require(order.Step() && order.ColumnInt64(0) == item.id);
            prefix.Bind(1, item.id);
            Require(prefix.Step() && prefix.ColumnText(0) == item.textContent && item.searchPreview.empty());
            prefix.Reset();
        }
        Require(!order.Step());
        std::cerr << "[real/read-only] deep_browse_rows=" << deep.size() << '\n';
    }
    const auto images = history.ListPage(0, limit, L"", ItemKind::Image, 512);
    checkPage(images, Scalar(*db, L"SELECT count(*) FROM history_items WHERE item_kind='image'"), 0);
    for (const auto& row : images) Require(row.kind == ItemKind::Image);

    std::cerr << "[real/read-only] favorites and search\n";
    const auto favs = favorites.SearchPage(0, limit, L"", L"", FavoriteSortMode::RecentlyUsed, 512);
    checkPage(favs, Scalar(*db, L"SELECT count(*) FROM favorites"), 0);
    Require(std::is_sorted(favs.begin(), favs.end(), [](const auto& a, const auto& b) {
        return std::tie(a.pasteCount, a.updatedAt, a.orderRank) > std::tie(b.pasteCount, b.updatedAt, b.orderRank);
    }));
    // Sample needles from real text without printing either side of the comparison.
    auto locations = db->Prepare(L"SELECT wcx_folded_instr(original, first_needle) IS instr(folded, first_needle), "
        L"wcx_folded_instr(original, middle_needle) IS instr(folded, middle_needle), "
        L"wcx_folded_instr(original, late_needle) IS instr(folded, late_needle) "
        L"FROM (SELECT original, lower(original) AS folded, lower(substr(original, 1, 8)) AS first_needle, "
        L"lower(substr(original, 220, 8)) AS middle_needle, lower(substr(original, 513, 8)) AS late_needle "
        L"FROM (SELECT " + body + L" AS original FROM history_items AS h WHERE item_kind='text' "
        L"ORDER BY id DESC LIMIT 12 OFFSET 0) LIMIT -1 OFFSET 0)");
    while (locations.Step()) {
        for (int column = 0; column < 3; ++column) Require(locations.ColumnInt(column) == 1);
    }
    std::cerr << "[real/read-only] history search: building independent reference for all seven prefixes of connect\n";
    const auto expected = ReadReferenceMatches(*db, body);
    const auto historySnippet = ReferenceSearchPreviewSql({L"original", L"image_rel_path", L"thumb_rel_path"});
    auto historyPreview = db->Prepare(L"SELECT " + historySnippet + L" FROM (SELECT " + body +
        L" AS original, image_rel_path, thumb_rel_path FROM history_items AS h WHERE id=?2 LIMIT 1 OFFSET 0)");
    // Check complete projected fields for the medium prefix and its final narrowed query.
    auto historyProjection = db->Prepare(L"SELECT id, item_kind, substr(COALESCE(original,''),1,512), "
        L"COALESCE(image_rel_path,''), COALESCE(thumb_rel_path,''), COALESCE(legacy_content_type,''), "
        L"COALESCE(source_app,''), '', is_pinned, paste_count, order_rank, created_at, updated_at, "
        L"imported_legacy_id, COALESCE(imported_legacy_uuid,''), " + historySnippet +
        L" FROM (SELECT " + body + L" AS original, id, item_kind, image_rel_path, thumb_rel_path, legacy_content_type, "
        L"source_app, is_pinned, paste_count, order_rank, created_at, updated_at, imported_legacy_id, imported_legacy_uuid "
        L"FROM history_items AS h WHERE id=?2 LIMIT 1 OFFSET 0)");
    const auto checkPreview = [](Database::Statement& reference, const std::wstring& query, const auto& row) {
        reference.Bind(1, query);
        reference.Bind(2, row.id);
        Require(reference.Step() && reference.ColumnText(0) == row.searchPreview);
        reference.Reset();
    };
    const auto checkHistorySearch = [&](HistoryRepository& repository, const std::wstring& prefix, int pageLimit,
                                        const HistoryQueryPage* repeated = nullptr) {
        std::cerr << "[real/read-only] fixed_prefix_length=" << prefix.size() << " page_limit=" << pageLimit << " stage=repository\n";
        const auto page = repository.ListPage(0, pageLimit, prefix, std::nullopt, 512);
        std::cerr << "[real/read-only] fixed_prefix_length=" << prefix.size() << " stage=reference\n";
        const auto& matches = expected[prefix.size() - 1];
        const auto size = static_cast<size_t>(std::min(pageLimit, matches.count));
        Require(page.totalCount == matches.count && page.size() == size && matches.firstIds.size() >= size);
        const bool fullProjection = prefix == L"connect" || prefix == L"con";
        if (repeated) Require(fullProjection && repeated->totalCount == matches.count && repeated->size() == size);
        for (size_t index = 0; index < size; ++index) {
            Require(matches.firstIds[index] == page[index].id);
            auto& reference = fullProjection ? historyProjection : historyPreview;
            reference.Bind(1, prefix);
            reference.Bind(2, page[index].id);
            Require(reference.Step());
            Require(fullProjection ? HistoryProjectionMatches(reference, page[index])
                                   : reference.ColumnText(0) == page[index].searchPreview);
            if (repeated) Require(HistoryProjectionMatches(reference, (*repeated)[index]));
            reference.Reset();
        }
        return matches.count;
    };
    std::wstring prefix;
    int settledPrefixCount = 0;
    for (const auto ch : kSearchWord) {
        prefix += ch;
        const int verified = checkHistorySearch(history, prefix, limit);
        if (version >= 6 && prefix.size() <= 2 && verified > 2048) {
            const auto& last = expected[prefix.size() - 1].lastIds;
            const auto tail = history.ListPage(verified - static_cast<int>(last.size()), limit, prefix, {}, 512);
            Require(tail.totalCount == verified && tail.size() == last.size() && last.size() == 9);
            for (size_t i = 0; i < last.size(); ++i) {
                historyProjection.Bind(1, prefix);
                historyProjection.Bind(2, last[i]);
                Require(historyProjection.Step() && HistoryProjectionMatches(historyProjection, tail[i]));
                historyProjection.Reset();
            }
            std::cerr << "[real/read-only] broad_tail_rows=" << tail.size() << '\n';
        }
        if (prefix == L"con") settledPrefixCount = verified;
    }
    HistoryPageTimings freshTimings;
    HistoryRepository fresh(*db, &freshTimings); // Same pinned snapshot, no earlier repository reads.
    constexpr int freshLimit = kFreshLimit;
    const auto matchCount = checkHistorySearch(fresh, L"connect", freshLimit);
    Require(freshTimings.countPath == HistoryPageTimings::CountPath::Full &&
            freshTimings.sparse.cachedLarge.rows == 0 && freshTimings.sparse.cachedOther.rows == 0);
    Require(freshTimings.sparse.sharedFrameRows + freshTimings.sparse.sharedInlineRows <=
            freshTimings.sparse.fullOther.rows);
    std::cerr << "[real/read-only] shared_inline_rows=" << freshTimings.sparse.sharedInlineRows << '\n';
    const auto verifiedCreated = freshTimings.sparse.verifiedCreatedRows;
    const auto prefiltered = freshTimings.asciiBodyPrefilter;
    // Exercise the same zero-row hint as the typing worker. A store need not have
    // an eligible frame; compare all visible fields with full SQL in either case.
    HistoryPageTimings primeTimings;
    HistoryRepository primed(*db, &primeTimings);
    const auto hint = primed.ListPage(0, 0, L"conn", {}, 512, HistorySortMode::ListOrder, freshLimit);
    Require(hint.empty() && hint.totalCount == expected[3].count);
    const bool saved = primeTimings.primedFrame;
    Require(checkHistorySearch(primed, L"connect", freshLimit) == matchCount);
    Require(primeTimings.sparse.reusedFrameExcerpts <= static_cast<size_t>(saved));
    const bool reusableOrder = primeTimings.sparse.measured && !primeTimings.sparse.filteredOrder &&
        !primeTimings.sparse.fullLarge.rows && !primeTimings.sparse.cachedLarge.rows;
    std::cerr << "[real/read-only] primed_frame=" << saved
              << " reused_primed_excerpt=" << primeTimings.sparse.reusedFrameExcerpts << '\n';
    if (version >= 6 && hint.totalCount <= 512) {
        // Simulate clearing and retyping. Verify the restored IDs against the same independent SQL.
        ids.Reset();
        for (int offset : {0, limit}) {
            const auto cleared = primed.ListPage(offset, limit, L"", {}, 512);
            checkPage(cleared, count, offset);
            for (const auto& row : cleared) Require(ids.Step() && ids.ColumnInt64(0) == row.id);
            if (offset) Require(primeTimings.countPath == HistoryPageTimings::CountPath::ExactCache);
        }
        Require(!ids.Step());
        const auto repeated = primed.ListPage(0, 0, L"conn", {}, 512, HistorySortMode::ListOrder, freshLimit);
        Require(repeated.empty() && repeated.totalCount == hint.totalCount &&
                primeTimings.countPath == HistoryPageTimings::CountPath::ExactCache);
        Require(primeTimings.reusedPrimeSelection == (hint.totalCount > 0));
        std::cerr << "[real/read-only] repeated_prime_selection_hit=" << primeTimings.reusedPrimeSelection << '\n';
        Require(checkHistorySearch(primed, L"conn", limit) == hint.totalCount);
        Require(primeTimings.countPath == HistoryPageTimings::CountPath::ExactCache);
        Require(checkHistorySearch(primed, L"connect", freshLimit) == matchCount);
        Require(primeTimings.countPath == HistoryPageTimings::CountPath::ExactCache);
        Require(primeTimings.sparse.reusedOrder == reusableOrder);
        if (matchCount > 0 && matchCount <= kLastPageCheckLimit) {
            const auto& ordered = expected.back().firstIds;
            Require(ordered.size() == static_cast<size_t>(matchCount));
            for (int index : {0, matchCount / 2, matchCount - 1})
                Require(primed.FindIndex(ordered[index], L"connect") == index);
            std::cerr << "[real/read-only] retained_index_checks=3\n";
        }
        std::cerr << "[real/read-only] retyped_list_order_hit=" << primeTimings.sparse.reusedOrder << '\n';
        std::cerr << "[real/read-only] retyped_suffix_count_hit=1\n";
        // A backspace does not trigger a new hint. Check both a shorter extension
        // and the saved prefix against the independent original rows.
        Require(checkHistorySearch(primed, L"connec", limit) == expected[5].count);
        Require(primeTimings.countPath == HistoryPageTimings::CountPath::Narrow &&
                primeTimings.candidateCount == hint.totalCount);
        Require(checkHistorySearch(primed, L"conn", limit) == hint.totalCount);
        Require(primeTimings.countPath == HistoryPageTimings::CountPath::ExactCache);
        std::cerr << "[real/read-only] backspace_narrow_and_exact=1\n";
        std::cerr << "[real/read-only] repeated_prime_count_hit=1\n";
    }
    HistoryPageTimings mediumTimings;
    HistoryRepository medium(*db, &mediumTimings);
    Require(checkHistorySearch(medium, L"con", freshLimit) == settledPrefixCount);
    const auto mediumVerifiedCreated = mediumTimings.sparse.verifiedCreatedRows;
    const bool orderedMedium = mediumTimings.sparse.matchedIdScan &&
        !mediumTimings.sparse.fullLarge.rows && !mediumTimings.sparse.cachedLarge.rows;
    if (version >= 6 && mediumTimings.sparse.filteredOrder) {
        Require(mediumTimings.sparse.matchedIdScan && settledPrefixCount <= 2048);
        const int offset = settledPrefixCount - 9;
        const auto tail = medium.ListPage(offset, freshLimit, L"con", {}, 512);
        Require(mediumTimings.sparse.matchedIdScan && tail.size() == 9 &&
                expected[2].firstIds.size() == static_cast<size_t>(settledPrefixCount));
        for (size_t i = 0; i < tail.size(); ++i) {
            historyProjection.Bind(1, std::wstring(L"con"));
            historyProjection.Bind(2, expected[2].firstIds[offset + i]);
            Require(historyProjection.Step() && HistoryProjectionMatches(historyProjection, tail[i]));
            historyProjection.Reset();
        }
        std::cerr << "[real/read-only] medium_membership_tail=" << tail.size() << '\n';
        const auto context = medium.ListPage(0, limit, L"", {}, 512, HistorySortMode::FirstCaptured);
        checkPage(context, count, 0);
        for (int index : {0, settledPrefixCount / 2, settledPrefixCount - 1})
            Require(medium.FindIndex(expected[2].firstIds[index], L"con") == index);
        Require(checkHistorySearch(medium, L"con", limit) == settledPrefixCount);
        Require(mediumTimings.countPath == HistoryPageTimings::CountPath::ExactCache);
        std::cerr << "[real/read-only] medium_context_positions=3\n";
    }
    HistoryPageTimings narrowTimings;
    HistoryRepository narrowed(*db, &narrowTimings);
    Require(narrowed.ListPage(0, 0, L"con", {}, 512).totalCount == settledPrefixCount);
    if (narrowTimings.asciiBodyPrefilter) {
        const auto ftsRows = Scalar(*db, L"SELECT count(*) FROM (SELECT rowid FROM history_fts WHERE history_fts MATCH 'con*' LIMIT 2049)");
        Require(narrowTimings.countPath == HistoryPageTimings::CountPath::Full && ftsRows <= 2048);
        if (ftsRows > 1024) {
            // Audit the scalar against all logical originals as before; these
            // totals are not raw-branch savings on a packed store.
            std::cerr << "[real/read-only] stage=medium_ascii_diagnostic\n";
            auto rejected = db->Prepare(L"SELECT count(*), COALESCE(sum(length(CAST(original AS BLOB))),0), "
                L"COALESCE(sum(COALESCE(original,'') LIKE '%con%'),0) FROM (SELECT " + body +
                L" AS original FROM history_items AS h NOT INDEXED WHERE item_kind='text' "
                L"AND id NOT IN (SELECT rowid FROM history_fts WHERE history_fts MATCH 'con*') LIMIT -1 OFFSET 0) "
                L"WHERE NOT wcx_may_contain_ascii_word(original,'con')");
            Require(rejected.Step() && rejected.ColumnInt64(2) == 0);
            std::cerr << "[real/read-only] medium_prefix_fts_rows=" << ftsRows << " ruled_out_prefix_bodies=" << rejected.ColumnInt(0)
                      << " ruled_out_prefix_body_bytes=" << rejected.ColumnInt64(1) << '\n';
        }
    }
    // Mirror the queued prefix and its neighbor, then check the repeated suffix against
    // the same independent 16-column reference. Not every store has a divergent hit.
    std::optional<HistoryQueryPage> repeatedSuffix;
    if (version >= 6 && settledPrefixCount <= 2048 && matchCount > 0 && matchCount <= kLastPageCheckLimit) {
        if (settledPrefixCount > freshLimit) {
            const auto next = medium.ListPage(freshLimit, freshLimit, L"con", {}, 512);
            Require(next.totalCount == settledPrefixCount &&
                    next.size() == static_cast<size_t>(std::min(freshLimit, settledPrefixCount - freshLimit)));
            Require(expected[2].firstIds.size() >= freshLimit + next.size());
            for (size_t i = 0; i < next.size(); ++i) Require(next[i].id == expected[2].firstIds[freshLimit + i]);
            std::cerr << "[real/read-only] adjacent_prefix_rows=" << next.size() << '\n';
        }
        const auto firstSuffix = medium.ListPage(0, freshLimit, L"connect", {}, 512);
        Require(firstSuffix.totalCount == matchCount);
        const bool paired = mediumTimings.countPath == HistoryPageTimings::CountPath::Narrow &&
            mediumTimings.candidateCount > kLastPageCheckLimit;
        std::cerr << "[real/read-only] first_suffix_reused_excerpts=" << mediumTimings.sparse.reusedFrameExcerpts << '\n';
        repeatedSuffix = medium.ListPage(0, freshLimit, L"connect", {}, 512);
        Require(firstSuffix.size() == repeatedSuffix->size());
        for (size_t i = 0; i < firstSuffix.size(); ++i) {
            const auto& repeated = (*repeatedSuffix)[i];
            Require(firstSuffix[i].id == repeated.id && firstSuffix[i].textContent == repeated.textContent &&
                    firstSuffix[i].searchPreview == repeated.searchPreview);
        }
        std::cerr << "[real/read-only] repeated_suffix_reused_excerpts=" << mediumTimings.sparse.reusedFrameExcerpts << '\n';
        Require(mediumTimings.sparse.reusedInlineExcerpts + mediumTimings.sparse.reusedFrameExcerpts <=
                mediumTimings.sparse.cachedOther.rows);
        std::cerr << "[real/read-only] repeated_suffix_reused_inline=" << mediumTimings.sparse.reusedInlineExcerpts << '\n';
        if (paired) {
            Require(checkHistorySearch(medium, L"con", limit) == settledPrefixCount);
            Require(mediumTimings.countPath == HistoryPageTimings::CountPath::ExactCache);
            if (orderedMedium) {
                Require(mediumTimings.sparse.reusedOrder && !mediumTimings.sparse.matchedIdScan);
                std::cerr << "[real/read-only] medium_order_hit=1\n";
            }
            Require(checkHistorySearch(medium, L"connect", limit) == matchCount);
            Require(mediumTimings.countPath == HistoryPageTimings::CountPath::ExactCache);
            std::cerr << "[real/read-only] paired_count_hits=2\n";
        }
    }
    Require(checkHistorySearch(narrowed, L"connect", freshLimit, repeatedSuffix ? &*repeatedSuffix : nullptr) == matchCount);
    const bool usedNarrowScreen = narrowTimings.countPath == HistoryPageTimings::CountPath::Narrow && narrowTimings.asciiBodyPrefilter;
    if (usedNarrowScreen) {
        Require(narrowTimings.candidateCount == settledPrefixCount);
        // Reconstruct the prefix's text candidates not already accepted by the final FTS. Only totals leave this check.
        std::cerr << "[real/read-only] stage=narrow_ascii_diagnostic\n";
        // The oracle already enumerated these candidates in this pinned snapshot. If the
        // entire prefix fits, avoid decoding unrelated rows just to regenerate the same set.
        std::wstring candidateGate;
        if (expected[2].firstIds.size() == static_cast<size_t>(settledPrefixCount)) {
            candidateGate = L" AND id IN (NULL";
            for (auto id : expected[2].firstIds) candidateGate += L"," + std::to_wstring(id);
            candidateGate += L") ";
        }
        auto bodies = db->Prepare(L"SELECT wcx_may_contain_ascii_word(original,'connect'), "
            L"COALESCE(original,'') LIKE '%connect%', length(CAST(original AS BLOB)) FROM (SELECT " + body +
            L" AS original, id IN (SELECT rowid FROM history_fts WHERE history_fts MATCH 'con*') AS prefix_fts, "
            L"image_rel_path, thumb_rel_path FROM history_items AS h WHERE item_kind='text' " + candidateGate +
            L"AND id NOT IN (SELECT rowid FROM history_fts WHERE history_fts MATCH 'connect*') LIMIT -1 OFFSET 0) "
            L"WHERE prefix_fts OR original LIKE '%con%' OR image_rel_path LIKE '%con%' OR thumb_rel_path LIKE '%con%' LIMIT 2049");
        int checked = 0, ruledOut = 0;
        long long ruledOutBytes = 0;
        while (bodies.Step()) {
            ++checked;
            if (bodies.ColumnInt(0)) continue;
            Require(!bodies.ColumnInt(1)); // Even a separate path match must not mask a missed body match.
            ++ruledOut;
            ruledOutBytes += bodies.ColumnInt64(2);
        }
        Require(checked <= settledPrefixCount);
        std::cerr << "[real/read-only] non_fts_text_candidates=" << checked << " ruled_out_bodies=" << ruledOut
                  << " ruled_out_body_bytes=" << ruledOutBytes << '\n';
    }
    int checkedIds = std::min(freshLimit, matchCount);
    // Compare the rest of a bounded result against the independently ordered IDs.
    if (checkedIds < matchCount && matchCount <= kLastPageCheckLimit) {
        const auto& allIds = expected.back().firstIds;
        Require(allIds.size() == static_cast<size_t>(matchCount));
        while (checkedIds < matchCount) {
            const auto next = fresh.ListPage(checkedIds, freshLimit, L"connect", std::nullopt, 512);
            Require(next.totalCount == matchCount && static_cast<int>(next.size()) == std::min(freshLimit, matchCount - checkedIds));
            const auto narrowPage = narrowed.ListPage(checkedIds, freshLimit, L"connect", {}, 512);
            Require(narrowPage.totalCount == matchCount && narrowPage.size() == next.size());
            for (size_t i = 0; i < next.size(); ++i) {
                Require(allIds[checkedIds] == next[i].id && narrowPage[i].id == next[i].id);
                ++checkedIds;
            }
        }
    }
    // Check the actual first selection, not an unrelated recent row. Cap the full-body comparison; report absence honestly.
    std::cerr << "[real/read-only] stage=selected_preview\n";
    int comparedPreviews = 0, reusedPreviews = 0, incrementalPreviews = 0;
    const auto selected = fresh.ListPage(0, 1, L"connect", {}, 512);
    if (!selected.empty() && selected.front().kind == ItemKind::Text) {
        const auto id = selected.front().id;
        const std::wstring rawStorage = version == 5 ? L"1" : L"h.text_z IS NULL";
        auto reference = db->Prepare(L"SELECT original, is_raw FROM (SELECT " + body +
            L" AS original, " + rawStorage + L" AS is_raw FROM history_items AS h WHERE id=? LIMIT 1 OFFSET 0) "
            L"WHERE typeof(original)='text' AND length(CAST(original AS BLOB)) <= 67108864");
        reference.Bind(1, id);
        if (reference.Step()) {
            HistoryPreviewReadTimings miss, hit;
            const auto first = fresh.LoadSharedPreviewText(id, &miss);
            const auto repeat = fresh.LoadSharedPreviewText(id, &hit);
            Require(first && repeat && *first == reference.ColumnText(0));
            Require(first == repeat || *first == *repeat);
            Require((first == repeat) == (first->size() > 64 * 1024 / sizeof(wchar_t)));
            Require(miss.path != HistoryPreviewReadTimings::Path::Reused &&
                    (hit.path == HistoryPreviewReadTimings::Path::Reused) == (first == repeat));
            incrementalPreviews = miss.path == HistoryPreviewReadTimings::Path::IncrementalUtf16le;
            // A packed selection still gets the full comparison; it cannot take the raw incremental path.
            Require(!incrementalPreviews || reference.ColumnInt(1) == 1);
            comparedPreviews = 1;
            reusedPreviews = first == repeat;
        }
    }
    std::cerr << "[real/read-only] stage=favorites_search\n";
    const auto favoritesMatches = favorites.SearchPage(0, limit, L"connect", L"", FavoriteSortMode::RecentUpdated, 512);
    const std::wstring favoriteFtsKey = version == 7 ? L"f.fts_id" : L"f.rowid";
    auto favoriteCount = db->Prepare(L"SELECT count(*) FROM favorites AS f WHERE " + favoriteFtsKey + L" IN "
        L"(SELECT rowid FROM favorites_fts WHERE favorites_fts MATCH 'connect*') OR title LIKE '%connect%' "
        L"OR note LIKE '%connect%' OR " + favBody + L" LIKE '%connect%' OR image_rel_path LIKE '%connect%' OR thumb_rel_path LIKE '%connect%'");
    Require(favoriteCount.Step());
    checkPage(favoritesMatches, favoriteCount.ColumnInt(0), 0);
    auto favoritePreview = db->Prepare(L"SELECT " + ReferenceSearchPreviewSql({favBody.c_str(), L"note", L"title", L"image_rel_path", L"thumb_rel_path"}) +
                                       L" FROM favorites AS f WHERE id=?2");
    for (const auto& row : favoritesMatches) checkPreview(favoritePreview, L"connect", row);
    std::cerr << "[real/read-only] history_rows=" << count << " connect_matches=" << matchCount
              << " fresh_projection_rows=" << std::min(freshLimit, matchCount)
              << " index_verified_created_rows=" << verifiedCreated << " matched_ids_checked=" << checkedIds
              << " medium_index_verified_created_rows=" << mediumVerifiedCreated
              << " ascii_body_prefilter=" << prefiltered << " settled_prefix_count=" << settledPrefixCount
              << " narrow_body_prefilter=" << usedNarrowScreen << " full_previews_compared=" << comparedPreviews
              << " full_previews_reused=" << reusedPreviews << " incremental_full_previews=" << incrementalPreviews << '\n';
}

bool CheckActiveDatabase() {
    try {
        const auto root = DataRootLocator::ResolveActiveDataDirectory(
            AppPaths::BootstrapPath(), AppPaths::DefaultDataDirectory());
        if (root.empty()) throw std::runtime_error("unavailable active data root");
        CheckDatabase(AppPaths::DatabasePathForTest(root));
        std::cerr << "[real/read-only] PASS; fixtures run: 0\n";
        return true;
    } catch (...) {
        std::cerr << "[real/read-only] FAIL: active database unavailable, incompatible, timed out or inconsistent; no migration or fixture fallback.\n";
        return false;
    }
}
} // namespace winclipboardx::test
