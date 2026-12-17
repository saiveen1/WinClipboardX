#include "storage/Schema.h"

#include "core/SearchNormalizer.h"
#include "core/ContentFingerprint.h"
#include "storage/BodyScreen.h"
#include "storage/Database.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <stdexcept>
#include <optional>
#include <vector>
#include <windows.h>

namespace winclipboardx {
namespace {

int ReadSchemaVersion(Database& db) {
    auto statement = db.Prepare(L"PRAGMA user_version");
    return statement.Step() ? statement.ColumnInt(0) : 0;
}

bool TableExists(Database& db, const wchar_t* tableName) {
    auto statement = db.Prepare(
        L"SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND name = ?");
    statement.Bind(1, std::wstring(tableName));
    return statement.Step() && statement.ColumnInt(0) == 1;
}

bool ColumnExists(Database& db, const wchar_t* tableName, const wchar_t* columnName) {
    const auto sql = std::wstring(L"PRAGMA table_info(") + tableName + L")";
    auto statement = db.Prepare(sql);
    while (statement.Step()) {
        if (statement.ColumnText(1) == columnName) {
            return true;
        }
    }

    return false;
}

std::wstring TableDefinitionSql(Database& db, const wchar_t* tableName) {
    auto statement = db.Prepare(
        L"SELECT COALESCE(sql, '') FROM sqlite_master WHERE type = 'table' AND name = ?");
    statement.Bind(1, std::wstring(tableName));
    if (!statement.Step()) {
        return L"";
    }

    return statement.ColumnText(0);
}

bool AddColumnIfMissing(Database& db, const wchar_t* tableName, const wchar_t* columnName, const char* sql) {
    if (!TableExists(db, tableName) || ColumnExists(db, tableName, columnName)) {
        return false;
    }

    db.Execute(sql);
    return true;
}

void EnsureHistoryTable(Database& db, bool& rebuiltSearchTerms) {
    db.Execute(
        "CREATE TABLE IF NOT EXISTS history_items ("
        "id INTEGER PRIMARY KEY,"
        "item_kind TEXT NOT NULL,"
        "text_content TEXT,"
        "image_rel_path TEXT,"
        "thumb_rel_path TEXT,"
        "legacy_content_type TEXT,"
        "source_app TEXT,"
        "dedup_key TEXT NOT NULL,"
        "search_terms TEXT NOT NULL DEFAULT '',"
        "is_pinned INTEGER NOT NULL DEFAULT 0,"
        "paste_count INTEGER NOT NULL DEFAULT 0,"
        "order_rank INTEGER NOT NULL,"
        "created_at INTEGER NOT NULL,"
        "updated_at INTEGER NOT NULL,"
        "imported_legacy_id INTEGER,"
        "imported_legacy_uuid TEXT"
        ")");

    AddColumnIfMissing(
        db,
        L"history_items",
        L"legacy_content_type",
        "ALTER TABLE history_items ADD COLUMN legacy_content_type TEXT");
    AddColumnIfMissing(
        db,
        L"history_items",
        L"source_app",
        "ALTER TABLE history_items ADD COLUMN source_app TEXT");
    rebuiltSearchTerms = AddColumnIfMissing(
                             db,
                             L"history_items",
                             L"search_terms",
                             "ALTER TABLE history_items ADD COLUMN search_terms TEXT NOT NULL DEFAULT ''") ||
        rebuiltSearchTerms;
    AddColumnIfMissing(
        db,
        L"history_items",
        L"imported_legacy_id",
        "ALTER TABLE history_items ADD COLUMN imported_legacy_id INTEGER");
    AddColumnIfMissing(
        db,
        L"history_items",
        L"imported_legacy_uuid",
        "ALTER TABLE history_items ADD COLUMN imported_legacy_uuid TEXT");
}

void EnsureFavoritesTable(Database& db, bool& rebuiltSearchTerms) {
    db.Execute(
        "CREATE TABLE IF NOT EXISTS favorites ("
        "id TEXT PRIMARY KEY,"
        "source_history_id INTEGER,"
        "title TEXT NOT NULL,"
        "note TEXT NOT NULL DEFAULT '',"
        "item_kind TEXT NOT NULL,"
        "text_content TEXT,"
        "image_rel_path TEXT,"
        "thumb_rel_path TEXT,"
        "group_name TEXT NOT NULL DEFAULT '全部',"
        "search_terms TEXT NOT NULL DEFAULT '',"
        "order_rank INTEGER NOT NULL,"
        "paste_count INTEGER NOT NULL DEFAULT 0,"
        "created_at INTEGER NOT NULL,"
        "updated_at INTEGER NOT NULL"
        ")");

    AddColumnIfMissing(
        db,
        L"favorites",
        L"source_history_id",
        "ALTER TABLE favorites ADD COLUMN source_history_id INTEGER");
    rebuiltSearchTerms = AddColumnIfMissing(
                             db,
                             L"favorites",
                             L"search_terms",
                             "ALTER TABLE favorites ADD COLUMN search_terms TEXT NOT NULL DEFAULT ''") ||
        rebuiltSearchTerms;
}

void EnsureIndexes(Database& db) {
    db.Execute("DROP INDEX IF EXISTS idx_history_items_order");
    db.Execute(
        "CREATE INDEX IF NOT EXISTS idx_history_items_order "
        "ON history_items(is_pinned DESC, order_rank DESC, updated_at DESC)");
    db.Execute(
        "CREATE INDEX IF NOT EXISTS idx_history_items_kind_order "
        "ON history_items(item_kind, is_pinned DESC, order_rank DESC, updated_at DESC)");
    db.Execute("DROP INDEX IF EXISTS idx_favorites_order");
    db.Execute(
        "CREATE INDEX IF NOT EXISTS idx_favorites_order "
        "ON favorites(updated_at DESC, order_rank DESC)");
    db.Execute(
        "CREATE INDEX IF NOT EXISTS idx_favorites_usage "
        "ON favorites(paste_count DESC, updated_at DESC, order_rank DESC)");
    db.Execute(
        "CREATE INDEX IF NOT EXISTS idx_favorites_group_order "
        "ON favorites(COALESCE(group_name, ''), updated_at DESC, order_rank DESC)");
    db.Execute(
        "CREATE INDEX IF NOT EXISTS idx_favorites_group_usage "
        "ON favorites(COALESCE(group_name, ''), paste_count DESC, updated_at DESC, order_rank DESC)");
}

void BackfillHistorySearchTerms(Database& db, bool& rebuiltSearchTerms) {
    std::optional<long long> lastId;
    auto update = db.Prepare(
        L"UPDATE history_items "
        L"SET search_terms = ? "
        L"WHERE id = ?");
    for (;;) {
        std::vector<std::pair<long long, std::wstring>> updates;
        int scanned = 0;
        {
            auto select = db.Prepare(
                std::wstring(L"SELECT id, COALESCE(text_content, '') FROM history_items "
                    L"WHERE item_kind = 'text' AND COALESCE(search_terms, '') = '' ") +
                (lastId.has_value() ? L"AND id > ? " : L"") + L"ORDER BY id LIMIT 256");
            if (lastId.has_value()) {
                select.Bind(1, *lastId);
            }
            while (select.Step()) {
                lastId = select.ColumnInt64(0);
                ++scanned;
                auto terms = SearchNormalizer::BuildIndexTerms(select.ColumnText(1));
                if (!terms.empty()) {
                    updates.emplace_back(*lastId, std::move(terms));
                }
            }
        }
        for (const auto& [id, searchTerms] : updates) {
            update.Bind(1, searchTerms);
            update.Bind(2, id);
            update.Execute();
            update.Reset();
            rebuiltSearchTerms = true;
        }
        if (scanned < 256) {
            break;
        }
    }
}

void BackfillFavoriteSearchTerms(Database& db, bool& rebuiltSearchTerms) {
    std::optional<long long> lastRowId;
    auto update = db.Prepare(L"UPDATE favorites SET search_terms = ? WHERE rowid = ?");
    for (;;) {
        std::vector<std::pair<long long, std::wstring>> updates;
        int scanned = 0;
        {
            auto select = db.Prepare(
                std::wstring(L"SELECT rowid, COALESCE(title, ''), COALESCE(note, ''), "
                    L"COALESCE(text_content, '') FROM favorites WHERE COALESCE(search_terms, '') = '' ") +
                (lastRowId.has_value() ? L"AND rowid > ? " : L"") + L"ORDER BY rowid LIMIT 256");
            if (lastRowId.has_value()) {
                select.Bind(1, *lastRowId);
            }
            while (select.Step()) {
                lastRowId = select.ColumnInt64(0);
                ++scanned;
                auto terms = SearchNormalizer::BuildCombinedIndexTerms(
                    select.ColumnText(1), select.ColumnText(2), select.ColumnText(3));
                if (!terms.empty()) {
                    updates.emplace_back(*lastRowId, std::move(terms));
                }
            }
        }
        for (const auto& [id, searchTerms] : updates) {
            update.Bind(1, searchTerms);
            update.Bind(2, id);
            update.Execute();
            update.Reset();
            rebuiltSearchTerms = true;
        }
        if (scanned < 256) {
            break;
        }
    }
}

void ReplaceTextDedupKeysWithFingerprints(Database& db) {
    std::optional<long long> lastId;
    auto update = db.Prepare(L"UPDATE history_items SET dedup_key = ? WHERE id = ?");
    for (;;) {
        std::vector<std::pair<long long, std::wstring>> updates;
        {
            auto select = db.Prepare(
                std::wstring(L"SELECT id, COALESCE(text_content, '') FROM history_items WHERE item_kind = 'text' ") +
                (lastId.has_value() ? L"AND id > ? " : L"") + L"ORDER BY id LIMIT 256");
            if (lastId.has_value()) select.Bind(1, *lastId);
            while (select.Step()) {
                lastId = select.ColumnInt64(0);
                updates.emplace_back(*lastId, ContentFingerprint::ForText(select.ColumnText(1)));
            }
        }
        for (const auto& [id, fingerprint] : updates) {
            update.Bind(1, fingerprint);
            update.Bind(2, id);
            update.Execute();
            update.Reset();
        }
        if (updates.size() < 256) break;
    }
}

bool FtsTableNeedsReset(Database& db, const wchar_t* tableName) {
    const auto sql = TableDefinitionSql(db, tableName);
    return sql.empty() || sql.find(L"search_terms") == std::wstring::npos;
}

void DropHistoryFts(Database& db) {
    db.Execute("DROP TRIGGER IF EXISTS history_items_ai");
    db.Execute("DROP TRIGGER IF EXISTS history_items_ad");
    db.Execute("DROP TRIGGER IF EXISTS history_items_au");
    db.Execute("DROP TABLE IF EXISTS history_fts");
}

void DropFavoritesFts(Database& db) {
    db.Execute("DROP TRIGGER IF EXISTS favorites_ai");
    db.Execute("DROP TRIGGER IF EXISTS favorites_ad");
    db.Execute("DROP TRIGGER IF EXISTS favorites_au");
    db.Execute("DROP TABLE IF EXISTS favorites_fts");
}

void EnsureFts(Database& db, const bool rebuildHistory, const bool rebuildFavorites) {
    db.Execute(
        "CREATE VIRTUAL TABLE IF NOT EXISTS history_fts "
        "USING fts5(search_terms, content='history_items', content_rowid='id')");
    db.Execute(
        "CREATE VIRTUAL TABLE IF NOT EXISTS favorites_fts "
        "USING fts5(search_terms, content='favorites', content_rowid='rowid')");

    db.Execute(
        "CREATE TRIGGER IF NOT EXISTS history_items_ai AFTER INSERT ON history_items BEGIN "
        "INSERT INTO history_fts(rowid, search_terms) "
        "VALUES (new.id, COALESCE(new.search_terms, '')); "
        "END");
    db.Execute(
        "CREATE TRIGGER IF NOT EXISTS history_items_ad AFTER DELETE ON history_items BEGIN "
        "INSERT INTO history_fts(history_fts, rowid, search_terms) "
        "VALUES('delete', old.id, COALESCE(old.search_terms, '')); "
        "END");
    db.Execute(
        "CREATE TRIGGER IF NOT EXISTS history_items_au "
        "AFTER UPDATE OF search_terms, id, rowid, _rowid_, oid ON history_items "
        "WHEN old.id IS NOT new.id OR old.search_terms IS NOT new.search_terms BEGIN "
        "INSERT INTO history_fts(history_fts, rowid, search_terms) "
        "VALUES('delete', old.id, COALESCE(old.search_terms, '')); "
        "INSERT INTO history_fts(rowid, search_terms) "
        "VALUES (new.id, COALESCE(new.search_terms, '')); "
        "END");

    db.Execute(
        "CREATE TRIGGER IF NOT EXISTS favorites_ai AFTER INSERT ON favorites BEGIN "
        "INSERT INTO favorites_fts(rowid, search_terms) "
        "VALUES (new.rowid, COALESCE(new.search_terms, '')); "
        "END");
    db.Execute(
        "CREATE TRIGGER IF NOT EXISTS favorites_ad AFTER DELETE ON favorites BEGIN "
        "INSERT INTO favorites_fts(favorites_fts, rowid, search_terms) "
        "VALUES('delete', old.rowid, COALESCE(old.search_terms, '')); "
        "END");
    db.Execute(
        "CREATE TRIGGER IF NOT EXISTS favorites_au "
        "AFTER UPDATE OF search_terms, rowid, _rowid_, oid ON favorites "
        "WHEN old.rowid IS NOT new.rowid OR old.search_terms IS NOT new.search_terms BEGIN "
        "INSERT INTO favorites_fts(favorites_fts, rowid, search_terms) "
        "VALUES('delete', old.rowid, COALESCE(old.search_terms, '')); "
        "INSERT INTO favorites_fts(rowid, search_terms) "
        "VALUES (new.rowid, COALESCE(new.search_terms, '')); "
        "END");

    if (rebuildHistory) {
        db.Execute("INSERT INTO history_fts(history_fts) VALUES('rebuild')");
    }
    if (rebuildFavorites) {
        db.Execute("INSERT INTO favorites_fts(favorites_fts) VALUES('rebuild')");
    }
}

// Raw writers name text_content, never text_z. Capture NEW while it still holds the
// logical value. The second trigger consumes the packed value exactly once per row,
// both during migration and for future writes. Column-specific FTS triggers do not
// observe these storage-only rewrites.
void InstallBodyTriggers(Database& db, bool history) {
    const std::string table = history ? "history_items" : "favorites";
    const std::string key = history ? "id=NEW.id" : "rowid=NEW.rowid";
    const std::string side = history ?
        "INSERT INTO history_bodies(doc,frame) SELECT NEW.id,NEW.text_z "
        "WHERE wc_utf16_bytes(NEW.text_content)>262144; " : "";
    const std::string marker = history ?
        ",text_z=CASE WHEN EXISTS(SELECT 1 FROM history_bodies WHERE doc=NEW.id) "
        "THEN X'' ELSE NEW.text_z END" : "";
    db.Execute(("CREATE TRIGGER " + table + "_body_frame AFTER UPDATE OF text_z ON " + table +
        " WHEN NEW.text_z IS NOT NULL AND NEW.text_content IS NOT NULL BEGIN " + side +
        "UPDATE " + table + " SET text_content=NULL" + marker + " WHERE " + key + "; END").c_str());

    const std::string eligible = "NEW.item_kind='text' AND typeof(NEW.text_content)='text'";
    const std::string refresh = (history ? BodyScreenRefreshSql() +
        " DELETE FROM history_bodies WHERE doc=NEW.id; " : "") +
        "UPDATE " + table + " SET text_z=CASE WHEN " + eligible +
        " THEN wc_pack_legacy(NEW.text_content) END WHERE " + key +
        " AND (text_z IS NOT NULL OR (" + eligible + ")); END";
    db.Execute(("CREATE TRIGGER " + table + "_body_ai AFTER INSERT ON " + table +
        " BEGIN " + refresh).c_str());
    // A raw NULL assigned over a packed body (whose physical text_content was
    // already NULL) is a logical deletion, not an internal clear. Test OLD too.
    db.Execute(("CREATE TRIGGER " + table + "_body_au AFTER UPDATE OF text_content ON " + table +
        " WHEN NOT (NEW.text_content IS NULL AND OLD.text_content IS NOT NULL AND NEW.text_z IS NOT NULL) "
        "BEGIN " + refresh).c_str());
}

void MigrateBodies(Database& db) {
    db.Execute("ALTER TABLE history_items ADD COLUMN text_z BLOB");
    db.Execute("ALTER TABLE favorites ADD COLUMN text_z BLOB");
    db.Execute("CREATE TABLE history_bodies(doc INTEGER PRIMARY KEY REFERENCES history_items(id) "
               "ON DELETE CASCADE ON UPDATE CASCADE,frame BLOB NOT NULL)");
    CreateBodyScreen(db); // Train and index the original, complete bodies.
    InstallBodyTriggers(db, true);
    InstallBodyTriggers(db, false);
    db.Execute("UPDATE history_items SET text_z=wc_pack_legacy(text_content) "
               "WHERE item_kind='text' AND typeof(text_content)='text'");
    db.Execute("UPDATE favorites SET text_z=wc_pack_legacy(text_content) "
               "WHERE item_kind='text' AND typeof(text_content)='text'");
}

void CheckBodyStoreReferences(Database& db) {
    if (db.Prepare(L"PRAGMA main.foreign_key_check").Step())
        throw std::runtime_error("Body store foreign key check failed");
    // rank=1 compares the actual FTS5 index with the external content, not just its own pages.
    db.Execute("INSERT INTO main.history_fts(history_fts,rank) VALUES('integrity-check',1)");
    db.Execute("INSERT INTO main.favorites_fts(favorites_fts,rank) VALUES('integrity-check',1)");
}

void RequireFavoriteRowidAlias(Database& db) {
    // An INTEGER PRIMARY KEY DESC or WITHOUT ROWID table has a separate PK index.
    // Neither is the rowid alias we need. Don't infer aliasing from current row values.
    auto q = db.Prepare(L"SELECT EXISTS(SELECT 1 FROM pragma_table_xinfo('favorites','main') "
        L"WHERE name='fts_id' AND upper(type)='INTEGER' AND pk=1 AND hidden=0) "
        L"AND NOT EXISTS(SELECT 1 FROM pragma_index_list('favorites','main') WHERE origin='pk') "
        L"AND NOT EXISTS(SELECT 1 FROM pragma_table_xinfo('favorites','main') "
        L"WHERE lower(name) IN ('rowid','_rowid_','oid'))");
    if (!q.Step() || !q.ColumnInt(0)) throw std::runtime_error("Missing stable favorites rowid alias");
}

void MigrateFavoriteRowids(Database& db) {
    // Historical upgrades appended columns in different orders. Retain the actual
    // column definitions/order/defaults rather than guessing the legacy layout.
    const auto ddl = TableDefinitionSql(db, L"favorites");
    const auto paren = ddl.find(L'(');
    const auto id = paren == std::wstring::npos ? paren : ddl.find_first_not_of(L" \t\r\n", paren + 1);
    const std::wstring oldKey = L"id TEXT PRIMARY KEY";
    if (id == std::wstring::npos || ddl.compare(id, oldKey.size(), oldKey) != 0 ||
        ddl.at(ddl.find_first_not_of(L" \t\r\n", id + oldKey.size())) != L',')
        throw std::runtime_error("Unknown legacy favorites primary key");
    {
        auto shape = db.Prepare(L"SELECT count(*)=15 AND sum(name='id' AND pk=1 AND [notnull]=0)=1 "
            L"AND count(*)=sum(hidden=0 AND name IN "
            L"('id','source_history_id','title','note','item_kind','text_content','image_rel_path','thumb_rel_path',"
            L"'group_name','search_terms','order_rank','paste_count','created_at','updated_at','text_z')) "
            L"FROM pragma_table_xinfo('favorites','main')");
        if (!shape.Step() || !shape.ColumnInt(0)) throw std::runtime_error("Unknown legacy favorites layout");
    }
    {
        auto required = db.Prepare(L"SELECT count(*)=12 FROM main.sqlite_master WHERE tbl_name='favorites' AND "
            L"((type='trigger' AND name IN ('favorites_ai','favorites_ad','favorites_au','favorites_body_ai',"
            L"'favorites_body_au','favorites_body_frame')) OR (type='index' AND name IN ('idx_favorites_order',"
            L"'idx_favorites_usage','idx_favorites_group_order','idx_favorites_group_usage','idx_favorites_search_paths',"
            L"'idx_favorites_source_history')))");
        if (!required.Step() || !required.ColumnInt(0)) throw std::runtime_error("Incomplete legacy favorites catalog");
    }
    // DROP TABLE runs FK actions even though ordinary delete triggers do not fire.
    // No supported schema has an FK into favorites. Never cascade a user's rows.
    if (db.Prepare(L"SELECT 1 FROM main.sqlite_master m,pragma_foreign_key_list(m.name,'main') f "
                   L"WHERE m.type='table' AND f.[table]='favorites' COLLATE NOCASE LIMIT 1").Step())
        throw std::runtime_error("Unexpected foreign key into favorites");
    CheckBodyStoreReferences(db);

    std::vector<std::wstring> objects;
    {
        // Reinstall in creation order, including partial indexes and the source cleanup
        // trigger on history_items (which must not reference a missing table at RENAME).
        auto q = db.Prepare(L"SELECT name,sql FROM main.sqlite_master WHERE sql IS NOT NULL AND "
            L"((tbl_name='favorites' AND type IN ('index','trigger')) OR "
            L"(tbl_name='history_items' AND type='trigger' AND name='history_favorite_source_ad')) ORDER BY rowid");
        bool updateTrigger = false;
        while (q.Step()) {
            auto sql = q.ColumnText(1);
            if (q.ColumnText(0) == L"favorites_au") {
                const auto clause = sql.find(L"UPDATE OF search_terms, rowid, _rowid_, oid ON favorites");
                if (clause == std::wstring::npos) throw std::runtime_error("Unknown favorites FTS update trigger");
                sql.insert(clause + std::wstring_view(L"UPDATE OF ").size(), L"fts_id, ");
                updateTrigger = true;
            }
            objects.push_back(std::move(sql));
        }
        if (!updateTrigger) throw std::runtime_error("Missing favorites FTS update trigger");
    }
    db.Prepare(L"CREATE TABLE main.wcx_favorites_v7 (fts_id INTEGER PRIMARY KEY, id TEXT UNIQUE" +
               ddl.substr(id + oldKey.size())).Execute();
    // No triggers on the destination yet: copy stored values, including NULL/BLOB IDs,
    // anomalous raw bodies and already packed frames, without decoding or repacking.
    db.Execute("INSERT INTO main.wcx_favorites_v7 SELECT f.rowid,f.* FROM main.favorites f");
    // Applying affinity on INSERT must not silently normalize an anomalous legacy
    // value (or lose a row to a legacy conflict policy). Compare by the copied key;
    // the BLOB cast compares TEXT in the store encoding, including embedded NULs.
    std::wstring mismatch = L"SELECT 1 FROM main.favorites o LEFT JOIN main.wcx_favorites_v7 n "
                            L"ON n.fts_id=o.rowid WHERE n.fts_id IS NULL";
    {
        auto columns = db.Prepare(L"SELECT name FROM pragma_table_xinfo('favorites','main')");
        while (columns.Step()) {
            const auto name = columns.ColumnText(0); // whitelist checked above
            const auto old = L"o." + name, copy = L"n." + name;
            mismatch += L" OR typeof(" + old + L")<>typeof(" + copy + L") OR CASE typeof(" + old +
                L") WHEN 'text' THEN CAST(" + old + L" AS BLOB) IS NOT CAST(" + copy + L" AS BLOB) ELSE " +
                old + L" IS NOT " + copy + L" END";
        }
    }
    if (db.Prepare(mismatch + L" LIMIT 1").Step()) throw std::runtime_error("Favorites row copy mismatch");
    db.Execute("DROP TRIGGER main.history_favorite_source_ad; DROP TABLE main.favorites; "
               "ALTER TABLE main.wcx_favorites_v7 RENAME TO favorites");
    for (const auto& sql : objects) db.Prepare(sql).Execute();
    RequireFavoriteRowidAlias(db);
    CheckBodyStoreReferences(db);
}

}  // namespace

bool CompactBodyStore(Database& db) {
    if (!db.IsAutocommit() || ReadSchemaVersion(db) != 7)
        throw std::runtime_error("Body compaction requires a committed schema 7 store");
    RequireFavoriteRowidAlias(db);
    {
        auto q = db.Prepare(L"SELECT query_only, freelist_count * page_size >= 262144 "
            L"FROM pragma_query_only,pragma_freelist_count,pragma_page_size");
        if (!q.Step() || q.ColumnInt(0)) throw std::runtime_error("Body compaction requires a writer");
        if (!q.ColumnInt(1)) return false;
    }
    // VACUUM rewrites every ordinary table, not just favorites. Refuse if an
    // unrecognized extension could depend on implicit rowids that SQLite may renumber.
    if (db.Prepare(L"SELECT 1 FROM pragma_table_list t WHERE t.schema='main' AND t.type='table' "
        L"AND t.name NOT GLOB 'sqlite_*' AND t.wr=0 AND (NOT EXISTS(SELECT 1 FROM "
        L"pragma_table_xinfo(t.name,'main') WHERE pk=1 AND upper(type)='INTEGER') OR EXISTS(SELECT 1 FROM "
        L"pragma_index_list(t.name,'main') WHERE origin='pk')) LIMIT 1").Step())
        throw std::runtime_error("Body compaction found an unstable table rowid");
    CheckBodyStoreReferences(db);
    db.Execute("VACUUM main");
    RequireFavoriteRowidAlias(db);
    CheckBodyStoreReferences(db);
    auto checkpoint = db.Prepare(L"PRAGMA main.wal_checkpoint(TRUNCATE)");
    if (!checkpoint.Step() || checkpoint.ColumnInt(0) != 0)
        throw std::runtime_error("Body compaction WAL checkpoint incomplete");
    return true;
}

const char* kSchemaSql = R"SQL(
CREATE TABLE IF NOT EXISTS history_items (
    id INTEGER PRIMARY KEY,
    item_kind TEXT NOT NULL,
    text_content TEXT,
    image_rel_path TEXT,
    thumb_rel_path TEXT,
    legacy_content_type TEXT,
    source_app TEXT,
    dedup_key TEXT NOT NULL,
    search_terms TEXT NOT NULL DEFAULT '',
    is_pinned INTEGER NOT NULL DEFAULT 0,
    paste_count INTEGER NOT NULL DEFAULT 0,
    order_rank INTEGER NOT NULL,
    created_at INTEGER NOT NULL,
    updated_at INTEGER NOT NULL,
    imported_legacy_id INTEGER,
    imported_legacy_uuid TEXT
);

CREATE TABLE IF NOT EXISTS favorites (
    id TEXT PRIMARY KEY,
    source_history_id INTEGER,
    title TEXT NOT NULL,
    note TEXT NOT NULL DEFAULT '',
    item_kind TEXT NOT NULL,
    text_content TEXT,
    image_rel_path TEXT,
    thumb_rel_path TEXT,
    group_name TEXT NOT NULL DEFAULT '全部',
    search_terms TEXT NOT NULL DEFAULT '',
    order_rank INTEGER NOT NULL,
    paste_count INTEGER NOT NULL DEFAULT 0,
    created_at INTEGER NOT NULL,
    updated_at INTEGER NOT NULL
);

CREATE VIRTUAL TABLE IF NOT EXISTS history_fts
USING fts5(search_terms, content='history_items', content_rowid='id');

CREATE VIRTUAL TABLE IF NOT EXISTS favorites_fts
USING fts5(search_terms, content='favorites', content_rowid='rowid');
)SQL";

