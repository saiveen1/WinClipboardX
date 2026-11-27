#!/usr/bin/env python3
"""One-shot SQL-layer storage experiment. Run only under the supervising parent.

The parent must provision and verify a protected, user-only directory and set
TEMP/TMP inside it, invoke Python with -I -B -u, and remove all artifacts in a
finally block. This program never opens the active store. Output is JSONL only.
"""
import json
import os
import re
import sqlite3
import stat
import sys
import time
import traceback
import uuid
import zlib
from pathlib import Path

STAGE = "arguments"
CONNECTIONS = []


def emit(event, **fields):
    print(json.dumps({"event": event, "stage": STAGE, **fields}, ensure_ascii=True), flush=True)


def require(condition):
    if not condition:
        raise ValueError("check failed")


def enter(name):
    global STAGE
    STAGE = name
    emit("begin")


def check_chain(path):
    path = Path(os.path.abspath(path))
    for part in (path, *path.parents):
        info = os.lstat(part)
        require(not stat.S_ISLNK(info.st_mode))
        require(not (getattr(info, "st_file_attributes", 0) & 0x400))
    return path


def validate_dir():
    require(len(sys.argv) == 2 and "PI_SCRATCH_DIR" in os.environ)
    root = check_chain(os.environ["PI_SCRATCH_DIR"])
    directory = check_chain(sys.argv[1])
    require(directory.parent == root and directory.is_dir())
    match = re.fullmatch(r"space-trial-([0-9a-fA-F-]+)", directory.name)
    require(match is not None)
    require(str(uuid.UUID(match.group(1))) == match.group(1).lower())
    if os.name != "nt":
        info = directory.stat()
        require(info.st_uid == os.getuid() and not (info.st_mode & 0o077))
    # On Windows the protected user-only DACL is a parent-enforced precondition.
    for key in ("TEMP", "TMP"):
        require(key in os.environ)
        temp = check_chain(os.environ[key])
        require(temp.is_dir() and (temp == directory or directory in temp.parents))
    snapshot = directory / "snapshot.db"
    info = os.lstat(snapshot)
    require(stat.S_ISREG(info.st_mode) and not stat.S_ISLNK(info.st_mode))
    require(not (getattr(info, "st_file_attributes", 0) & 0x400))
    require(info.st_nlink == 1)
    for stem in ("snapshot.db", "baseline.db", "space.db"):
        for suffix in ("-wal", "-shm", "-journal"):
            require(not os.path.lexists(directory / (stem + suffix)))
    for stem in ("baseline.db", "space.db"):
        require(not os.path.lexists(directory / stem))
    return directory, snapshot


def connect(path, immutable=False):
    if immutable:
        db = sqlite3.connect(path.as_uri() + "?mode=ro&immutable=1", uri=True)
    else:
        db = sqlite3.connect(str(path))
    CONNECTIONS.append(db)
    db.execute("PRAGMA temp_store=MEMORY")
    require(db.execute("PRAGMA temp_store").fetchone()[0] == 2)
    return db


def close(db):
    db.close()
    CONNECTIONS.remove(db)


def exclusive(path):
    fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
    os.close(fd)


def check_database(db):
    require(db.execute("PRAGMA integrity_check").fetchall() == [("ok",)])
    require(db.execute("PRAGMA foreign_key_check").fetchone() is None)
    for fts in ("history_fts", "favorites_fts"):
        db.execute(f"INSERT INTO {fts}({fts}, rank) VALUES('integrity-check', 1)")
    db.commit()


def metadata(db):
    result = []
    for table in ("history_items", "favorites"):
        result.append(db.execute(f"SELECT count(*) FROM {table}").fetchone()[0])
        result.append(db.execute(f"PRAGMA index_list({table})").fetchall())
    return result


