#include "storage/DataMaintenance.h"
#include "storage/HistoryBodySql.h"
#include <stdexcept>

namespace winclipboardx {
namespace {
int Count(Database& database, const wchar_t* sql) {
    auto statement = database.Prepare(sql);
    return statement.Step() ? statement.ColumnInt(0) : 0;
}
}

TextDeduplicationResult DataMaintenanceService::MergeExactTextHistory() const {
    if (!db_.IsAutocommit()) throw std::logic_error("Text deduplication requires its own transaction");
    if (db_.IsCancellationRequested()) throw std::runtime_error("Text deduplication canceled");
    TextDeduplicationResult result;
    db_.Execute("BEGIN IMMEDIATE");
    try {
        // The fingerprint only partitions candidates. BINARY original content
        // is part of the key so neither collisions nor normalization merge data.
        const auto body = LogicalBodySql(HasPackedBodies(db_), BodyStore::History);
        db_.Prepare(L"CREATE TEMP TABLE dedup_text_map AS "
            L"SELECT id AS old_id, first_value(id) OVER ("
            L"PARTITION BY dedup_key, " + body + L" COLLATE BINARY "
            L"ORDER BY is_pinned DESC, order_rank DESC, updated_at DESC, id DESC) AS kept_id "
            L"FROM history_items WHERE item_kind='text'").Execute();
        db_.Execute("CREATE INDEX temp.dedup_map_keep ON dedup_text_map(kept_id)");
        db_.Execute("CREATE UNIQUE INDEX temp.dedup_map_old ON dedup_text_map(old_id)");
        result.removedRows = Count(db_, L"SELECT count(*) FROM dedup_text_map WHERE old_id<>kept_id");
        result.mergedGroups = Count(db_, L"SELECT count(DISTINCT kept_id) FROM dedup_text_map WHERE old_id<>kept_id");
        if (result.removedRows != 0) {
            db_.Execute(
                "CREATE TABLE IF NOT EXISTS history_duplicate_origins ("
                "archive_id INTEGER PRIMARY KEY, original_history_id INTEGER NOT NULL, retained_history_id INTEGER NOT NULL, "
                "legacy_content_type TEXT, source_app TEXT, is_pinned INTEGER, paste_count INTEGER, "
                "order_rank INTEGER, created_at INTEGER, updated_at INTEGER, imported_legacy_id INTEGER, imported_legacy_uuid TEXT)");
            db_.Execute("CREATE INDEX IF NOT EXISTS idx_duplicate_origins_retained ON history_duplicate_origins(retained_history_id)");
            db_.Execute(
                "CREATE TRIGGER IF NOT EXISTS history_duplicate_origins_ad AFTER DELETE ON history_items BEGIN "
                "DELETE FROM history_duplicate_origins WHERE retained_history_id=old.id; END");
            // An earlier retained record may itself be merged in a later run.
            db_.Execute(
                "UPDATE history_duplicate_origins SET retained_history_id=("
                "SELECT kept_id FROM dedup_text_map WHERE old_id=retained_history_id) "
                "WHERE retained_history_id IN (SELECT old_id FROM dedup_text_map WHERE old_id<>kept_id)");
            db_.Execute(
                "INSERT INTO history_duplicate_origins (original_history_id,retained_history_id,legacy_content_type,source_app,"
                "is_pinned,paste_count,order_rank,created_at,updated_at,imported_legacy_id,imported_legacy_uuid) "
                "SELECT h.id,m.kept_id,h.legacy_content_type,h.source_app,h.is_pinned,h.paste_count,"
                "h.order_rank,h.created_at,h.updated_at,h.imported_legacy_id,h.imported_legacy_uuid "
                "FROM dedup_text_map m JOIN history_items h ON h.id=m.old_id WHERE m.old_id<>m.kept_id");
            db_.Execute(
                "CREATE TEMP TABLE dedup_text_totals AS SELECT m.kept_id, max(h.is_pinned) AS pinned, "
                "min(2147483647,sum(max(0,h.paste_count))) AS uses, min(h.created_at) AS created, "
                "max(h.updated_at) AS updated, max(h.order_rank) AS ranked "
                "FROM dedup_text_map m JOIN history_items h ON h.id=m.old_id "
                "GROUP BY m.kept_id HAVING count(*)>1");
            db_.Execute("CREATE UNIQUE INDEX temp.dedup_totals_id ON dedup_text_totals(kept_id)");
            db_.Execute(
                "UPDATE history_items SET "
                "is_pinned=(SELECT pinned FROM dedup_text_totals WHERE kept_id=id), "
                "paste_count=(SELECT uses FROM dedup_text_totals WHERE kept_id=id), "
                "created_at=(SELECT created FROM dedup_text_totals WHERE kept_id=id), "
                "updated_at=(SELECT updated FROM dedup_text_totals WHERE kept_id=id), "
                "order_rank=(SELECT ranked FROM dedup_text_totals WHERE kept_id=id) "
                "WHERE id IN (SELECT kept_id FROM dedup_text_totals)");
            result.relinkedFavorites = Count(db_,
                L"SELECT count(*) FROM favorites WHERE source_history_id IN (SELECT old_id FROM dedup_text_map WHERE old_id<>kept_id)");
            db_.Execute(
                "UPDATE favorites SET source_history_id=(SELECT kept_id FROM dedup_text_map WHERE old_id=source_history_id) "
                "WHERE source_history_id IN (SELECT old_id FROM dedup_text_map WHERE old_id<>kept_id)");
            db_.Execute("DELETE FROM history_items WHERE id IN (SELECT old_id FROM dedup_text_map WHERE old_id<>kept_id)");
            db_.Execute("DROP TABLE dedup_text_totals");
        }
        db_.Execute("DROP TABLE dedup_text_map");
        if (db_.IsCancellationRequested()) throw std::runtime_error("Text deduplication canceled");
        db_.Execute("COMMIT");
    } catch (...) {
        if (!db_.IsAutocommit()) {
            try { db_.Execute("ROLLBACK"); } catch (...) {}
        }
        throw;
    }
    return result;
}

}  // namespace winclipboardx