void ConfigureDatabaseConnection(Database& db, const bool writable) {
    db.Execute("PRAGMA busy_timeout=5000");
    wchar_t volumePath[MAX_PATH]{};
    if (!writable && !db.UsesUriLocation() &&
        ::GetVolumePathNameW(db.ConnectionLocation().c_str(), volumePath, MAX_PATH) != FALSE &&
        ::GetDriveTypeW(volumePath) == DRIVE_FIXED) {
        // Read-only scans can share file pages instead of cycling a small heap cache.
        // SQLite clamps or ignores the limit when this VFS cannot map the file.
        db.Execute("PRAGMA mmap_size=134217728");
    }
    if (writable) {
        // Required on every writer (including non-migrating clones). In particular,
        // REPLACE's implicit delete must notify external-content FTS and cascade.
        db.Execute("PRAGMA foreign_keys=ON");
        db.Execute("PRAGMA recursive_triggers=ON");
        db.Execute("PRAGMA mmap_size=0");
        bool usesWal = false;
        {
            auto statement = db.Prepare(L"PRAGMA journal_mode");
            usesWal = statement.Step() && statement.ColumnText(0) == L"wal";
        }
        if (!usesWal) {
            db.Execute("PRAGMA journal_mode=WAL");
        }
    }
}

namespace {
// Both writers use named columns. Upgrades can preserve a different order
// of the simple comma-separated declarations. Other SQL must match exactly.
std::wstring BodyLayoutKey(Database& db, const wchar_t* sql, std::wstring_view table, std::wstring_view prefix) {
    auto layout = db.Prepare(sql);
    std::wstring ddl;
    while (layout.Step()) {
        for (int column = 0; column < 4; ++column) {
            const auto value = layout.ColumnText(column);
            if (column == 3 && layout.ColumnText(1) == table) {
                std::wstring_view fields(value);
                if (fields.substr(0, prefix.size()) != prefix || fields.back() != L')') return {};
                fields.remove_prefix(prefix.size());
                fields.remove_suffix(1);
                std::vector<std::wstring_view> columns;
                for (;;) {
                    const auto comma = fields.find(L',');
                    auto field = fields.substr(0, comma);
                    const auto first = field.find_first_not_of(L" \t\r\n");
                    if (first == field.npos || columns.size() >= 17) return {};
                    const auto last = field.find_last_not_of(L" \t\r\n");
                    columns.push_back(field.substr(first, last - first + 1));
                    if (comma == fields.npos) break;
                    fields.remove_prefix(comma + 1);
                }
                std::sort(columns.begin(), columns.end());
                for (auto field : columns) {
                    ddl.append(field);
                    ddl.push_back(L',');
                }
            } else ddl += value;
            ddl.push_back(L'\0');
        }
        if (ddl.size() > 16384) return {};
    }
    return ContentFingerprint::ForText(ddl);
}

bool CanWritePackedBody(Database& db) {
    if (db.IsAutocommit() || ReadSchemaVersion(db) != 7) return false;
    // A TEMP trigger or shadow table can observe the original raw value.
    if (db.Prepare(L"SELECT 1 FROM sqlite_temp_master LIMIT 1").Step()) return false;
    for (const auto sql : {L"PRAGMA foreign_keys", L"PRAGMA recursive_triggers"}) {
        auto check = db.Prepare(sql);
        if (!check.Step() || !check.ColumnInt(0)) return false;
    }
    return true;
}
} // namespace