def verify_rows(a, b, compressed):
    for table in ("history_items", "favorites"):
        ca = a.execute(f"SELECT id, rowid, CAST(text_content AS BLOB) FROM {table} ORDER BY id")
        col = "text_z" if compressed else "NULL"
        cb = b.execute(f"SELECT id, rowid, CAST(text_content AS BLOB), {col} FROM {table} ORDER BY id")
        while True:
            left, right = ca.fetchone(), cb.fetchone()
            require((left is None) == (right is None))
            if left is None:
                break
            require(left[:2] == right[:2])
            original = left[2]
            if right[3] is not None:
                require(right[2] is None)
                actual = zlib.decompress(right[3])
            else:
                actual = right[2]
            require(original == actual)


def compress_rows(db):
    counts = {}
    for table in ("history_items", "favorites"):
        db.execute(f"ALTER TABLE {table} ADD COLUMN text_z BLOB")
        where = "item_kind='text' AND typeof(text_content)='text'"
        # Keyset paging avoids materializing the corpus and does not modify FTS columns.
        last = None
        changed = 0
        while True:
            if last is None:
                rows = db.execute(f"SELECT id, CAST(text_content AS BLOB) FROM {table} WHERE {where} ORDER BY id LIMIT 128").fetchall()
            else:
                rows = db.execute(f"SELECT id, CAST(text_content AS BLOB) FROM {table} WHERE {where} AND id > ? ORDER BY id LIMIT 128", (last,)).fetchall()
            if not rows:
                break
            for key, raw in rows:
                if raw is not None:
                    packed = zlib.compress(raw, 6)
                    if len(packed) < len(raw):
                        db.execute(f"UPDATE {table} SET text_content=NULL, text_z=? WHERE id=?", (packed, key))
                        changed += 1
            last = rows[-1][0]
        counts[table] = changed
    db.commit()
    return counts


def text_expr(candidate):
    return "CASE WHEN text_z IS NULL THEN text_content ELSE inflate_text(text_z) END" if candidate else "text_content"


def inflate(blob):
    return zlib.decompress(blob).decode("utf-16le")


def statement(table, candidate, page):
    body = text_expr(candidate)
    where = f"COALESCE({body}, '') LIKE ?"
    if not page:
        return f"SELECT count(*) FROM {table} WHERE {where}"
    order = ("is_pinned DESC, order_rank DESC, updated_at DESC, id DESC"
             if table == "history_items" else "updated_at DESC, order_rank DESC, id ASC")
    return f"SELECT id, substr(COALESCE({body}, ''),1,512) FROM {table} WHERE {where} ORDER BY {order} LIMIT 50"


def verify_matches(a, b, table, pattern):
    def cursor(db, candidate):
        body = text_expr(candidate)
        return db.execute(f"SELECT id FROM {table} WHERE COALESCE({body}, '') LIKE ? ORDER BY id", (pattern,))
    ca, cb = cursor(a, False), cursor(b, True)
    while True:
        x, y = ca.fetchone(), cb.fetchone()
        require(x == y)
        if x is None:
            break
    for page in (False, True):
        require(a.execute(statement(table, False, page), (pattern,)).fetchall() ==
                b.execute(statement(table, True, page), (pattern,)).fetchall())


def timed(db, sql, args):
    start = time.perf_counter_ns()
    db.execute(sql, args).fetchall()
    return (time.perf_counter_ns() - start) / 1_000_000


def measure(a, b, table, pattern, page):
    sqls = (statement(table, False, page), statement(table, True, page))
    rounds = []
    # Four pairs, alternating AB and BA; each block has three serial executions.
    for pair in range(4):
        record = {"pair": pair + 1, "order": "AB" if pair % 2 == 0 else "BA"}
        for i in ((0, 1) if pair % 2 == 0 else (1, 0)):
            record["baseline_ms" if i == 0 else "space_ms"] = [
                timed((a, b)[i], sqls[i], (pattern,)) for _ in range(3)]
        rounds.append(record)
        emit("round", table=table, operation="page" if page else "count", pair=record)
    return rounds


