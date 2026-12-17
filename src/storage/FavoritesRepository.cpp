#include "storage/FavoritesRepository.h"

#include "core/SearchNormalizer.h"
#include "storage/BodyCodec.h"
#include "storage/SearchCandidates.h"
#include "storage/SearchPreview.h"
#include "storage/Schema.h"

#include <chrono>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <objbase.h>

namespace winclipboardx {
namespace {

FavoriteItem ReadFavoriteItem(Database::Statement& row) {
    FavoriteItem item;
    item.id = row.ColumnText(0);
    const auto sourceHistoryId = row.ColumnInt64(1);
    if (sourceHistoryId != 0) {
        item.sourceHistoryId = sourceHistoryId;
    }
    item.title = row.ColumnText(2);
    item.note = row.ColumnText(3);
    item.kind = ItemKindFromStorage(row.ColumnText(4));
    item.textContent = row.ColumnText(5);
    item.imageRelPath = row.ColumnText(6);
    item.thumbRelPath = row.ColumnText(7);
    item.groupName = row.ColumnText(8);
    item.orderRank = row.ColumnInt64(9);
    item.pasteCount = row.ColumnInt(10);
    item.createdAt = row.ColumnInt64(11);
    item.updatedAt = row.ColumnInt64(12);
    item.searchPreview = row.ColumnText(13);
    item.pinned = row.ColumnInt(14) != 0;
    return item;
}

std::wstring FavoriteIdForHistoryItem(const long long historyId) {
    return L"history-" + std::to_wstring(historyId);
}

Database::Statement SelectFavoriteBySource(Database& db, const std::wstring& select, const long long historyId) {
    auto statement = db.Prepare(select +
        L"WHERE source_history_id = ? ORDER BY (id = ?) DESC, updated_at DESC, id LIMIT 1");
    statement.Bind(1, historyId);
    statement.Bind(2, FavoriteIdForHistoryItem(historyId));
    return statement;
}

bool FavoriteIdExists(Database& db, const std::wstring& id) {
    auto statement = db.Prepare(L"SELECT 1 FROM favorites WHERE id = ?");
    statement.Bind(1, id);
    return statement.Step();
}

long long CurrentUnixTimestampMillis() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

bool HasFavoritePins(Database& db) {
    return db.Prepare(L"SELECT 1 FROM main.sqlite_master WHERE type='table' AND name='favorite_pins'").Step();
}

// Keep overflow-page BOM interpretation and extreme SQLite record sizes on
// the original path. A history favorite can also have a body-sized title.
bool CanPackFields(std::wstring_view body, std::wstring_view id, std::wstring_view title,
                   std::wstring_view note, std::wstring_view group, std::wstring_view terms) {
    if (body.size() <= 131072 || body.size() > 32u * 1024 * 1024) return false;
    size_t remaining = 128u * 1024 * 1024; // UTF-16 units across all new fields.
    for (const auto field : {body, id, title, note, group, terms}) {
        if (field.size() > remaining || (!field.empty() && (field.front() == 0xfeff || field.front() == 0xfffe)))
            return false;
        remaining -= field.size();
    }
    return true;
}

// Try the same lossless projection and compression as the trigger. No writes
// precede a fallback. Once writing starts, errors must unwind the whole save.
template<class Save>
bool TryPackedFavorite(Database& db, const std::wstring& body, const std::wstring* editId, Save save) {
    const bool own = db.IsAutocommit();
    db.Execute(own ? "BEGIN IMMEDIATE" : "SAVEPOINT winclipboardx_pack_favorite");
    try {
        bool saved = false;
        if (CanWritePackedFavorite(db)) {
            auto pack = db.Prepare(editId
                ? L"SELECT COALESCE(wc_pack_legacy(?1),X''), text_content IS NOT NULL "
                  L"FROM main.favorites WHERE id=?2 AND item_kind='text'"
                : L"SELECT COALESCE(wc_pack_legacy(?1),X''), 0");
            pack.Bind(1, body);
            if (editId) pack.Bind(2, *editId);
            if (pack.Step() && !pack.ColumnBlob(0).empty()) {
                save(pack, pack.ColumnInt(1) != 0);
                saved = true;
            }
        }
        db.Execute(own ? "COMMIT" : "RELEASE winclipboardx_pack_favorite");
        return saved;
    } catch (...) {
        if (!db.IsAutocommit()) {
            try {
                if (own) db.Execute("ROLLBACK");
                else db.Execute("ROLLBACK TO winclipboardx_pack_favorite; RELEASE winclipboardx_pack_favorite");
            } catch (...) {}
        }
        throw;
    }
}

void InsertTextFavorite(Database& db, const std::wstring& id, std::optional<long long> source,
                        const std::wstring& title, const std::wstring& note, const std::wstring& text,
                        const std::wstring& groupName, long long timestamp) {
    const auto terms = SearchNormalizer::BuildCombinedIndexTerms(title, note, text);
    const auto insertRow = [&](bool packed) {
        auto insert = db.Prepare(
            L"INSERT INTO favorites (id, source_history_id, title, note, item_kind, text_content, "
            L"image_rel_path, thumb_rel_path, group_name, search_terms, order_rank, paste_count, created_at, updated_at) "
            L"VALUES (?1, ?2, ?3, ?4, 'text', ?5, NULL, NULL, ?6, ?7, ?8, 0, ?8, ?8)");
        insert.Bind(1, id);
        if (source) insert.Bind(2, *source);
        else insert.Bind(2, nullptr);
        if (packed) insert.Bind(3, std::wstring{});
        else insert.Bind(3, title);
        insert.Bind(4, note);
        if (packed) insert.Bind(5, nullptr);
        else insert.Bind(5, text);
        insert.Bind(6, groupName);
        insert.Bind(7, terms);
        insert.Bind(8, timestamp);
        if (packed) {
            if (insert.ExecuteChanges() != 1) throw std::runtime_error("Favorite was not inserted");
        } else insert.Execute();
    };

    const auto save = [&](Database::Statement& pack, bool) {
        // The INSERT trigger clears any supplied text_z. Insert the final FTS
        // terms once, then write the frame and the potentially full-size title
        // together. Neither UPDATE OF text_content nor the FTS update fires.
        auto finish = db.Prepare(L"UPDATE main.favorites SET title=?1, text_z=?2 "
                                 L"WHERE fts_id=?3 AND id=?4 AND text_content IS NULL AND text_z IS NULL");
        finish.BindBlob(2, pack.ColumnBlob(0));
        pack.Reset(); // Release the bound body before binding the full title.
        finish.Bind(1, title);
        finish.Bind(4, id);
        insertRow(true);
        finish.Bind(3, db.LastInsertRowId());
        if (finish.ExecuteChanges() != 1) throw std::runtime_error("Favorite frame was not stored");
    };
    if (!CanPackFields(text, id, title, note, groupName, terms) || !TryPackedFavorite(db, text, nullptr, save))
        insertRow(false);
}

std::wstring BaseFavoriteSelectSql(bool packed, bool hasPins, const int textPreviewLength, std::wstring_view previewQuery = {}) {
    const auto project = [textPreviewLength](const wchar_t* column) {
        const auto value = std::wstring(L"COALESCE(") + column + L", '')";
        return textPreviewLength > 0
            ? L"substr(" + value + L", 1, " + std::to_wstring(textPreviewLength) + L")"
            : value;
    };
    return
        L"SELECT id, COALESCE(source_history_id, 0), " + project(L"title") + L", " + project(L"note") +
        L", item_kind, " + ProjectBodySql(packed, BodyStore::Favorite, textPreviewLength) + L", "
        L"COALESCE(image_rel_path, ''), COALESCE(thumb_rel_path, ''), "
        L"COALESCE(group_name, ''), order_rank, paste_count, created_at, updated_at, " +
        SearchPreviewSql({L"text_content", L"note", L"title", L"image_rel_path", L"thumb_rel_path"}, previewQuery,
                         packed ? BodyFrameSql(BodyStore::Favorite) : nullptr) +
        (hasPins ? L", EXISTS(SELECT 1 FROM favorite_pins WHERE favorite_id=favorites.id)" : L", 0") +
        L" AS pinned FROM favorites ";
}

std::wstring BaseFavoriteCountSql() {
    return L"SELECT COUNT(*) FROM favorites ";
}

std::wstring OrderByClauseFor(const FavoriteSortMode sortMode, bool hasPins) {
    std::wstring order = hasPins ? L"ORDER BY pinned DESC, " : L"ORDER BY ";
    if (sortMode == FavoriteSortMode::RecentlyUsed) order += L"paste_count DESC, ";
    return order + L"updated_at DESC, order_rank DESC ";
}

std::wstring AppendFavoriteFilters(
    bool packed,
    std::wstring sql,
    const SearchQueryPlan& queryPlan,
    const std::wstring& groupFilter,
    const bool useCjkCandidates,
    bool hasWhereClause = false) {
    if (!groupFilter.empty()) {
        sql += hasWhereClause ? L"AND COALESCE(group_name, '') = ? " : L"WHERE COALESCE(group_name, '') = ? ";
        hasWhereClause = true;
    }

    if (useCjkCandidates) {
        sql += hasWhereClause ? L"AND rowid IN (" : L"WHERE rowid IN (";
        sql += L"SELECT rowid FROM favorites_fts WHERE favorites_fts MATCH ? UNION ALL "
            L"SELECT rowid FROM favorites "
            L"WHERE (image_rel_path IS NOT NULL OR thumb_rel_path IS NOT NULL) "
            L"AND (image_rel_path LIKE ? OR thumb_rel_path LIKE ?)) ";
    } else if (!queryPlan.normalizedQuery.empty()) {
        sql += hasWhereClause ? L"AND (" : L"WHERE (";
        if (!queryPlan.ftsQuery.empty())
            sql += L"rowid IN (SELECT rowid FROM favorites_fts WHERE favorites_fts MATCH ?) OR ";
        sql += L"COALESCE(title, '') LIKE ? OR COALESCE(note, '') LIKE ? OR " +
            BodyMatchSql(queryPlan, packed, BodyStore::Favorite) + L" OR ";
        sql += SearchPathPredicate(queryPlan);
        sql += L") ";
    }

    return sql;
}

void BindFavoriteFilters(
    bool packed,
    Database::Statement& statement,
    int& bindIndex,
    const SearchQueryPlan& queryPlan,
    const std::wstring& groupFilter,
    const bool useCjkCandidates) {
    if (!groupFilter.empty()) {
        statement.Bind(bindIndex++, groupFilter);
    }

    if (queryPlan.normalizedQuery.empty()) {
        return;
    }

    if (useCjkCandidates) {
        statement.Bind(bindIndex++, queryPlan.ftsQuery);
        statement.Bind(bindIndex++, queryPlan.likePattern);
        statement.Bind(bindIndex++, queryPlan.likePattern);
        return;
    }

    if (!queryPlan.ftsQuery.empty()) statement.Bind(bindIndex++, queryPlan.ftsQuery);
    statement.Bind(bindIndex++, queryPlan.likePattern);
    statement.Bind(bindIndex++, queryPlan.likePattern);
    BindBodyMatch(statement, bindIndex, queryPlan, packed);
    statement.Bind(bindIndex++, queryPlan.likePattern);
    statement.Bind(bindIndex++, queryPlan.likePattern);
}

std::vector<std::wstring> LoadFavoriteGroupNames(Database& db) {
    auto statement = db.Prepare(
        L"SELECT DISTINCT COALESCE(group_name, '') "
        L"FROM favorites "
        L"WHERE COALESCE(group_name, '') <> '' "
        L"ORDER BY group_name COLLATE NOCASE ASC");

    std::vector<std::wstring> groups;
    while (statement.Step()) {
        groups.push_back(statement.ColumnText(0));
    }
    return groups;
}

}  // namespace

FavoritesRepository::FavoritesRepository(Database& db)
    : db_(db) {}

void FavoritesRepository::InsertText(
    const std::wstring& id,
    const std::wstring& title,
    const std::wstring& note,
    const std::wstring& text,
    const std::wstring& groupName,
    const long long timestamp) {
    InsertTextFavorite(db_, id, std::nullopt, title, note, text, groupName, timestamp);
}

bool FavoritesRepository::SetPinned(const std::wstring& id, const bool pinned) {
    // Older stores need no migration or writes to browse their existing favorites.
    if (pinned) {
        db_.Execute("CREATE TABLE IF NOT EXISTS favorite_pins (favorite_id TEXT PRIMARY KEY "
                    "REFERENCES favorites(id) ON DELETE CASCADE) WITHOUT ROWID");
    } else if (!HasFavoritePins(db_)) {
        return false;
    }
    auto statement = db_.Prepare(pinned
        ? L"INSERT OR IGNORE INTO favorite_pins SELECT id FROM favorites WHERE id=?"
        : L"DELETE FROM favorite_pins WHERE favorite_id=?");
    statement.Bind(1, id);
    return statement.ExecuteChanges() != 0;
}

bool FavoritesRepository::DeleteById(const std::wstring& id) {
    auto remove = db_.Prepare(L"DELETE FROM favorites WHERE id = ?");
    remove.Bind(1, id);
    return remove.ExecuteChanges() > 0;
}

bool FavoritesRepository::UpdateTitleAndNote(
    const std::wstring& id,
    const std::wstring& title,
    const std::wstring& note,
    const std::optional<std::wstring>& textContent,
    const std::optional<std::wstring>& groupName) {
    std::wstring storedText;
    // Keep the body used for search_terms in the same snapshot as the metadata update.
    std::optional<Database::Statement> snapshot;
    if (!textContent) {
        snapshot.emplace(PinPageSnapshot(db_));
        auto select = db_.Prepare(L"SELECT " + ProjectBodySql(HasPackedBodies(db_), BodyStore::Favorite, 0) +
            L" FROM favorites WHERE id = ?");
        select.Bind(1, id);
        if (!select.Step()) return false;
        storedText = select.ColumnText(0);
    }
    const auto& nextTextContent = textContent ? *textContent : storedText;
    const auto searchTerms = SearchNormalizer::BuildCombinedIndexTerms(title, note, nextTextContent);
    const auto now = CurrentUnixTimestampMillis();

    const auto save = [&](Database::Statement& pack, bool raw) {
        // On a raw row this is the same internal clear recognized by the
        // standard trigger. On an already packed row assigning NULL again
        // would instead be treated as a logical deletion of the body.
        auto update = db_.Prepare(std::wstring(L"UPDATE main.favorites SET ") +
            (raw ? L"text_content=NULL, " : L"") +
            L"title=?1, note=?2, text_z=?3, group_name=COALESCE(?4,group_name), "
            L"search_terms=?5, updated_at=?6 WHERE id=?7 AND item_kind='text'");
        update.BindBlob(3, pack.ColumnBlob(0));
        pack.Reset();
        update.Bind(1, title);
        update.Bind(2, note);
        if (groupName) update.Bind(4, *groupName);
        else update.Bind(4, nullptr);
        update.Bind(5, searchTerms);
        update.Bind(6, now);
        update.Bind(7, id);
        if (update.ExecuteChanges() != 1) throw std::runtime_error("Favorite was not updated");
    };
    if (textContent && CanPackFields(*textContent, id, title, note,
                                    groupName ? std::wstring_view(*groupName) : std::wstring_view{}, searchTerms) &&
        TryPackedFavorite(db_, *textContent, &id, save)) return true;

    // Do not repack a favorite (or replace a raw NULL) for a title/note-only edit.
    const std::wstring setBody = textContent ? L"text_content = ?, " : L"";
    auto update = db_.Prepare(L"UPDATE favorites SET title = ?, note = ?, " + setBody +
        L"group_name = COALESCE(?, group_name), search_terms = ?, updated_at = ? WHERE id = ?");
    int bind = 1;
    update.Bind(bind++, title);
    update.Bind(bind++, note);
    if (textContent) update.Bind(bind++, *textContent);
    if (groupName) update.Bind(bind++, *groupName);
    else update.Bind(bind++, nullptr);
    update.Bind(bind++, searchTerms);
    update.Bind(bind++, now);
    update.Bind(bind, id);
    return update.ExecuteChanges() > 0;
}

void FavoritesRepository::ToggleFromHistory(
    HistoryRepository& history,
    const long long historyId,
    const long long now) {
    db_.Execute("SAVEPOINT winclipboardx_toggle_favorite");
    try {
        const auto toggle = [&] {
            const auto item = history.GetById(historyId);
            if (!item.has_value()) {
                return;
            }

            if (auto existing = SelectFavoriteBySource(db_, L"SELECT id FROM favorites ", historyId); existing.Step()) {
                DeleteById(existing.ColumnText(0));
                return;
            }

            auto favoriteId = FavoriteIdForHistoryItem(historyId);
            if (FavoriteIdExists(db_, favoriteId)) {
                GUID guid{};
                wchar_t formatted[39]{};
                if (FAILED(::CoCreateGuid(&guid)) || ::StringFromGUID2(guid, formatted, 39) == 0) {
                    throw std::runtime_error("Unable to create a unique favorite ID");
                }
                favoriteId = L"favorite-" + std::wstring(formatted);
            }

            const std::wstring empty;
            if (item->kind == ItemKind::Text) {
                InsertTextFavorite(db_, favoriteId, historyId, item->textContent, empty, item->textContent, empty, now);
                return;
            }

            auto insert = db_.Prepare(
                L"INSERT INTO favorites ("
                L"id, source_history_id, title, note, item_kind, text_content, image_rel_path, thumb_rel_path, "
                L"group_name, search_terms, order_rank, paste_count, created_at, updated_at"
                L") VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0, ?, ?)");
            insert.Bind(1, favoriteId);
            insert.Bind(2, historyId);
            insert.Bind(3, empty);
            insert.Bind(4, empty);
            insert.Bind(5, std::wstring(ToStorageValue(item->kind)));
            insert.Bind(6, nullptr);
            if (item->imageRelPath.empty()) {
                insert.Bind(7, nullptr);
            } else {
                insert.Bind(7, item->imageRelPath);
            }
            if (item->thumbRelPath.empty()) {
                insert.Bind(8, nullptr);
            } else {
                insert.Bind(8, item->thumbRelPath);
            }
            insert.Bind(9, empty);
            insert.Bind(10, empty);
            insert.Bind(11, now);
            insert.Bind(12, now);
            insert.Bind(13, now);
            insert.Execute();
        };
        toggle();
        db_.Execute("RELEASE winclipboardx_toggle_favorite");
    } catch (...) {
        if (!db_.IsAutocommit()) {
            try {
                db_.Execute("ROLLBACK TO winclipboardx_toggle_favorite");
                db_.Execute("RELEASE winclipboardx_toggle_favorite");
            } catch (...) {}
        }
        throw;
    }
}

FavoritesQueryPage FavoritesRepository::SearchPage(
    const int offset,
    const int limit,
    const std::wstring& query,
    const std::wstring& groupFilter,
    const FavoriteSortMode sortMode,
    const int textPreviewLength) const {
    const auto queryPlan = SearchNormalizer::BuildQueryPlan(query);
    const auto snapshot = PinPageSnapshot(db_);
    const bool packed = HasPackedBodies(db_);
    const bool canCache = db_.IsAutocommit();
    const auto token = canCache ? db_.ChangeToken() : DatabaseChangeToken{};
    if (!canCache) {
        countCache_.reset();
        groupCache_.reset();
    }
    FavoritesQueryPage page;
    if (groupCache_.has_value() && groupCache_->token == token) {
        page.groupNames = groupCache_->names;
    } else {
        page.groupNames = LoadFavoriteGroupNames(db_);
        if (canCache) {
            groupCache_ = GroupCache{token, page.groupNames};
        }
    }
    bool useCjkCandidates = false;
    std::vector<long long> matchedIds;
    if (countCache_.has_value() && countCache_->token == token &&
        countCache_->query == queryPlan.normalizedQuery && countCache_->groupFilter == groupFilter) {
        page.totalCount = countCache_->totalCount;
        useCjkCandidates = countCache_->useCjkCandidates;
        matchedIds = countCache_->matchedIds;
    } else {
        if (canCache && countCache_ && countCache_->token == token &&
            countCache_->groupFilter == groupFilter &&
            countCache_->matchedIds.size() == static_cast<size_t>(countCache_->totalCount) &&
            IsAsciiWordExtension(countCache_->query, queryPlan.normalizedQuery)) {
            if (!countCache_->matchedIds.empty()) {
                auto sql = AppendMatchedRowIds(L"SELECT rowid FROM favorites NOT INDEXED ", L"rowid", countCache_->matchedIds);
                auto statement = db_.Prepare(AppendFavoriteFilters(packed, std::move(sql), queryPlan, groupFilter, false, true));
                int bind = 1;
                BindFavoriteFilters(packed, statement, bind, queryPlan, groupFilter, false);
                ReadSearchMatches(statement, page.totalCount, matchedIds);
            }
        } else {
            const bool broadFts = HasBroadFtsMatches(db_, queryPlan, L"favorites_fts");
            useCjkCandidates = !broadFts && CanUseCjkFtsCandidates(queryPlan);
            const bool searching = !queryPlan.normalizedQuery.empty();
            const bool grouped = !groupFilter.empty();
            const bool collectIds = searching && (!broadFts || grouped);
            std::wstring countSql = collectIds ? L"SELECT rowid FROM favorites " : BaseFavoriteCountSql();
            if (searching && !useCjkCandidates) {
                if (grouped) countSql += L"INDEXED BY idx_favorites_group_order ";
                else countSql += broadFts ? L"INDEXED BY idx_favorites_order " : L"NOT INDEXED ";
            }
            auto countStatement = db_.Prepare(AppendFavoriteFilters(
                packed, countSql, queryPlan, groupFilter, useCjkCandidates));
            int countBindIndex = 1;
            BindFavoriteFilters(packed, countStatement, countBindIndex, queryPlan, groupFilter, useCjkCandidates);
            if (collectIds) {
                ReadSearchMatches(countStatement, page.totalCount, matchedIds);
            } else if (countStatement.Step()) {
                page.totalCount = countStatement.ColumnInt(0);
            }
        }
        if (canCache) {
            countCache_ = CountCache{token, queryPlan.normalizedQuery, groupFilter, page.totalCount, useCjkCandidates, matchedIds};
        }
    }
    if (page.totalCount == 0 || offset >= page.totalCount || limit == 0) {
        return page;
    }

    const bool includeSearchPreview = !queryPlan.normalizedQuery.empty();
    const bool hasPins = HasFavoritePins(db_);
    auto select = BaseFavoriteSelectSql(packed, hasPins, textPreviewLength, queryPlan.normalizedQuery);
    select = matchedIds.empty()
        ? AppendFavoriteFilters(packed, std::move(select), queryPlan, groupFilter, useCjkCandidates)
        : AppendMatchedRowIds(std::move(select), L"rowid", matchedIds);
    auto dataStatement = db_.Prepare(select + OrderByClauseFor(sortMode, hasPins) + L"LIMIT ? OFFSET ?");
    int dataBindIndex = 1;
    if (includeSearchPreview) dataStatement.Bind(dataBindIndex++, queryPlan.normalizedQuery);
    if (matchedIds.empty()) BindFavoriteFilters(packed, dataStatement, dataBindIndex, queryPlan, groupFilter, useCjkCandidates);
    dataStatement.Bind(dataBindIndex++, limit);
    dataStatement.Bind(dataBindIndex, offset);

    while (dataStatement.Step()) {
        page.items.push_back(ReadFavoriteItem(dataStatement));
    }

    return page;
}

void FavoritesRepository::IncrementPasteCount(const std::wstring& id, const long long now) {
    auto statement = db_.Prepare(
        L"UPDATE favorites "
        L"SET paste_count = paste_count + 1, updated_at = ? "
        L"WHERE id = ?");
    statement.Bind(1, now);
    statement.Bind(2, id);
    statement.Execute();
}

std::optional<FavoriteItem> FavoritesRepository::GetById(const std::wstring& id) const {
    const auto snapshot = PinPageSnapshot(db_);
    auto statement = db_.Prepare(BaseFavoriteSelectSql(HasPackedBodies(db_), HasFavoritePins(db_), 0) + L"WHERE id = ?");
    statement.Bind(1, id);
    if (!statement.Step()) {
        return std::nullopt;
    }
    return ReadFavoriteItem(statement);
}

std::optional<FavoriteItem> FavoritesRepository::GetForPaste(const std::wstring& id) const {
    // ToggleFromHistory initializes the title with the entire text. Avoid
    // loading that second copy even when the body has since been edited.
    const auto snapshot = PinPageSnapshot(db_);
    const bool packed = HasPackedBodies(db_);
    auto row = db_.Prepare(
        L"SELECT id, item_kind, " + StoredBodySql(packed, BodyStore::Favorite) +
        L", COALESCE(image_rel_path, ''), COALESCE(thumb_rel_path, '')" +
        (packed ? L", text_z IS NULL" : L"") + L" FROM favorites WHERE id = ?");
    row.Bind(1, id);
    if (!row.Step()) return std::nullopt;

    FavoriteItem item;
    item.id = row.ColumnText(0);
    item.kind = ItemKindFromStorage(row.ColumnText(1));
    item.textContent = packed && !row.ColumnInt(5)
        ? DecodeStoredBody(db_, row.ColumnBlob(2)) : row.ColumnText(2);
    item.imageRelPath = row.ColumnText(3);
    item.thumbRelPath = row.ColumnText(4);
    return item;
}

std::optional<FavoriteItem> FavoritesRepository::GetBySourceHistoryId(const long long historyId) const {
    const auto snapshot = PinPageSnapshot(db_);
    auto statement = SelectFavoriteBySource(db_, BaseFavoriteSelectSql(HasPackedBodies(db_), HasFavoritePins(db_), 0), historyId);
    if (!statement.Step()) return std::nullopt;
    return ReadFavoriteItem(statement);
}

}  // namespace winclipboardx