bool CanInsertPackedHistory(Database& db) {
    if (!CanWritePackedBody(db)) return false;
    // Only the two history layouts generated by the v7 migrations are known:
    // the base tables and the same schema after merging duplicate origins.
    // Exact trigger SQL matters even when an extension reuses a built-in name.
    const auto key = BodyLayoutKey(db,
        L"SELECT type,name,tbl_name,sql FROM main.sqlite_master "
        L"WHERE lower(tbl_name) GLOB 'history_*' ORDER BY name",
        L"history_items", L"CREATE TABLE history_items (");
    return key == L"text:sha256:7024079beba8c01869c983542a6de33aabef49a868267dcdec600f2dc1446155" ||
           key == L"text:sha256:6c39975959ac559e71349425fc3650e06b645ed2aa9656690d9a6331937f1da2";
}

bool CanWritePackedFavorite(Database& db) {
    if (!CanWritePackedBody(db)) return false;
    // Include replacement triggers and observers on FTS shadow tables. The
    // v7 rename quotes the table name. Upgraded v5 triggers may use line breaks.
    const auto key = BodyLayoutKey(db,
        L"SELECT type,name,tbl_name,sql FROM main.sqlite_master WHERE sql IS NOT NULL AND "
        L"(tbl_name='favorites' COLLATE NOCASE OR name='favorites_fts' COLLATE NOCASE "
        L"OR (type='trigger' AND lower(tbl_name) GLOB 'favorites_fts*')) ORDER BY name",
        L"favorites", L"CREATE TABLE \"favorites\" (");
    return key == L"text:sha256:e36aa47cee19a10bb2a5c76b0697666849991f696a24f291ff9ef34c130ef548" ||
           key == L"text:sha256:306a0a6b591dc8d67e3549e8542deb08cc90655ee7fb327553dc461cffb684a5" ||
           key == L"text:sha256:2e3ad5ba058a099a1f49cc9c7cf05c76eeddab29a523a75e0b42e0c5575b76d5";
}