def extra_tests(a, b):
    # Same CJK MATCH+path candidate predicate as history search, without its excerpt/UI cache.
    where = (" FROM history_items WHERE id IN (SELECT h.id FROM history_fts CROSS JOIN history_items h "
             "ON h.id=history_fts.rowid WHERE history_fts MATCH ? AND h.item_kind='text' UNION ALL "
             "SELECT id FROM history_items WHERE (image_rel_path IS NOT NULL OR thumb_rel_path IS NOT NULL) "
             "AND (image_rel_path LIKE ? OR thumb_rel_path LIKE ?))")
    args = ('入口', '%入口%', '%入口%')
    for operation in ('fts_count', 'fts_page'):
        sqls = [("SELECT count(*)" + where if operation == 'fts_count' else
                 f"SELECT id,substr({text_expr(bool(i))},1,512)" + where +
                 " ORDER BY is_pinned DESC,order_rank DESC,updated_at DESC,id DESC LIMIT 50") for i in range(2)]
        expected = a.execute(sqls[0], args).fetchall()
        require(expected == b.execute(sqls[1], args).fetchall())
        for pair in range(4):
            record = {'pair': pair+1, 'order': 'BA' if pair%2 else 'AB'}
            for i in ((1,0) if pair%2 else (0,1)):
                record[('baseline_ms','space_ms')[i]] = [timed((a,b)[i], sqls[i], args) for _ in range(3)]
            emit('indexed', operation=operation, pair=record, matches=expected[0][0] if operation=='fts_count' else len(expected))
    # Commit and delete a deterministic non-private 32 KiB UTF-16 body. Not end-to-end capture.
    body = ('storage test 0123456789 ' * 800)[:16384]
    for pair in range(4):
        record = {'pair': pair+1}
        for i in ((1,0) if pair%2 else (0,1)):
            db = (a,b)[i]; ins, delete = [], []
            for _ in range(3):
                start = time.perf_counter_ns()
                if i:
                    packed = zlib.compress(body.encode('utf-16le'), 6)
                    cur = db.execute("INSERT INTO history_items(item_kind,text_z,dedup_key,search_terms,order_rank,created_at,updated_at) VALUES('text',?,'trial','trial',0,0,0)", (packed,))
                else:
                    cur = db.execute("INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) VALUES('text',?,'trial','trial',0,0,0)", (body,))
                db.commit(); ins.append((time.perf_counter_ns()-start)/1e6)
                key = cur.lastrowid
                require(db.execute('SELECT '+text_expr(bool(i))+' FROM history_items WHERE id=?',(key,)).fetchone()==(body,))
                start = time.perf_counter_ns(); require(db.execute('DELETE FROM history_items WHERE id=?',(key,)).rowcount==1); db.commit()
                delete.append((time.perf_counter_ns()-start)/1e6)
            record[('baseline','space')[i]]={'insert_ms':ins,'delete_ms':delete}
        emit('writes', pair=record)


