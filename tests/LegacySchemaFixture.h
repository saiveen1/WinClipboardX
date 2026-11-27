#pragma once

#include "storage/Database.h"
#include "storage/BodyScreen.h"
#include <stdexcept>

namespace winclipboardx::test {

// Frozen v5 DDL, deliberately independent of EnsureSchema and the current schema.
inline void CreateLegacyV5Fixture(Database& db) {
    auto empty = db.Prepare(L"SELECT (SELECT user_version FROM pragma_user_version)=0 AND "
                            L"NOT EXISTS(SELECT 1 FROM sqlite_master WHERE name NOT LIKE 'sqlite_%') "
                            L"AND (SELECT query_only FROM pragma_query_only)=0");
    if (!empty.Step() || !empty.ColumnInt(0)) throw std::runtime_error("legacy fixture requires an empty writable database");
    db.Execute(R"SQL(
CREATE TABLE history_items (id INTEGER PRIMARY KEY, item_kind TEXT NOT NULL, text_content TEXT,
 image_rel_path TEXT, thumb_rel_path TEXT, legacy_content_type TEXT, source_app TEXT,
 dedup_key TEXT NOT NULL, search_terms TEXT NOT NULL DEFAULT '', is_pinned INTEGER NOT NULL DEFAULT 0,
 paste_count INTEGER NOT NULL DEFAULT 0, order_rank INTEGER NOT NULL, created_at INTEGER NOT NULL,
 updated_at INTEGER NOT NULL, imported_legacy_id INTEGER, imported_legacy_uuid TEXT);
CREATE TABLE favorites (id TEXT PRIMARY KEY, source_history_id INTEGER, title TEXT NOT NULL,
 note TEXT NOT NULL DEFAULT '', item_kind TEXT NOT NULL, text_content TEXT, image_rel_path TEXT,
 thumb_rel_path TEXT, group_name TEXT NOT NULL DEFAULT '全部', search_terms TEXT NOT NULL DEFAULT '',
 order_rank INTEGER NOT NULL, paste_count INTEGER NOT NULL DEFAULT 0, created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL);
CREATE INDEX idx_history_items_order ON history_items(is_pinned DESC, order_rank DESC, updated_at DESC);
CREATE INDEX idx_history_items_kind_order ON history_items(item_kind, is_pinned DESC, order_rank DESC, updated_at DESC);
CREATE INDEX idx_favorites_order ON favorites(updated_at DESC, order_rank DESC);
CREATE INDEX idx_favorites_usage ON favorites(paste_count DESC, updated_at DESC, order_rank DESC);
CREATE INDEX idx_favorites_group_order ON favorites(COALESCE(group_name, ''), updated_at DESC, order_rank DESC);
CREATE INDEX idx_favorites_group_usage ON favorites(COALESCE(group_name, ''), paste_count DESC, updated_at DESC, order_rank DESC);
CREATE INDEX idx_history_items_search_paths ON history_items(image_rel_path, thumb_rel_path) WHERE image_rel_path IS NOT NULL OR thumb_rel_path IS NOT NULL;
CREATE INDEX idx_favorites_search_paths ON favorites(image_rel_path, thumb_rel_path) WHERE image_rel_path IS NOT NULL OR thumb_rel_path IS NOT NULL;
CREATE INDEX idx_history_text_dedup ON history_items(dedup_key) WHERE item_kind = 'text';
CREATE INDEX idx_favorites_source_history ON favorites(source_history_id);
CREATE INDEX idx_history_first_captured ON history_items(CASE WHEN created_at BETWEEN 1000000000 AND 9999999999 THEN created_at * 1000 ELSE created_at END DESC, id DESC);
CREATE INDEX idx_history_last_activity ON history_items(CASE WHEN updated_at BETWEEN 1000000000 AND 9999999999 THEN updated_at * 1000 ELSE updated_at END DESC, id DESC);
CREATE VIRTUAL TABLE history_fts USING fts5(search_terms, content='history_items', content_rowid='id');
CREATE VIRTUAL TABLE favorites_fts USING fts5(search_terms, content='favorites', content_rowid='rowid');
CREATE TRIGGER history_items_ai AFTER INSERT ON history_items BEGIN
 INSERT INTO history_fts(rowid, search_terms) VALUES(new.id, COALESCE(new.search_terms, '')); END;
CREATE TRIGGER history_items_ad AFTER DELETE ON history_items BEGIN
 INSERT INTO history_fts(history_fts, rowid, search_terms) VALUES('delete', old.id, COALESCE(old.search_terms, '')); END;
CREATE TRIGGER history_items_au AFTER UPDATE OF search_terms, id, rowid, _rowid_, oid ON history_items
 WHEN old.id IS NOT new.id OR old.search_terms IS NOT new.search_terms BEGIN
 INSERT INTO history_fts(history_fts, rowid, search_terms) VALUES('delete', old.id, COALESCE(old.search_terms, ''));
 INSERT INTO history_fts(rowid, search_terms) VALUES(new.id, COALESCE(new.search_terms, '')); END;
CREATE TRIGGER favorites_ai AFTER INSERT ON favorites BEGIN
 INSERT INTO favorites_fts(rowid, search_terms) VALUES(new.rowid, COALESCE(new.search_terms, '')); END;
CREATE TRIGGER favorites_ad AFTER DELETE ON favorites BEGIN
 INSERT INTO favorites_fts(favorites_fts, rowid, search_terms) VALUES('delete', old.rowid, COALESCE(old.search_terms, '')); END;
CREATE TRIGGER favorites_au AFTER UPDATE OF search_terms, rowid, _rowid_, oid ON favorites
 WHEN old.rowid IS NOT new.rowid OR old.search_terms IS NOT new.search_terms BEGIN
 INSERT INTO favorites_fts(favorites_fts, rowid, search_terms) VALUES('delete', old.rowid, COALESCE(old.search_terms, ''));
 INSERT INTO favorites_fts(rowid, search_terms) VALUES(new.rowid, COALESCE(new.search_terms, '')); END;
CREATE TRIGGER history_favorite_source_ad AFTER DELETE ON history_items BEGIN
 UPDATE favorites SET source_history_id=NULL WHERE source_history_id=old.id; END;
PRAGMA user_version=5;
)SQL");
}

// Reproduce the 0.4.0 packing step without creating the v7 rowid alias or vacuuming.
// Only used on caller-owned generated fixtures, never to open an external store.
inline void MigrateV5FixtureToV6(Database& db) {
    {
        auto version = db.Prepare(L"PRAGMA user_version");
        if (!version.Step() || version.ColumnInt(0) != 5 || !db.IsAutocommit())
            throw std::runtime_error("v6 fixture needs a standalone v5 store");
    }
    db.Execute("BEGIN IMMEDIATE");
    try {
        db.Execute("ALTER TABLE history_items ADD COLUMN text_z BLOB; ALTER TABLE favorites ADD COLUMN text_z BLOB;"
                   "CREATE TABLE history_bodies(doc INTEGER PRIMARY KEY REFERENCES history_items(id) "
                   "ON DELETE CASCADE ON UPDATE CASCADE,frame BLOB NOT NULL)");
        CreateBodyScreen(db);
        for (bool history : {true,false}) {
            const std::string table = history ? "history_items" : "favorites";
            const std::string key = history ? "id=NEW.id" : "rowid=NEW.rowid";
            const std::string side = history ? "INSERT INTO history_bodies(doc,frame) SELECT NEW.id,NEW.text_z WHERE wc_utf16_bytes(NEW.text_content)>262144; " : "";
            const std::string marker = history ? ",text_z=CASE WHEN EXISTS(SELECT 1 FROM history_bodies WHERE doc=NEW.id) THEN X'' ELSE NEW.text_z END" : "";
            db.Execute(("CREATE TRIGGER "+table+"_body_frame AFTER UPDATE OF text_z ON "+table+
                " WHEN NEW.text_z IS NOT NULL AND NEW.text_content IS NOT NULL BEGIN "+side+
                "UPDATE "+table+" SET text_content=NULL"+marker+" WHERE "+key+"; END").c_str());
            const std::string eligible = "NEW.item_kind='text' AND typeof(NEW.text_content)='text'";
            const std::string refresh = (history ? BodyScreenRefreshSql()+" DELETE FROM history_bodies WHERE doc=NEW.id; " : "")+
                "UPDATE "+table+" SET text_z=CASE WHEN "+eligible+" THEN wc_pack_legacy(NEW.text_content) END WHERE "+key+
                " AND (text_z IS NOT NULL OR ("+eligible+")); END";
            db.Execute(("CREATE TRIGGER "+table+"_body_ai AFTER INSERT ON "+table+" BEGIN "+refresh).c_str());
            db.Execute(("CREATE TRIGGER "+table+"_body_au AFTER UPDATE OF text_content ON "+table+
                " WHEN NOT (NEW.text_content IS NULL AND OLD.text_content IS NOT NULL AND NEW.text_z IS NOT NULL) BEGIN "+refresh).c_str());
            db.Execute(("UPDATE "+table+" SET text_z=wc_pack_legacy(text_content) WHERE item_kind='text' AND typeof(text_content)='text'").c_str());
        }
        db.Execute("PRAGMA user_version=6; COMMIT");
    } catch (...) { if (!db.IsAutocommit()) db.Execute("ROLLBACK"); throw; }
}
} // namespace winclipboardx::test