void EnsureSchema(Database& db) {
    const auto version = ReadSchemaVersion(db);
    if (version == kCurrentSchemaVersion) {
        RequireFavoriteRowidAlias(db);
        return;
    }
    if (version < 0 || version > kCurrentSchemaVersion) {
        throw std::runtime_error("Unsupported database schema version");
    }

    // Schema work and its version marker commit together.
    const bool ownsTransaction = db.IsAutocommit();
    bool compact = false;
    db.Execute(ownsTransaction ? "BEGIN IMMEDIATE" : "SAVEPOINT winclipboardx_schema_migration");
    try {
        // Another opener may have finished upgrading while we waited for its lock.
        const auto lockedVersion = ReadSchemaVersion(db);
        if (lockedVersion < 0 || lockedVersion > kCurrentSchemaVersion) {
            throw std::runtime_error("Unsupported database schema version");
        }
        if (lockedVersion < 1) {
            bool rebuildHistory = false;
            bool rebuildFavorites = false;

            EnsureHistoryTable(db, rebuildHistory);
            EnsureFavoritesTable(db, rebuildFavorites);
            EnsureIndexes(db);

            // Replace legacy unconditional update triggers before changing index terms.
            db.Execute("DROP TRIGGER IF EXISTS history_items_ai");
            db.Execute("DROP TRIGGER IF EXISTS history_items_ad");
            db.Execute("DROP TRIGGER IF EXISTS history_items_au");
            db.Execute("DROP TRIGGER IF EXISTS favorites_ai");
            db.Execute("DROP TRIGGER IF EXISTS favorites_ad");
            db.Execute("DROP TRIGGER IF EXISTS favorites_au");

            if (TableExists(db, L"history_fts") && FtsTableNeedsReset(db, L"history_fts")) {
                DropHistoryFts(db);
                rebuildHistory = true;
            } else if (!TableExists(db, L"history_fts")) {
                rebuildHistory = true;
            }

            if (TableExists(db, L"favorites_fts") && FtsTableNeedsReset(db, L"favorites_fts")) {
                DropFavoritesFts(db);
                rebuildFavorites = true;
            } else if (!TableExists(db, L"favorites_fts")) {
                rebuildFavorites = true;
            }

            BackfillHistorySearchTerms(db, rebuildHistory);
            BackfillFavoriteSearchTerms(db, rebuildFavorites);
            EnsureFts(db, rebuildHistory, rebuildFavorites);
        }
        if (lockedVersion < 2) {
            db.Execute(
                "CREATE INDEX IF NOT EXISTS idx_history_items_search_paths "
                "ON history_items(image_rel_path, thumb_rel_path) "
                "WHERE image_rel_path IS NOT NULL OR thumb_rel_path IS NOT NULL");
            db.Execute(
                "CREATE INDEX IF NOT EXISTS idx_favorites_search_paths "
                "ON favorites(image_rel_path, thumb_rel_path) "
                "WHERE image_rel_path IS NOT NULL OR thumb_rel_path IS NOT NULL");
        }
        if (lockedVersion < 3) {
            ReplaceTextDedupKeysWithFingerprints(db);
            // Keep this non-unique: duplicate capture can be explicitly enabled,
            // and a digest alone must never authorize merging different text.
            db.Execute(
                "CREATE INDEX IF NOT EXISTS idx_history_text_dedup "
                "ON history_items(dedup_key) WHERE item_kind = 'text'");
        }
        if (lockedVersion < 4) {
            db.Execute(
                "CREATE INDEX IF NOT EXISTS idx_favorites_source_history ON favorites(source_history_id)");
            db.Execute(
                "UPDATE favorites SET source_history_id=NULL WHERE source_history_id IS NOT NULL "
                "AND NOT EXISTS (SELECT 1 FROM history_items WHERE id=favorites.source_history_id)");
            db.Execute(
                "CREATE TRIGGER IF NOT EXISTS history_favorite_source_ad AFTER DELETE ON history_items BEGIN "
                "UPDATE favorites SET source_history_id=NULL WHERE source_history_id=old.id; END");
        }
        if (lockedVersion < 5) {
            // Keep the expressions identical to HistoryRepository's timeline ordering.
            db.Execute(
                "CREATE INDEX IF NOT EXISTS idx_history_first_captured ON history_items ("
                "CASE WHEN created_at BETWEEN 1000000000 AND 9999999999 THEN created_at * 1000 ELSE created_at END DESC, id DESC)");
            db.Execute(
                "CREATE INDEX IF NOT EXISTS idx_history_last_activity ON history_items ("
                "CASE WHEN updated_at BETWEEN 1000000000 AND 9999999999 THEN updated_at * 1000 ELSE updated_at END DESC, id DESC)");
        }
        if (lockedVersion < 6) {
            MigrateBodies(db);
        }
        if (lockedVersion < 7) {
            MigrateFavoriteRowids(db);
            compact = ownsTransaction && (lockedVersion == 5 || lockedVersion == 6);
            db.Execute(("PRAGMA user_version=" + std::to_string(kCurrentSchemaVersion)).c_str());
        } else {
            RequireFavoriteRowidAlias(db);
        }
        db.Execute(ownsTransaction ? "COMMIT" : "RELEASE winclipboardx_schema_migration");
    } catch (...) {
        // SQLITE_INTERRUPT may have rolled the transaction back already.
        // Cleanup must preserve the original migration error in either case.
        if (!db.IsAutocommit()) {
            try {
                if (ownsTransaction) {
                    db.Execute("ROLLBACK");
                } else {
                    db.Execute("ROLLBACK TO winclipboardx_schema_migration");
                    db.Execute("RELEASE winclipboardx_schema_migration");
                }
            } catch (...) {}
        }
        throw;
    }
    // A caller-owned outer transaction may still roll back. Its owner may elect
    // to compact after COMMIT; a subsequent v7 open never retries automatically.
    if (compact) {
        try { CompactBodyStore(db); }
        catch (const std::exception&) {
            ::OutputDebugStringW(L"WinClipboardX: schema 7 committed; physical compaction incomplete.\n");
        }
    }
}

}  // namespace winclipboardx