def main():
    enter("preflight")
    directory, snapshot = validate_dir()
    emit("ok", code="OK")
    enter("snapshot_copy")
    source = connect(snapshot, True)
    require(source.execute("PRAGMA quick_check").fetchone() == ("ok",))
    require(source.execute("PRAGMA encoding").fetchone()[0].lower() == 'utf-16le')
    emit('snapshot', bytes=snapshot.stat().st_size, sqlite=sqlite3.sqlite_version, zlib=zlib.ZLIB_RUNTIME_VERSION)
    for name in ("baseline.db", "space.db"):
        target = directory / name
        exclusive(target)
        dest = connect(target)
        source.backup(dest)
        close(dest)
    close(source)
    emit("ok", code="OK")
    enter("prepare")
    a = connect(directory / "baseline.db")
    b = connect(directory / "space.db")
    for db in (a, b):
        require(db.execute("PRAGMA journal_mode=DELETE").fetchone()[0].lower() == "delete")
    require(metadata(a) == metadata(b))
    verify_rows(a, b, False)
    for db in (a, b):
        check_database(db)
    started = time.perf_counter()
    counts = compress_rows(b)
    migration_seconds = time.perf_counter() - started
    b.create_function("inflate_text", 1, inflate, deterministic=True)
    verify_rows(a, b, True)
    emit("ok", code="OK", compressed_rows=counts, migration_seconds=migration_seconds)
    enter("compact_verify")
    # VACUUM can renumber favorites rowids. Compare against the other copy before
    # and after each VACUUM, and abort rather than repair or claim equivalence.
    a.execute("VACUUM")
    verify_rows(a, b, True)
    started = time.perf_counter()
    b.execute("VACUUM")
    emit('candidate_compacted', seconds=time.perf_counter()-started)
    verify_rows(a, b, True)
    require(metadata(a) == metadata(b))
    for db in (a, b):
        check_database(db)
    sizes = {"baseline_bytes": (directory / "baseline.db").stat().st_size,
             "space_bytes": (directory / "space.db").stat().st_size}
    emit("ok", code="OK", **sizes)
    enter("search_verify")
    for table in ("history_items", "favorites"):
        for pattern in ("%入口%", "%connect%"):
            verify_matches(a, b, table, pattern)
            emit('matching', table=table, pattern='ascii' if pattern.isascii() else 'non_ascii',
                 count=a.execute(statement(table, False, False), (pattern,)).fetchone()[0])
    # Select the same longest text item without emitting its identity or content.
    key = a.execute("SELECT id FROM history_items WHERE text_content IS NOT NULL ORDER BY length(text_content) DESC, id DESC LIMIT 1").fetchone()
    if key is not None:
        left = a.execute("SELECT text_content FROM history_items WHERE id=?", key).fetchone()
        right = b.execute("SELECT " + text_expr(True) + " FROM history_items WHERE id=?", key).fetchone()
        require(left == right)
    emit("ok", code="OK", long_read_checked=key is not None)
    enter("measurement")
    emit("scope", code="SQL_ONLY", units="milliseconds", repetitions_per_block=3,
         pairs=4, page_limit=50, preview_characters=512,
         boundary="execute through fetchall, including Python conversion and candidate decompression; warm connections; not application or UI latency",
         ordering="history pinned/rank/updated/id; favorites updated/rank/id deterministic tie-break")
    for table in ("history_items", "favorites"):
        for label, pattern in (("non_ascii", "%入口%"), ("ascii", "%connect%")):
            for page in (False, True):
                emit("progress", table=table, pattern=label, operation="page" if page else "count")
                rounds = measure(a, b, table, pattern, page)
                emit("measurement", table=table, pattern=label, operation="page" if page else "count", rounds=rounds)
    if key is not None:
        emit("progress", table="history_items", operation="long_read")
        sqls = ("SELECT text_content FROM history_items WHERE id=?",
                "SELECT " + text_expr(True) + " FROM history_items WHERE id=?")
        rounds = []
        for pair in range(4):
            record = {"pair": pair + 1, "order": "AB" if pair % 2 == 0 else "BA"}
            for i in ((0, 1) if pair % 2 == 0 else (1, 0)):
                record["baseline_ms" if i == 0 else "space_ms"] = [timed((a, b)[i], sqls[i], key) for _ in range(3)]
            rounds.append(record)
        emit("measurement", table="history_items", operation="long_read", rounds=rounds)
    enter('indexed_and_write')
    extra_tests(a, b)
    require(metadata(a) == metadata(b))
    verify_rows(a, b, True)
    for db in (a,b):
        check_database(db)
    close(a)
    close(b)
    emit("ok", code="OK")
    enter("complete")
    emit("ok", code="OK", cleanup="parent", peak_memory="not measured")


if __name__ == "__main__":
    try:
        main()
    except BaseException as exc:
        frames = traceback.extract_tb(exc.__traceback__)
        line = (frames[-2].lineno if len(frames) > 1 and frames[-1].name == "require"
                else frames[-1].lineno if frames else 0)
        emit("error", code="EXPERIMENT_FAILED", line=line)
        sys.exit(1)
    finally:
        for connection in CONNECTIONS[:]:
            try:
                connection.close()
            except Exception:
                pass
