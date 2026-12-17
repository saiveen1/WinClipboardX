#include "storage/HistoryRepository.h"

#include "core/SearchNormalizer.h"
#include "core/ContentFingerprint.h"
#include "core/HistoryPrimeHandoff.h"
#include "storage/BodyCodec.h"
#include "storage/Schema.h"
#include "storage/SearchCandidates.h"
#include "storage/HistoryProjection.h"
#include "storage/SearchMatchWindow.h"

#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>

namespace winclipboardx {
namespace {

constexpr int kPrefixCandidateLimit = 2048; // 16 KiB of IDs, for narrowing only above the sparse-page limit.
constexpr size_t kProjectionRows = 64;
constexpr size_t kProtectedLargeRows = kProjectionRows / 4;
constexpr size_t kMaxProjectionUnits = 8192;
constexpr auto kPathMatchesSql = L"SELECT id FROM history_items "
    L"WHERE (image_rel_path IS NOT NULL OR thumb_rel_path IS NOT NULL) "
    L"AND (image_rel_path LIKE ? OR thumb_rel_path LIKE ?)";

Database::Statement PrepareProjectedRow(Database& db, std::wstring_view needle) {
    return db.Prepare(HistoryRowSql(L"?2", HistorySearchPreviewSql(false, needle, L"?4"), true, false) + L"WHERE id=?3");
}

size_t ProjectionUnits(const HistoryItem& item) {
    return item.textContent.size() + item.imageRelPath.size() + item.thumbRelPath.size() +
        item.legacyContentType.size() + item.sourceApp.size() + item.importedLegacyUuid.size() + item.searchPreview.size();
}

void BindOptionalText(Database::Statement& statement, const int index, const std::wstring& value) {
    if (value.empty()) {
        statement.Bind(index, nullptr);
        return;
    }

    statement.Bind(index, value);
}

std::wstring BaseHistoryCountSql() {
    return L"SELECT COUNT(*) FROM history_items ";
}

std::wstring TimelineTimeSql(const HistorySortMode mode) {
    const std::wstring column = mode == HistorySortMode::FirstCaptured ? L"created_at" : L"updated_at";
    // Legacy imports can store Unix seconds alongside native milliseconds.
    return L"CASE WHEN " + column + L" BETWEEN 1000000000 AND 9999999999 THEN " +
        column + L" * 1000 ELSE " + column + L" END";
}

// A seconds value can only produce a multiple of 1000 inside this normalized interval.
bool UnambiguousCaptureKey(long long key) {
    return key < 1000000000000LL || key > 9999999999000LL || key % 1000 != 0;
}

std::wstring HistoryTextMatchSql(const SearchQueryPlan& plan, bool packed, bool asciiBodyPrefilter,
                                 const BodyScreenMask* mask = nullptr) {
    std::wstring sql = L"item_kind = 'text' AND (";
    if (!plan.ftsQuery.empty())
        sql += L"id IN (SELECT rowid FROM history_fts WHERE history_fts MATCH ?) OR ";
    return sql + BodyMatchSql(plan, packed, BodyStore::History, asciiBodyPrefilter, mask) + L")";
}

std::wstring AppendHistoryFilters(
    bool packed,
    std::wstring sql,
    const SearchQueryPlan& queryPlan,
    const std::optional<ItemKind>& kindFilter,
    const bool useCjkCandidates,
    bool hasWhereClause = false, bool asciiBodyPrefilter = false, const BodyScreenMask* mask = nullptr) {
    if (kindFilter.has_value()) {
        sql += hasWhereClause ? L"AND item_kind = ? " : L"WHERE item_kind = ? ";
        hasWhereClause = true;
    }

    if (useCjkCandidates) {
        sql += hasWhereClause ? L"AND id IN (" : L"WHERE id IN (";
        if (kindFilter != ItemKind::Image) {
            // CROSS JOIN keeps MATCH as the driving scan. Reordering this join
            // can otherwise run the MATCH expression once per text history row.
            sql += L"SELECT h.id FROM history_fts CROSS JOIN history_items h ON h.id = history_fts.rowid "
                L"WHERE history_fts MATCH ? AND h.item_kind = 'text' UNION ALL ";
        }
        sql += kPathMatchesSql;
        sql += L") ";
    } else if (!queryPlan.normalizedQuery.empty()) {
        sql += hasWhereClause ? L"AND (" : L"WHERE (";
        if (kindFilter != ItemKind::Image) {
            sql += L"(" + HistoryTextMatchSql(queryPlan, packed, asciiBodyPrefilter, mask) + L") OR ";
        }
        sql += SearchPathPredicate(queryPlan);
        sql += L") ";
    }

    return sql;
}

void BindHistoryFilters(
    bool packed,
    Database::Statement& statement,
    int& bindIndex,
    const SearchQueryPlan& queryPlan,
    const std::optional<ItemKind>& kindFilter,
    const bool useCjkCandidates, bool asciiBodyPrefilter = false, const BodyScreenMask* mask = nullptr) {
    if (kindFilter.has_value()) {
        statement.Bind(bindIndex++, std::wstring(ToStorageValue(*kindFilter)));
    }

    if (queryPlan.normalizedQuery.empty()) {
        return;
    }

    if (useCjkCandidates) {
        if (kindFilter != ItemKind::Image) {
            statement.Bind(bindIndex++, queryPlan.ftsQuery);
        }
        statement.Bind(bindIndex++, queryPlan.likePattern);
        statement.Bind(bindIndex++, queryPlan.likePattern);
        return;
    }

    if (kindFilter != ItemKind::Image) {
        if (!queryPlan.ftsQuery.empty()) statement.Bind(bindIndex++, queryPlan.ftsQuery);
        BindBodyMatch(statement, bindIndex, queryPlan, packed, asciiBodyPrefilter, mask);
    }
    statement.Bind(bindIndex++, queryPlan.likePattern);
    statement.Bind(bindIndex++, queryPlan.likePattern);
}

Database::Statement ExactTextLookup(Database& db, bool packed, std::wstring select, const FingerprintedText& text) {
    auto statement = db.Prepare(select +
        L"WHERE item_kind = 'text' AND dedup_key = ? AND " + LogicalBodySql(packed, BodyStore::History) + L" = ? COLLATE BINARY "
        L"ORDER BY is_pinned DESC, updated_at DESC, id DESC LIMIT 1");
    statement.Bind(1, text.key);
    statement.Bind(2, text.body);
    return statement;
}

// A single match needs no sort. An ambiguous key must use the original ordered
// SQL query, including its binary comparison against every possible source.
bool IsOnlyExactCandidate(Database& db, Database::Statement& row, long long id, const std::wstring& text) {
    if (row.ColumnInt(1)) return row.ColumnInt(2) != 0 && !row.Step();

    const auto cancelled = [&] { return db.IsCancellationRequested(); };
    const auto data = row.ColumnBlob(2);
    // An inline BLOB is borrowed from the current row. Compare before stepping.
    if (!data.empty()) return BodyFrameEquals(data, text, cancelled) && !row.Step();

    // Empty BLOBs mark side frames. Avoid decoding one twice when multiple
    // candidates require the ordered query anyway.
    if (row.Step()) return false;
    auto frame = db.OpenHistoryFrame(id);
    return frame && BodyFrameEquals(frame->Next(), text, cancelled, [&] { return frame->Next(); });
}

std::optional<std::wstring> ReadPreviewColumn(Database& db, bool packed, long long id,
    HistoryPreviewReadTimings* timings, HistoryPreviewReadTimings::Clock::time_point began) {
    using Clock = HistoryPreviewReadTimings::Clock;
    auto row = db.Prepare(L"SELECT item_kind, " + ProjectBodySql(packed, BodyStore::History, 0) +
        L" FROM history_items WHERE id=?");
    row.Bind(1, id);
    if (!row.Step() || ItemKindFromStorage(row.ColumnText(0)) != ItemKind::Text) return std::nullopt;
    const auto selected = timings ? Clock::now() : Clock::time_point{};
    auto text = row.ColumnText(1);
    if (timings) *timings = {HistoryPreviewReadTimings::Path::Column, selected - began, Clock::now() - selected};
    return text;
}

}  // namespace

HistoryRepository::HistoryRepository(Database& db, HistoryPageTimings* timings)
    : db_(db), timings_(timings) {}

HistoryRepository::ExcerptHit HistoryRepository::ExcerptHit::Locate(std::wstring_view preview, std::wstring_view word) {
    // Neither ellipsis can introduce an ASCII word or complete one cut off by clipping.
    const auto* start = preview.data();
    const auto* end = start + preview.size();
    const auto* hit = FindFoldedHit(start, end, word.data(), static_cast<int>(word.size()));
    if (hit == end) return {};
    return {static_cast<size_t>(hit - start), word.size()};
}

bool HistoryRepository::ExcerptHit::Matches(std::wstring_view preview, std::wstring_view word) const {
    if (!units || word.size() < units || offset + word.size() > preview.size()) return false;
    // A longer word at the proven first hit cannot occur earlier: its prefix would have matched there.
    const auto* hit = preview.data() + offset;
    return FindFoldedHit(hit, hit + word.size(), word.data(), static_cast<int>(word.size())) == hit;
}

void HistoryRepository::CachedProjection::RememberExtension(std::wstring_view word, const std::wstring& preview) {
    // A longer word can first appear elsewhere. Keep the shorter proof for backspacing.
    // Keep the second proof limited to unambiguous body-only rows.
    if (!first.units || word.size() <= first.units || !item.imageRelPath.empty() || !item.thumbRelPath.empty() ||
        !first.Matches(item.searchPreview, word.substr(0, first.units)) ||
        ProjectionUnits(item) + preview.size() > kMaxProjectionUnits) return;
    const auto hit = ExcerptHit::Locate(preview, word);
    if (!hit.units) return;
    extendedPreview = preview;
    extended = hit;
}

long long HistoryRepository::InsertText(
    const std::wstring& text,
    const std::wstring& /*dedupKey*/,
    const bool pinned,
    const long long timestamp) {
    return InsertText(FingerprintedText(text), pinned, timestamp);
}

long long HistoryRepository::InsertText(const FingerprintedText& text, const bool pinned, const long long timestamp) {
    return InsertTextRow(text, pinned, timestamp, false);
}

long long HistoryRepository::InsertCapturedText(const FingerprintedText& text, const long long timestamp) {
    // A normal insert writes the raw row, adds a frame, then removes the raw
    // body. Skip those transient overflow pages for both inline and side frames.
    // On smaller bodies checking the layout costs more than the writes saved.
    // A leading BOM can be interpreted differently on overflow-page reads.
    // Leave it, as well as extreme inputs near SQLite row limits, on the normal path.
    if (text.body.size() < Database::kMinPackedCaptureUnits || text.body.size() > 32u * 1024 * 1024 ||
        text.body.front() == 0xfeff || text.body.front() == 0xfffe || !CanInsertPackedHistory(db_))
        return InsertText(text, false, timestamp);

    // Let SQLite project the bound value into the store encoding first.
    // Keep the exact codec and dictionary used by the ordinary triggers.
    auto pack = db_.Prepare(
        L"SELECT frame,coalesce(wc_p32_summary(?2,(SELECT spec FROM main.history_body_dictionary "
        L"WHERE singleton=1)),X''),side FROM (SELECT wc_utf16_bytes(?2)>262144 AS side, "
        L"wc_pack_legacy(?2) AS frame LIMIT 1 OFFSET 0) WHERE length(frame)>0");
    Database::BindHistoryInsertBody(pack, text.body);
    if (!pack.Step()) {
        pack.Reset();
        return InsertText(text, false, timestamp);
    }

    const bool side = pack.ColumnInt(2) != 0;
    const auto summary = pack.ColumnBlob(1);
    if (!summary.empty() && (side ? summary.size() < 65 || summary[64] != 0 || (summary.size() - 65) % 64
                                  : summary.size() != 64))
        throw std::runtime_error("Invalid history summary");

    // The caller rolls back on any failure after the metadata insert.
    const auto id = InsertTextRow(text, false, timestamp, true);
    if (side) {
        auto frame = db_.Prepare(L"INSERT INTO main.history_bodies(doc,frame) VALUES(?1,?2)");
        frame.Bind(1, id);
        frame.BindBlob(2, pack.ColumnBlob(0));
        if (frame.ExecuteChanges() != 1) throw std::runtime_error("History frame was not inserted");
    }
    // A missing or unusable dictionary supplies no evidence. A 65-byte
    // summary is distinct: write a real document mask and an empty block BLOB.
    if (!summary.empty()) {
        auto screen = db_.Prepare(L"INSERT INTO main.history_body_screen(doc,bits,blocks) VALUES(?1,?2,?3)");
        screen.Bind(1, id);
        screen.BindBlob(2, summary.substr(0, 64));
        if (side) screen.BindBlob(3, summary.substr(65));
        else screen.Bind(3, nullptr);
        if (screen.ExecuteChanges() != 1) throw std::runtime_error("History screen was not inserted");
    }
    // Only set text_z. An UPDATE OF text_content would clear the side tables.
    auto write = db_.TakeHistoryStatement(Database::HistorySql::SetBodyFrame);
    auto& mark = write.statement;
    mark.Bind(1, id);
    mark.BindBlob(2, side ? std::string_view{} : pack.ColumnBlob(0));
    pack.Reset();
    if (mark.ExecuteChanges() != 1 || db_.LastInsertRowId() != id)
        throw std::runtime_error("History frame marker was not set");
    db_.ReturnHistoryStatement(std::move(write));
    return id;
}

long long HistoryRepository::InsertTextRow(const FingerprintedText& text, const bool pinned,
                                            const long long timestamp, const bool packed) {
    auto write = db_.TakeHistoryStatement(Database::HistorySql::InsertText);
    auto& insert = write.statement;
    insert.Bind(1, std::wstring(ToStorageValue(ItemKind::Text)));
    if (packed) insert.Bind(2, nullptr);
    else Database::BindHistoryInsertBody(insert, text.body);
    insert.Bind(3, nullptr);
    insert.Bind(4, nullptr);
    insert.Bind(5, nullptr);
    insert.Bind(6, nullptr);
    insert.Bind(7, text.key);
    insert.Bind(8, SearchNormalizer::BuildIndexTerms(text.body));
    insert.Bind(9, pinned);
    insert.Bind(10, timestamp);
    insert.Bind(11, timestamp);
    insert.Bind(12, timestamp);
    insert.Bind(13, nullptr);
    insert.Bind(14, nullptr);
    if (packed) {
        if (insert.ExecuteChanges() != 1) throw std::runtime_error("History metadata was not inserted");
    } else insert.Execute();
    const auto id = db_.LastInsertRowId();
    db_.ReturnHistoryStatement(std::move(write));
    return id;
}

std::optional<HistoryItem> HistoryRepository::FindExactText(const std::wstring& text) const {
    const auto snapshot = PinPageSnapshot(db_);
    const bool packed = HasPackedBodies(db_);
    auto match = ExactTextLookup(db_, packed, HistorySelectSql(packed, 0), FingerprintedText(text));
    if (!match.Step()) return std::nullopt;
    return ReadHistoryItem(match);
}

std::optional<long long> HistoryRepository::FindExactTextId(const FingerprintedText& text) const {
    // An explicit transaction (including capture's BEGIN IMMEDIATE) already
    // keeps the schema check, candidate lookup and side-frame read together.
    std::optional<Database::Statement> snapshot;
    if (db_.IsAutocommit()) snapshot.emplace(PinPageSnapshot(db_));
    const bool packed = HasPackedBodies(db_);
    if (packed) {
        // Verify short raw text in SQLite. For a longer body, leave the comparison
        // NULL until a raw candidate exists, avoiding a large transient text copy.
        auto query = db_.TakeHistoryStatement(Database::HistorySql::FingerprintCandidates);
        auto& candidates = query.statement;
        candidates.Bind(1, text.key);
        if (text.body.size() <= 512) candidates.Bind(2, text.body);
        else candidates.Bind(2, nullptr);
        if (!candidates.Step()) {
            db_.ReturnHistoryStatement(std::move(query));
            return std::nullopt;
        }
        const auto id = candidates.ColumnInt64(0);
        const bool exact = IsOnlyExactCandidate(db_, candidates, id, text.body);
        // A mismatch or a second row can leave the cursor on SQLITE_ROW.
        db_.ReturnHistoryStatement(std::move(query));
        if (exact) return id;
    }
    auto match = ExactTextLookup(db_, packed, L"SELECT id FROM history_items ", text);
    if (!match.Step()) return std::nullopt;
    return match.ColumnInt64(0);
}

std::optional<std::wstring> HistoryRepository::ReadPreviewText(const long long id, HistoryPreviewReadTimings* timings) const {
    using Clock = HistoryPreviewReadTimings::Clock;
    if (timings) *timings = {};
    const auto began = timings ? Clock::now() : Clock::time_point{};
    const auto snapshot = PinPageSnapshot(db_);
    return ReadPreviewColumn(db_, HasPackedBodies(db_), id, timings, began);
}

std::shared_ptr<const std::wstring> HistoryRepository::LoadSharedPreviewText(const long long id, HistoryPreviewReadTimings* timings) const {
    if (timings) *timings = {};
    const auto snapshot = PinPageSnapshot(db_); // Validate the token and, on a miss, read the text in the same snapshot.
    if (db_.IsCancellationRequested()) throw std::runtime_error("History preview read cancelled");
    const bool canReuse = db_.IsAutocommit();
    const auto token = canReuse ? db_.ChangeToken() : DatabaseChangeToken{};
    if (canReuse && lastPreview_.id == id && lastPreview_.token == token) {
        if (auto body = lastPreview_.body.lock()) {
            if (timings) timings->path = HistoryPreviewReadTimings::Path::Reused;
            return body;
        }
    }
    lastPreview_ = {};
    using Clock = HistoryPreviewReadTimings::Clock;
    const auto began = timings ? Clock::now() : Clock::time_point{};
    auto loadStart = began;
    const bool packed = HasPackedBodies(db_);
    bool raw = !packed;
    bool sideFrame = false;
    if (packed) {
        auto marker = db_.Prepare(L"SELECT text_z IS NULL, length(text_z)=0, item_kind FROM history_items WHERE id=?");
        marker.Bind(1, id);
        if (!marker.Step()) return {};
        raw = marker.ColumnInt(0) != 0;
        sideFrame = marker.ColumnInt(1) != 0;
        if (sideFrame && ItemKindFromStorage(marker.ColumnText(2)) != ItemKind::Text) return {};
    }
    auto text = raw ? db_.TryReadLargeHistoryText(id, timings ? &loadStart : nullptr) : std::optional<std::wstring>{};
    if (sideFrame) {
        // Check for a superseding selection between input slices as well as output chunks.
        if (db_.IsCancellationRequested()) throw std::runtime_error("History preview read cancelled");
        auto frame = db_.OpenHistoryFrame(id);
        if (!frame) throw std::runtime_error("Missing history preview frame");
        if (timings) loadStart = Clock::now();
        text = DecodeBodyPreview(frame->Next(), [&] { return db_.IsCancellationRequested(); },
                                 [&] { return frame->Next(); });
        if (timings) *timings = {HistoryPreviewReadTimings::Path::SideFrame, loadStart - began, Clock::now() - loadStart};
    } else if (text) {
        if (timings) *timings = {HistoryPreviewReadTimings::Path::IncrementalUtf16le, loadStart - began, Clock::now() - loadStart};
    } else {
        if (db_.IsCancellationRequested()) throw std::runtime_error("History preview read cancelled");
        text = ReadPreviewColumn(db_, packed, id, timings, began);
    }
    if (!text) return {};
    auto body = std::make_shared<const std::wstring>(std::move(*text));
    // Reuse only large bodies still owned by a consumer; never keep clipboard text alive for another query.
    if (canReuse && body->size() > 64 * 1024 / sizeof(wchar_t)) lastPreview_ = {token, id, body};
    return body;
}

void HistoryRepository::RefreshCapturedText(const long long id, const long long timestamp) {
    auto write = db_.TakeHistoryStatement(Database::HistorySql::RefreshCapturedText);
    write.statement.Bind(1, timestamp);
    write.statement.Bind(2, timestamp);
    write.statement.Bind(3, id);
    write.statement.Execute();
    db_.ReturnHistoryStatement(std::move(write));
}

long long HistoryRepository::InsertImage(
    const std::wstring& imageRelPath,
    const std::wstring& thumbRelPath,
    const std::wstring& dedupKey,
    const bool pinned,
    const long long timestamp) {
    auto insert = db_.Prepare(
        L"INSERT INTO history_items ("
        L"item_kind, text_content, image_rel_path, thumb_rel_path, legacy_content_type, source_app, "
        L"dedup_key, search_terms, is_pinned, paste_count, order_rank, created_at, updated_at, "
        L"imported_legacy_id, imported_legacy_uuid"
        L") VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, 0, ?, ?, ?, ?, ?)");
    insert.Bind(1, std::wstring(ToStorageValue(ItemKind::Image)));
    insert.Bind(2, nullptr);
    BindOptionalText(insert, 3, imageRelPath);
    BindOptionalText(insert, 4, thumbRelPath);
    insert.Bind(5, nullptr);
    insert.Bind(6, nullptr);
    insert.Bind(7, dedupKey);
    insert.Bind(8, std::wstring());
    insert.Bind(9, pinned);
    insert.Bind(10, timestamp);
    insert.Bind(11, timestamp);
    insert.Bind(12, timestamp);
    insert.Bind(13, nullptr);
    insert.Bind(14, nullptr);
    insert.Execute();
    return db_.LastInsertRowId();
}

std::optional<long long> HistoryRepository::RefreshRecentImage(const std::wstring& dedupKey,
    const std::wstring& imageRelPath, const std::wstring& thumbRelPath,
    const unsigned int window, const long long timestamp) {
    // The bounded window is the current displayed history, not a cache of recyclable row IDs.
    auto recent = db_.Prepare(
        L"SELECT id FROM (SELECT id, item_kind, dedup_key, is_pinned, order_rank, updated_at FROM history_items "
        L"ORDER BY is_pinned DESC, order_rank DESC, updated_at DESC, id DESC LIMIT ?) "
        L"WHERE item_kind = 'image' AND dedup_key = ? "
        L"ORDER BY is_pinned DESC, order_rank DESC, updated_at DESC, id DESC LIMIT 1");
    recent.Bind(1, static_cast<long long>(window));
    recent.Bind(2, dedupKey);
    if (!recent.Step()) return std::nullopt;
    const auto id = recent.ColumnInt64(0);
    auto update = db_.Prepare(L"UPDATE history_items SET image_rel_path=?, thumb_rel_path=?, "
        L"order_rank=?, updated_at=? WHERE id=?");
    BindOptionalText(update, 1, imageRelPath);
    BindOptionalText(update, 2, thumbRelPath);
    update.Bind(3, timestamp);
    update.Bind(4, timestamp);
    update.Bind(5, id);
    update.Execute();
    return id;
}

void HistoryRepository::CountCache::RememberListOrder(int offset, const std::vector<HistoryItem>& rows) {
    primeRows = 0; // A swap can change the position of the priming candidate.
    // Put the proven list prefix first without dropping candidates or retaining
    // another ID vector. Each page has at most 512 rows, the set at most 2048.
    for (; orderedRows < offset + static_cast<int>(rows.size()); ++orderedRows) {
        const auto next = matchedIds.begin() + orderedRows;
        const auto found = std::find(next, matchedIds.end(), rows[orderedRows - offset].id);
        if (found == matchedIds.end()) break;
        std::iter_swap(next, found);
    }
}

HistoryQueryPage HistoryRepository::ListPage(
    const int offset,
    const int limit,
    const std::wstring& query,
    const std::optional<ItemKind> kindFilter,
    const int textPreviewLength,
    const HistorySortMode sortMode,
    const int primeHistoryRows,
    HistoryPrimeHandoff* handoff) const {
    if (timings_) {
        *timings_ = {};
        timings_->began = std::chrono::steady_clock::now();
    }
    const auto queryPlan = SearchNormalizer::BuildQueryPlan(query);
    const auto snapshot = PinPageSnapshot(db_);
    const bool packed = HasPackedBodies(db_);
    const bool canCache = db_.IsAutocommit();
    const auto token = canCache ? db_.ChangeToken() : DatabaseChangeToken{};
    if (!canCache || !countCache_ || !(countCache_->token == token) || projectionLength_ != textPreviewLength) {
        projections_.clear();
        largeProjections_.clear();
        projectionLength_ = textPreviewLength;
    }
    if (timings_) timings_->snapshotReady = std::chrono::steady_clock::now();
    // A count read inside a transaction must not survive a later rollback.
    if (!canCache) {
        countCache_.reset();
    }
    const auto& needle = queryPlan.normalizedQuery;
    const bool prime = canCache && !limit && primeHistoryRows > 0 && !offset && !kindFilter &&
        sortMode == HistorySortMode::ListOrder && textPreviewLength == 512 && needle.size() == 4 &&
        UsePackedLiteral(queryPlan, packed);
    // A typing hint has priority over an earlier sparse result. Read exact hits
    // in place: copying the sparse set over its parent would lose the wider word.
    if (sparseCount_ && (!canCache || !(sparseCount_->token == token) || (prime && sparseCount_->query != needle)))
        sparseCount_.reset();
    auto* saved = sparseCount_ && !kindFilter ? &*sparseCount_ : nullptr;
    auto* current = countCache_ && countCache_->token == token && countCache_->kindFilter == kindFilter
        ? &*countCache_ : nullptr;
    CountCache* result = current && current->query == needle ? current : nullptr;
    if (!result && saved && saved->query == needle) result = saved;
    // A timeline temporarily clears even a pasted word with no typing hint.
    // Only reuse the unfiltered total here, never the search IDs for timeline rows.
    const bool keepSearch = needle.empty() && current && !kindFilter && current->query.size() <= 64 &&
        ((saved && saved->query.size() == 4 && IsAsciiWordExtension(saved->query, current->query)) ||
         (packed && sortMode != HistorySortMode::ListOrder && IsAsciiSearchWord(current->query) &&
          current->matchedIds.size() == static_cast<size_t>(current->totalCount)));
    HistoryQueryPage page;
    bool useCjkCandidates = false;
    std::vector<long long> collectedIds;
    if (keepSearch && current->unfilteredTotal) {
        if (timings_) timings_->countPath = HistoryPageTimings::CountPath::ExactCache;
        page.totalCount = *current->unfilteredTotal;
    } else if (result) {
        if (timings_) timings_->countPath = HistoryPageTimings::CountPath::ExactCache;
        page.totalCount = result->totalCount;
        useCjkCandidates = result->useCjkCandidates;
    } else {
        const bool retainPrefix = canCache && queryPlan.normalizedQuery.size() >= 3 && IsAsciiSearchWord(queryPlan.normalizedQuery);
        const int retainLimit = retainPrefix ? kPrefixCandidateLimit : kSparsePageIdLimit;
        const auto canScreenBody = [&] {
            if (!retainPrefix || kindFilter || queryPlan.normalizedQuery.size() > 64) return false;
            auto encoding = db_.Prepare(L"PRAGMA main.encoding");
            return encoding.Step() && encoding.ColumnText(0) == L"UTF-16le";
        };
        bool asciiBodyPrefilter = false;
        // Only a complete prefix can be narrowed. Prefer the more specific word
        // when both qualify, and recheck every predicate for a changed suffix.
        const CountCache* candidates = nullptr;
        if (current && current->matchedIds.size() == static_cast<size_t>(current->totalCount) &&
            IsAsciiWordExtension(current->query, needle)) candidates = current;
        if (saved && (!candidates || saved->query.size() > candidates->query.size()) &&
            IsAsciiWordExtension(saved->query, needle)) candidates = saved;
        if (candidates) {
            if (timings_) {
                timings_->countPath = HistoryPageTimings::CountPath::Narrow;
                timings_->candidateCount = candidates->totalCount;
            }
            if (!candidates->matchedIds.empty()) {
                // A medium prefix can still leave large non-FTS bodies to transcode for LIKE.
                asciiBodyPrefilter = candidates->totalCount > kSparsePageIdLimit && canScreenBody() &&
                                     !HasBroadFtsMatches(db_, queryPlan, L"history_fts");
                auto sql = AppendMatchedRowIds(L"SELECT id FROM history_items NOT INDEXED ", L"id", candidates->matchedIds);
                auto statement = db_.Prepare(AppendHistoryFilters(packed, std::move(sql), queryPlan, kindFilter, false, true, asciiBodyPrefilter));
                int bind = 1;
                BindHistoryFilters(packed, statement, bind, queryPlan, kindFilter, false, asciiBodyPrefilter);
                ReadSearchMatches(statement, page.totalCount, collectedIds, retainLimit);
            }
        } else {
            const bool broadFts = kindFilter != ItemKind::Image && HasBroadFtsMatches(db_, queryPlan, L"history_fts");
            useCjkCandidates = !broadFts && CanUseCjkFtsCandidates(queryPlan);
            const bool searching = !queryPlan.normalizedQuery.empty();
            // Keep the original broad-page plan; only enumerate a medium prefix if its FTS set fits.
            const bool collectIds = searching && (!broadFts || kindFilter.has_value() ||
                (retainPrefix && !HasBroadFtsMatches(db_, queryPlan, L"history_fts", retainLimit)));
            asciiBodyPrefilter = collectIds && canScreenBody();
            std::optional<BodyScreenMask> required;
            // Compute the mask once for a full scan. Keep it local to this
            // pinned snapshot and use the same shape for SQL and binding.
            if (packed && asciiBodyPrefilter) required = ReadBodyScreenMask(db_, needle);
            const auto* mask = required ? &*required : nullptr;
            std::wstring countSql;
            if (packed && asciiBodyPrefilter && !broadFts && !queryPlan.ftsQuery.empty()) {
                // Defer table reads until the body screen passes. UNION counts overlapping
                // path hits once. Keep the sequential scan for larger FTS sets.
                countSql = L"SELECT id FROM history_items INDEXED BY idx_history_items_kind_order WHERE " +
                    HistoryTextMatchSql(queryPlan, packed, asciiBodyPrefilter, mask) + L" UNION " + kPathMatchesSql;
            } else {
                countSql = collectIds ? L"SELECT id FROM history_items " : BaseHistoryCountSql();
                if (searching && !useCjkCandidates)
                    countSql += (broadFts && !asciiBodyPrefilter) || kindFilter ? L"INDEXED BY idx_history_items_kind_order " : L"NOT INDEXED ";
                countSql = AppendHistoryFilters(packed, std::move(countSql), queryPlan, kindFilter,
                                                useCjkCandidates, false, asciiBodyPrefilter, mask);
            }
            auto countStatement = db_.Prepare(countSql);
            int countBindIndex = 1;
            BindHistoryFilters(packed, countStatement, countBindIndex, queryPlan, kindFilter, useCjkCandidates, asciiBodyPrefilter, mask);
            if (collectIds) {
                ReadSearchMatches(countStatement, page.totalCount, collectedIds, retainLimit);
            } else if (countStatement.Step()) {
                page.totalCount = countStatement.ColumnInt(0);
            }
        }
        if (timings_) timings_->asciiBodyPrefilter = asciiBodyPrefilter;
        if (keepSearch) {
            countCache_->unfilteredTotal = page.totalCount;
        } else if (canCache) {
            // After a medium prefix settles, a pasted or queued suffix can skip
            // priming. Keep both sets without displacing a hint or adding a slot.
            const bool keepParent = !sparseCount_ && candidates && candidates->totalCount > kSparsePageIdLimit &&
                page.totalCount <= kSparsePageIdLimit && collectedIds.size() == static_cast<size_t>(page.totalCount) &&
                !kindFilter && offset == 0 && limit > 0 && textPreviewLength == 512 &&
                sortMode == HistorySortMode::ListOrder && UsePackedLiteral(queryPlan, packed);
            auto& slot = keepParent ? sparseCount_ : countCache_;
            slot = CountCache{token, needle, kindFilter, page.totalCount, useCjkCandidates, std::move(collectedIds)};
            result = &*slot;
        }
    }
    if (prime && !sparseCount_ && page.totalCount <= kSparsePageIdLimit &&
        result->matchedIds.size() == static_cast<size_t>(page.totalCount)) sparseCount_ = *result;
    if (handoff) handoff->CountReady();
    if (timings_) timings_->countReady = std::chrono::steady_clock::now();
    if (page.totalCount == 0 || offset >= page.totalCount || (limit == 0 && primeHistoryRows <= 0)) {
        return page;
    }

    const auto& matchedIds = result ? result->matchedIds : collectedIds;
    const bool sparsePage = !matchedIds.empty() && matchedIds.size() <= kSparsePageIdLimit;
    const bool plainWord = UsePackedLiteral(queryPlan, packed);
    // An adjacent prefetch, a clear, or a shorter prefix can precede a return
    // to the same page. Prefer its ordinary rows while that exact order exists.
    const CountCache* preferred = nullptr;
    if (packed && !kindFilter && textPreviewLength == 512 && sortMode == HistorySortMode::ListOrder &&
        limit > 0 && limit <= 50 && (offset == 0 || offset == limit) && (plainWord || keepSearch)) {
        for (const auto* slot : {&countCache_, &sparseCount_}) {
            if (!*slot) continue;
            const auto& count = **slot;
            if (!count.kindFilter && count.token == token && count.orderedRows &&
                count.matchedIds.size() <= kSparsePageIdLimit &&
                (keepSearch || count.query == needle || IsAsciiWordExtension(needle, count.query)) &&
                (!preferred || count.query.size() > preferred->query.size())) preferred = &count;
        }
    }
    const auto protect = [&](std::list<CachedProjection>::iterator row) {
        row->RefreshProtection();
        largeProjections_.splice(largeProjections_.end(), projections_, row);
        if (largeProjections_.size() > kProtectedLargeRows) {
            // Allow one outward and one return pass for a proven excerpt
            // spanning several BLOB reads. Each skip spends a turn.
            while (largeProjections_.front().remainingTurns) {
                --largeProjections_.front().remainingTurns;
                largeProjections_.splice(largeProjections_.end(), largeProjections_, largeProjections_.begin());
            }
            projections_.splice(projections_.end(), largeProjections_, largeProjections_.begin());
        }
    };
    const auto cachedRow = [&](long long id, bool largeBody) -> CachedProjection* {
        const auto matches = [id](const CachedProjection& row) { return row.item.id == id; };
        const auto large = std::find_if(largeProjections_.begin(), largeProjections_.end(), matches);
        if (large != largeProjections_.end()) {
            large->RefreshProtection();
            largeProjections_.splice(largeProjections_.end(), largeProjections_, large);
            return &*large;
        }
        const auto row = std::find_if(projections_.begin(), projections_.end(), matches);
        if (row == projections_.end()) return nullptr;
        if (largeBody || row->multiRead) protect(row);
        return &*row; // Splicing preserves the row, without copying its fields.
    };
    // Ordinary prefetch must not evict every expensive projection. Both lists share the original cap.
    const auto remember = [&](const HistoryItem& item, bool largeBody = false, const BodyProjection* frame = nullptr,
                              bool multiRead = false, bool inlineFrame = false) {
        if (!canCache || textPreviewLength <= 0 || item.textContent.size() < static_cast<size_t>(textPreviewLength) ||
            ProjectionUnits(item) > kMaxProjectionUnits || cachedRow(item.id, largeBody)) return false;
        if (projections_.size() + largeProjections_.size() == kProjectionRows) {
            if (preferred) {
                const auto first = preferred->matchedIds.begin();
                const auto last = first + std::min(50, preferred->orderedRows);
                // If the entire ordinary list qualifies, fall back to FIFO.
                for (size_t n = projections_.size(); n; --n) {
                    if (std::find(first, last, projections_.front().item.id) == last) break;
                    projections_.splice(projections_.end(), projections_, projections_.begin());
                }
            }
            projections_.pop_front();
        }
        projections_.push_back({item});
        auto& entry = projections_.back();
        const bool bodyOnly = item.imageRelPath.empty() && item.thumbRelPath.empty();
        if (frame && !frame->window.empty() && plainWord && (!inlineFrame || bodyOnly)) {
            entry.first = ExcerptHit::Locate(item.searchPreview, needle);
            entry.inlineHit = inlineFrame && entry.first.units;
            if (entry.first.units && frame->continuation && bodyOnly) {
                const auto longer = needle + frame->continuation;
                auto preview = db_.Prepare(L"SELECT " + SearchPreviewSql({L"?2"}, longer));
                preview.Bind(1, longer);
                preview.Bind(2, frame->continuationWindow);
                if (preview.Step()) entry.RememberExtension(longer, preview.ColumnText(0));
            }
        }
        if (!entry.first.units) entry.item.searchPreview.clear();
        entry.multiRead = entry.first.units && multiRead;
        if (largeBody || (entry.first.units && !inlineFrame)) protect(std::prev(projections_.end()));
        return entry.first.units != 0;
    };
    const bool includeSearchPreview = !queryPlan.normalizedQuery.empty();
    const auto order = sortMode == HistorySortMode::ListOrder
        ? std::wstring(L"is_pinned DESC, order_rank DESC, updated_at DESC, id DESC")
        : TimelineTimeSql(sortMode) + L" DESC, id DESC";
    if (limit == 0) {
        // Only after the complete candidate set is cached, spend idle typing time on
        // one expensive excerpt. Never project a page or return a row to the UI.
        if (!prime || !sparsePage || !sparseCount_ || db_.IsCancellationRequested()) return page;
        // The saved hint survives a clear. Remember only its shortlist choice,
        // not whether the corresponding projection is still resident.
        auto& hint = *sparseCount_;
        const int rows = std::min(primeHistoryRows, 50);
        if (hint.primeRows != rows) {
            const auto head = AppendMatchedRowIds(L"SELECT id FROM history_items ", L"+id", hint.matchedIds) +
                L"ORDER BY " + order + L" LIMIT ?1";
            // Rank by BLOB length without fetching payloads. Cap both the shortlist and the input.
            auto candidate = db_.Prepare(L"SELECT h.id FROM (" + head + L") h JOIN history_bodies b ON b.doc=h.id "
                L"WHERE length(b.frame)<=?2 ORDER BY length(b.frame) DESC,h.id LIMIT 1");
            candidate.Bind(1, rows);
            candidate.Bind(2, kMaxPrimeFrameBytes);
            const auto& ids = hint.matchedIds;
            const auto found = candidate.Step() ? std::find(ids.begin(), ids.end(), candidate.ColumnInt64(0)) : ids.end();
            hint.primeIndex = static_cast<size_t>(found - ids.begin());
            hint.primeRows = rows;
        } else if (timings_) {
            timings_->reusedPrimeSelection = true;
        }
        if (hint.primeIndex >= hint.matchedIds.size()) return page;
        const auto id = hint.matchedIds[hint.primeIndex];
        if (cachedRow(id, false) || db_.IsCancellationRequested()) return page;
        auto frame = db_.OpenHistoryFrame(id);
        if (!frame || frame->Size() > kMaxPrimeFrameBytes || db_.IsCancellationRequested()) return page;
        const auto first = frame->Next();
        const bool multiRead = first.size() < static_cast<size_t>(frame->Size());
        const auto projection = TryPrimeBodyFrame(first, textPreviewLength, needle,
            [&] { return db_.IsCancellationRequested(); }, handoff, [&] { return frame->Next(); });
        if (!projection) return page;
        auto row = PrepareProjectedRow(db_, needle);
        row.Bind(1, needle);
        row.Bind(2, projection->prefix);
        row.Bind(3, id);
        row.Bind(4, projection->window);
        if (row.Step() && !db_.IsCancellationRequested()) {
            const bool savedFrame = remember(ReadHistoryItem(row), false, &*projection, multiRead);
            if (timings_) timings_->primedFrame = savedFrame;
        }
        return page;
    }
    // Keep medium ID sets out of the SQL text; project only the rows that survive LIMIT.
    const bool filteredPage = matchedIds.size() > kSparsePageIdLimit && sortMode == HistorySortMode::ListOrder &&
                              limit <= kSparsePageIdLimit;
    const bool boundedPage = packed && !kindFilter && textPreviewLength > 0 &&
        offset >= 0 && limit > 0 && limit <= kSparsePageIdLimit;
    const bool windowed = boundedPage && sortMode == HistorySortMode::ListOrder;
    const bool timeline = boundedPage && !windowed && !includeSearchPreview;
    const bool mediumSet = windowed && filteredPage && plainWord && result &&
        matchedIds.size() == static_cast<size_t>(page.totalCount);
    const bool pageIds = windowed && offset > 0 &&
        (!includeSearchPreview || (plainWord && page.totalCount > kPrefixCandidateLimit));
    // Broad result pages can also share the checked side-frame decode between
    // their list prefix and match window, without retaining a broad ID set.
    const bool broadProjection = pageIds && plainWord && textPreviewLength <= 4096;
    // Use the pinned count to walk from the nearer end, including short tails.
    int pageLimit = limit, pageOffset = offset;
    bool reverse = false;
    if (mediumSet || pageIds || timeline) {
        pageLimit = std::min(limit, page.totalCount - offset);
        const int fromEnd = page.totalCount - offset - pageLimit;
        const int known = mediumSet ? std::min(offset, result->orderedRows) : 0;
        reverse = fromEnd < offset - known || (fromEnd == 0 && offset > 0);
        if (reverse) pageOffset = fromEnd;
    }
    const auto* idOrder = reverse ? L"is_pinned ASC, order_rank ASC, updated_at ASC, id ASC" : order.c_str();
    if ((sparsePage || filteredPage || broadProjection) && textPreviewLength > 0 && limit > 0) {
        auto* orderCache = (sparsePage || mediumSet) && plainWord && textPreviewLength == 512 && sortMode == HistorySortMode::ListOrder &&
            result && offset >= 0 && offset <= result->orderedRows ? result : nullptr;
        const int end = orderCache ? offset + std::min(limit, page.totalCount - offset) : 0;
        const bool reuseOrder = orderCache && end <= orderCache->orderedRows;
        const bool scanMatches = mediumSet && !reuseOrder;
        const bool orderKeysAvailable = !reuseOrder && sortMode == HistorySortMode::ListOrder &&
                                        (broadProjection || matchedIds.size() > static_cast<size_t>(limit));
        std::optional<Database::Statement> ordered;
        auto remaining = matchedIds.cbegin();
        if (scanMatches) {
            // Keep the earlier list prefix in display order. Only the remaining
            // IDs participate in membership checks, including any overlap.
            auto& ids = result->matchedIds;
            result->orderedRows = std::min(result->orderedRows, offset);
            const auto first = ids.begin() + result->orderedRows;
            if (!std::is_sorted(first, ids.end())) std::sort(first, ids.end());
            remaining = first;
            const std::wstring select = L"SELECT id,is_pinned,order_rank,updated_at FROM history_items ";
            if (!reverse && result->orderedRows > 0) {
                pageOffset -= result->orderedRows;
                // Bind the previous match's sort key directly so SQLite can seek
                // the index. Never truncate legacy REAL or text keys to integers.
                auto key = db_.Prepare(select + L"WHERE id=? AND typeof(is_pinned)='integer' "
                    L"AND typeof(order_rank)='integer' AND typeof(updated_at)='integer'");
                key.Bind(1, ids[result->orderedRows - 1]);
                if (key.Step()) {
                    ordered.emplace(db_.Prepare(select + L"WHERE (is_pinned,order_rank,updated_at,id) < (?1,?2,?3,?4) "
                        L"ORDER BY " + idOrder));
                    ordered->Bind(1, key.ColumnInt64(1));
                    ordered->Bind(2, key.ColumnInt64(2));
                    ordered->Bind(3, key.ColumnInt64(3));
                    ordered->Bind(4, key.ColumnInt64(0));
                }
            }
            if (!ordered) ordered.emplace(db_.Prepare(select + L"ORDER BY " + idOrder));
        } else if (!reuseOrder) {
            const std::wstring selectIds = orderKeysAvailable ? L"SELECT id,is_pinned,order_rank,updated_at FROM history_items "
                                                              : L"SELECT id FROM history_items ";
            const bool filter = filteredPage || broadProjection;
            const auto idSql = filter ? AppendHistoryFilters(packed, selectIds, queryPlan, kindFilter, useCjkCandidates)
                                      : AppendMatchedRowIds(selectIds, orderKeysAvailable ? L"+id" : L"id", matchedIds);
            ordered.emplace(db_.Prepare(idSql + L"ORDER BY " + idOrder + L" LIMIT ? OFFSET ?"));
            int bind = 1;
            if (filter) BindHistoryFilters(packed, *ordered, bind, queryPlan, kindFilter, useCjkCandidates);
            ordered->Bind(bind++, pageLimit);
            ordered->Bind(bind, pageOffset);
        }
        auto encoding = db_.Prepare(L"PRAGMA main.encoding");
        const auto storeEncoding = encoding.Step() ? encoding.ColumnText(0) : std::wstring{};
        const auto body = L"CASE WHEN ?2 IS NOT NULL AND typeof(text_content)='text' THEN ?2 ELSE text_content END";
        // A fully proved page needs neither fallback. Compile each statement
        // only for the first row that actually uses it in this snapshot.
        std::optional<Database::Statement> full, excerpt;
        // Inline and side frames can both supply the prefix and match window.
        // The packer moves text above 256 KiB to the side table. Keep unusual
        // storage classes and oversized inline BLOBs on the ordinary SQL path.
        std::optional<Database::Statement> packedFrame, projected;
        if (packed && includeSearchPreview && textPreviewLength <= 4096) {
            packedFrame.emplace(db_.Prepare(L"SELECT text_z FROM history_items WHERE id=?1 "
                L"AND typeof(text_z)='blob' AND length(text_z)<=262144"));
        }
        bool checkedTimeIndex = false;
        std::optional<Database::Statement> timeProof, indexedFull;
        const auto verifiedCapture = [&](long long id, long long rank, long long updated) -> std::optional<long long> {
            const bool useRank = UnambiguousCaptureKey(rank), useUpdated = UnambiguousCaptureKey(updated);
            if (!useRank && !useUpdated) return {};
            if (!checkedTimeIndex) {
                checkedTimeIndex = true;
                auto index = db_.Prepare(L"SELECT 1 FROM main.sqlite_master WHERE type='index' AND "
                    L"tbl_name='history_items' AND name='idx_history_first_captured'");
                if (index.Step()) {
                    const auto key = TimelineTimeSql(HistorySortMode::FirstCaptured);
                    timeProof.emplace(db_.Prepare(L"SELECT " + key + L" FROM history_items INDEXED BY idx_history_first_captured "
                        L"WHERE " + key + L" IN (?1,?2) AND id=?3 AND typeof(created_at)='integer'"));
                }
            }
            if (!timeProof) return {};
            if (useRank) timeProof->Bind(1, rank); else timeProof->Bind(1, nullptr);
            if (useUpdated && updated != rank) timeProof->Bind(2, updated); else timeProof->Bind(2, nullptr);
            timeProof->Bind(3, id);
            std::optional<long long> value;
            if (timeProof->Step()) value = timeProof->ColumnInt64(0);
            timeProof->Reset();
            return value;
        };
        using Clock = std::chrono::steady_clock;
        Clock::time_point segment{};
        if (timings_) {
            segment = Clock::now();
            timings_->sparse.measured = true;
            timings_->sparse.filteredOrder = filteredPage || broadProjection;
            timings_->sparse.matchedIdScan = scanMatches;
            timings_->sparse.reusedOrder = reuseOrder;
            timings_->sparse.setup = segment - timings_->countReady;
        }
        int position = offset;
        while ((!scanMatches || page.size() < static_cast<size_t>(pageLimit)) &&
               (ordered ? ordered->Step() : position < end)) {
            if (db_.IsCancellationRequested()) throw std::runtime_error("History page read cancelled");
            const auto id = ordered ? ordered->ColumnInt64(0) : matchedIds[position++];
            if (scanMatches) {
                if (!std::binary_search(remaining, matchedIds.cend(), id)) continue;
                if (pageOffset > 0) {
                    --pageOffset;
                    continue;
                }
            }
            if (timings_) {
                const auto now = Clock::now();
                timings_->sparse.orderedIds += now - segment;
                segment = now;
            }
            auto* cached = cachedRow(id, false);
            const bool knownFrame = cached && plainWord && cached->first.units;
            const bool knownSide = knownFrame && !cached->inlineHit;
            const bool primary = knownFrame && cached->first.Matches(cached->item.searchPreview, needle);
            const bool reuse = primary || (knownFrame && cached->extended.Matches(cached->extendedPreview, needle));
            // When the first hit moves, read the known side frame through the cancellable
            // full-row projection rather than materializing its BLOB in the excerpt SQL.
            const bool fromCache = cached && (!knownSide || reuse);
            const auto prefixStart = timings_ ? Clock::now() : Clock::time_point{};
            // A matching excerpt already proves the same packed row in this
            // snapshot. It needs neither a raw BLOB handle nor a new prefix.
            bool largeBody = false;
            const auto prefix = reuse ? std::wstring{} :
                db_.TryHistoryProjectionPrefix(id, textPreviewLength, needle, storeEncoding, &largeBody);
            if (largeBody) {
                orderCache = nullptr; // Keep the cursor's metadata proof for large raw rows.
                if (cached) cachedRow(id, true);
            }
            HistoryPageTimings::SparseRowTimings* rowTiming = nullptr;
            if (timings_) {
                const auto now = Clock::now();
                auto& sparse = timings_->sparse;
                rowTiming = fromCache ? (largeBody ? &sparse.cachedLarge : &sparse.cachedOther)
                                     : (largeBody ? &sparse.fullLarge : &sparse.fullOther);
                ++rowTiming->rows;
                if (!prefix.empty()) ++rowTiming->acceptedPrefixes;
                rowTiming->prefix += now - prefixStart;
                rowTiming->cacheReset += prefixStart - segment;
                segment = now;
            }
            if (reuse) {
                page.items.push_back(cached->item);
                if (!primary) page.items.back().searchPreview = cached->extendedPreview;
                if (timings_) {
                    if (cached->inlineHit) ++timings_->sparse.reusedInlineExcerpts;
                    else ++timings_->sparse.reusedFrameExcerpts;
                    const auto now = Clock::now();
                    rowTiming->materialize += now - segment;
                    segment = now;
                }
                continue;
            }
            std::optional<long long> capture;
            if (orderKeysAvailable && largeBody && !fromCache) {
                capture = verifiedCapture(id, ordered->ColumnInt64(2), ordered->ColumnInt64(3));
                if (capture && !indexedFull)
                    indexedFull.emplace(db_.Prepare(HistorySelectSql(packed, textPreviewLength, queryPlan.normalizedQuery, body, true) + L"WHERE id=?3"));
            }
            std::optional<BodyProjection> shared;
            bool multiRead = false;
            bool inlineFrame = false;
            if (packedFrame && !fromCache && !largeBody) {
                const auto readStart = timings_ ? Clock::now() : Clock::time_point{};
                packedFrame->Bind(1, id);
                bool sideMarker = false;
                if (packedFrame->Step()) {
                    const auto data = packedFrame->ColumnBlob(0);
                    sideMarker = data.empty();
                    if (!sideMarker) {
                        inlineFrame = true;
                        shared = ProjectBodyFrame(data, textPreviewLength, needle,
                                                  [&] { return db_.IsCancellationRequested(); });
                        if (timings_) ++timings_->sparse.sharedInlineRows;
                    }
                }
                // A marker with no frame must still fail in the SQL projection.
                auto frame = sideMarker ? db_.OpenHistoryFrame(id) : std::nullopt;
                if (frame) {
                    const auto first = frame->Next();
                    auto reads = timings_ ? Clock::now() - readStart : Clock::duration{};
                    BodyFrameRefill refill;
                    multiRead = first.size() < static_cast<size_t>(frame->Size());
                    if (multiRead) {
                        refill = [&] {
                            const auto begin = timings_ ? Clock::now() : Clock::time_point{};
                            const auto next = frame->Next();
                            if (timings_) reads += Clock::now() - begin;
                            return next;
                        };
                    }
                    shared = ProjectBodyFrame(first, textPreviewLength, needle,
                                              [&] { return db_.IsCancellationRequested(); }, refill,
                                              filteredPage && !cached && plainWord, [&] { frame->Rewind(); });
                    if (timings_) {
                        timings_->sparse.sideFrameRead += reads;
                        timings_->sparse.sideFrameProjection += Clock::now() - readStart - reads;
                        ++timings_->sparse.sharedFrameRows;
                        if (shared->boundedScratch) ++timings_->sparse.boundedFrameRows;
                    }
                }
                packedFrame->Reset();
                if (shared && !projected) projected.emplace(PrepareProjectedRow(db_, needle));
            }
            if (fromCache && !excerpt)
                excerpt.emplace(db_.Prepare(L"SELECT " + HistorySearchPreviewSql(packed, needle, body) +
                                             L" FROM history_items WHERE id=?3"));
            if (!fromCache && !capture && !shared && !full)
                full.emplace(db_.Prepare(HistorySelectSql(packed, textPreviewLength, needle, body) + L"WHERE id=?3"));
            auto& row = fromCache ? *excerpt : capture ? *indexedFull : shared ? *projected : *full;
            if (capture) {
                row.Bind(4, ordered->ColumnInt(1));
                row.Bind(5, ordered->ColumnInt64(2));
                row.Bind(6, *capture);
                row.Bind(7, ordered->ColumnInt64(3));
                if (timings_) ++timings_->sparse.verifiedCreatedRows;
            }
            row.Bind(1, queryPlan.normalizedQuery);
            if (shared) {
                row.Bind(2, shared->prefix);
                row.Bind(4, shared->window);
            } else if (!prefix.empty()) row.Bind(2, prefix);
            else row.Bind(2, nullptr);
            row.Bind(3, id);
            if (!row.Step()) throw std::runtime_error("History row missing in pinned snapshot");
            if (timings_) {
                const auto now = Clock::now();
                rowTiming->boundStep += now - segment;
                segment = now;
            }
            if (!fromCache) {
                page.items.push_back(ReadHistoryItem(row));
            } else {
                page.items.push_back(cached->item);
                page.items.back().searchPreview = row.ColumnText(0);
            }
            // An inline proof exists only on pathless rows. Its fallback has
            // validated the frame, so a rendered hit can use the same alternate
            // slot. Side frames still need a positive body window before reuse.
            if (knownFrame && (cached->inlineHit || (shared && !shared->window.empty())))
                cached->RememberExtension(needle, page.items.back().searchPreview);
            if (timings_) {
                const auto now = Clock::now();
                rowTiming->materialize += now - segment;
                segment = now;
            }
            // Keep the protected slots for large raw rows and side-frame excerpts.
            if (!cached) remember(page.items.back(), largeBody, shared ? &*shared : nullptr, multiRead, inlineFrame);
            row.Reset();
            if (timings_) {
                const auto now = Clock::now();
                rowTiming->cacheReset += now - segment;
                segment = now;
            }
        }
        if (reverse && !reuseOrder) std::reverse(page.items.begin(), page.items.end());
        if (orderCache && !reuseOrder) orderCache->RememberListOrder(offset, page.items);
        if (orderCache && !offset && !kindFilter && orderCache->orderedRows >= static_cast<int>(page.size())) {
            if (!orderCache->listIdentity) orderCache->listIdentity = std::make_shared<const HistoryListIdentity>();
            page.listIdentity = orderCache->listIdentity;
        }
        if (timings_) {
            timings_->sparse.orderedIds += Clock::now() - segment;
            timings_->sparse.pageRows = page.items.size();
        }
        return page;
    }
    auto dataSql = HistorySelectSql(packed, textPreviewLength, queryPlan.normalizedQuery);
    if (pageIds) {
        // The order index leaves ID ties to SQLite's sorter. Page the IDs first
        // so OFFSET discards neither computed prefixes nor match windows.
        const auto ids = AppendHistoryFilters(packed, L"SELECT id FROM history_items ", queryPlan, kindFilter, useCjkCandidates);
        dataSql += L"WHERE id IN (" + ids + L"ORDER BY " + idOrder + L" LIMIT ? OFFSET ?) ORDER BY " + order;
    } else {
        dataSql = sparsePage ? AppendMatchedRowIds(std::move(dataSql), L"id", matchedIds)
                             : AppendHistoryFilters(packed, std::move(dataSql), queryPlan, kindFilter, useCjkCandidates);
        // The time indexes already include the ID tie-break. Read a tail page
        // backwards directly, then restore display order after projection.
        if (timeline && reverse) dataSql += L"ORDER BY " + TimelineTimeSql(sortMode) + L" ASC, id ASC";
        else dataSql += L"ORDER BY " + order;
        dataSql += L" LIMIT ? OFFSET ?";
    }
    auto dataStatement = db_.Prepare(dataSql);
    int dataBindIndex = 1;
    if (includeSearchPreview) dataStatement.Bind(dataBindIndex++, queryPlan.normalizedQuery);
    if (!sparsePage) BindHistoryFilters(packed, dataStatement, dataBindIndex, queryPlan, kindFilter, useCjkCandidates);
    dataStatement.Bind(dataBindIndex++, pageLimit);
    dataStatement.Bind(dataBindIndex, pageOffset);

    while (dataStatement.Step()) {
        page.items.push_back(ReadHistoryItem(dataStatement));
        remember(page.items.back());
    }
    if (timeline && reverse) std::reverse(page.items.begin(), page.items.end());

    return page;
}

std::optional<int> HistoryRepository::FindIndex(
    const long long id, const std::wstring& query, const std::optional<ItemKind> kindFilter,
    const HistorySortMode sortMode) const {
    const auto plan = SearchNormalizer::BuildQueryPlan(query);
    const auto snapshot = PinPageSnapshot(db_);
    const bool packed = HasPackedBodies(db_);
    if (sortMode == HistorySortMode::ListOrder && !kindFilter && UsePackedLiteral(plan, packed) && db_.IsAutocommit()) {
        // A context round trip can leave the exact search set intact. Never
        // infer an index from the unordered portion, or across a data change.
        const auto token = db_.ChangeToken();
        for (const auto* slot : {&countCache_, &sparseCount_}) {
            if (!*slot) continue;
            const auto& count = **slot;
            const auto& ids = count.matchedIds;
            if (count.kindFilter || count.query != plan.normalizedQuery || !(count.token == token) ||
                ids.size() != static_cast<size_t>(count.totalCount)) continue;
            const auto found = std::find(ids.begin(), ids.end(), id);
            if (found == ids.end()) return std::nullopt;
            const auto index = static_cast<int>(found - ids.begin());
            if (index < count.orderedRows) return index;
            if (ids.size() > kSparsePageIdLimit) {
                // Count only the as-yet unordered candidates ahead of the target.
                int position = count.orderedRows;
                for (size_t first = count.orderedRows; first < ids.size(); first += kSparsePageIdLimit) {
                    const auto end = std::min(ids.size(), first + kSparsePageIdLimit);
                    const std::vector<long long> part(ids.begin() + first, ids.begin() + end);
                    auto ahead = db_.Prepare(AppendMatchedRowIds(BaseHistoryCountSql(), L"id", part) +
                        L"AND (is_pinned,order_rank,updated_at,id) > "
                        L"(SELECT is_pinned,order_rank,updated_at,id FROM history_items WHERE id=?1)");
                    ahead.Bind(1, id);
                    if (!ahead.Step()) return std::nullopt;
                    position += ahead.ColumnInt(0);
                }
                return position;
            }
            auto ordered = db_.Prepare(AppendMatchedRowIds(L"SELECT id FROM history_items ", L"id", ids) +
                L"ORDER BY is_pinned DESC, order_rank DESC, updated_at DESC, id DESC");
            int position = 0;
            while (ordered.Step()) {
                if (ordered.ColumnInt64(0) == id) return position;
                ++position;
            }
            return std::nullopt;
        }
    }
    const bool candidates = CanUseCjkFtsCandidates(plan) &&
        (kindFilter == ItemKind::Image || !HasBroadFtsMatches(db_, plan, L"history_fts"));
    const auto conjunction = kindFilter || !plan.normalizedQuery.empty() ? L"AND " : L"WHERE ";
    if (sortMode != HistorySortMode::ListOrder) {
        const auto time = TimelineTimeSql(sortMode);
        auto target = db_.Prepare(AppendHistoryFilters(
            packed, L"SELECT " + time + L" FROM history_items ", plan, kindFilter, candidates) + conjunction + L"id = ?");
        int bind = 1;
        BindHistoryFilters(packed, target, bind, plan, kindFilter, candidates);
        target.Bind(bind, id);
        if (!target.Step()) return std::nullopt;
        if (!kindFilter && plan.normalizedQuery.empty()) {
            // Give the timeline expression index two disjoint ranges instead
            // of scanning the whole index for a (normalized time, ID) tuple.
            auto rank = db_.Prepare(L"SELECT (SELECT count(*) FROM history_items WHERE " + time +
                L" > ?1) + (SELECT count(*) FROM history_items WHERE " + time + L" = ?1 AND id > ?2)");
            rank.Bind(1, target.ColumnInt64(0));
            rank.Bind(2, id);
            if (!rank.Step()) return std::nullopt;
            return rank.ColumnInt(0);
        }
        auto count = db_.Prepare(AppendHistoryFilters(packed, BaseHistoryCountSql(), plan, kindFilter, candidates) +
            conjunction + L"(" + time + L", id) > (?, ?)");
        bind = 1;
        BindHistoryFilters(packed, count, bind, plan, kindFilter, candidates);
        count.Bind(bind++, target.ColumnInt64(0));
        count.Bind(bind, id);
        if (!count.Step()) return std::nullopt;
        return count.ColumnInt(0);
    }
    auto target = db_.Prepare(AppendHistoryFilters(
        packed, L"SELECT is_pinned, order_rank, updated_at FROM history_items ", plan, kindFilter, candidates) +
        conjunction + L"id = ?");
    int bind = 1;
    BindHistoryFilters(packed, target, bind, plan, kindFilter, candidates);
    target.Bind(bind, id);
    if (!target.Step()) return std::nullopt;
    auto count = db_.Prepare(AppendHistoryFilters(packed, BaseHistoryCountSql(), plan, kindFilter, candidates) +
        conjunction + L"(is_pinned, order_rank, updated_at, id) > (?, ?, ?, ?)");
    bind = 1;
    BindHistoryFilters(packed, count, bind, plan, kindFilter, candidates);
    count.Bind(bind++, target.ColumnInt(0));
    count.Bind(bind++, target.ColumnInt64(1));
    count.Bind(bind++, target.ColumnInt64(2));
    count.Bind(bind, id);
    if (!count.Step()) return std::nullopt;
    return count.ColumnInt(0);
}

std::optional<HistoryItem> HistoryRepository::SetPinned(const long long id, const bool pinned, const long long now) {
    auto statement = db_.Prepare(
        L"UPDATE history_items "
        L"SET is_pinned = ?, order_rank = ?, updated_at = ? "
        L"WHERE id = ?");
    statement.Bind(1, pinned);
    statement.Bind(2, now);
    statement.Bind(3, now);
    statement.Bind(4, id);
    statement.Execute();

    return GetById(id);
}

std::optional<HistoryItem> HistoryRepository::TogglePinned(const long long id, const long long now) {
    // ReadHistoryItem uses ColumnInt (a 32-bit SQLite conversion), including for non-boolean values.
    auto statement = db_.Prepare(
        L"UPDATE history_items SET is_pinned = CASE WHEN (CAST(is_pinned AS INTEGER) & 4294967295) = 0 "
        L"THEN 1 ELSE 0 END, order_rank = ?, updated_at = ? WHERE id = ?");
    statement.Bind(1, now);
    statement.Bind(2, now);
    statement.Bind(3, id);
    if (statement.ExecuteChanges() == 0) return std::nullopt;
    return GetById(id);
}

void HistoryRepository::TrimToLimit(const unsigned int limit) {
    if (limit == 0U) {
        return;
    }

    // At a steady limit, visit the few oldest rows, not an OFFSET of every retained row.
    auto statement = db_.Prepare(
        L"DELETE FROM history_items "
        L"WHERE id IN ("
        L"    SELECT id FROM history_items "
        L"    ORDER BY is_pinned ASC, order_rank ASC, updated_at ASC, id ASC "
        L"    LIMIT max(0, (SELECT COUNT(*) FROM history_items) - ?)"
        L")");
    statement.Bind(1, static_cast<long long>(limit));
    statement.Execute();
}

bool HistoryRepository::DeleteById(const long long id) {
    auto statement = db_.Prepare(L"DELETE FROM history_items WHERE id = ?");
    statement.Bind(1, id);
    return statement.ExecuteChanges() > 0;
}

void HistoryRepository::MoveToTop(const long long id, const long long timestamp) {
    auto statement = db_.Prepare(
        L"UPDATE history_items "
        L"SET paste_count = paste_count + 1, order_rank = ?, updated_at = ? "
        L"WHERE id = ?");
    statement.Bind(1, timestamp);
    statement.Bind(2, timestamp);
    statement.Bind(3, id);
    statement.Execute();
}

void HistoryRepository::IncrementPasteCount(const long long id, const long long timestamp) {
    auto statement = db_.Prepare(
        L"UPDATE history_items "
        L"SET paste_count = paste_count + 1, updated_at = ? "
        L"WHERE id = ?");
    statement.Bind(1, timestamp);
    statement.Bind(2, id);
    statement.Execute();
}

std::optional<HistoryItem> HistoryRepository::GetById(const long long id) const {
    const auto snapshot = PinPageSnapshot(db_);
    const bool packed = HasPackedBodies(db_);
    auto statement = db_.Prepare(HistoryRowSql(StoredBodySql(packed, BodyStore::History),
        L"''", false, false, packed) + L"WHERE id = ?");
    statement.Bind(1, id);
    if (!statement.Step()) {
        return std::nullopt;
    }
    // The optional raw flag follows searchPreview, preserving all column indices.
    if (packed && !statement.ColumnInt(16))
        return ReadHistoryItem(statement, DecodeStoredBody(db_, statement.ColumnBlob(2)));
    return ReadHistoryItem(statement);
}

}  // namespace winclipboardx
