#!/usr/bin/env python3
"""P23 disposable SQLite experiment; run only under its private supervising parent.

The parent owns the work directory, its Windows DACL, and all cleanup.  The
reference must be an already retained, closed, read-only immutable snapshot.
JSONL contains only aggregate measurements, never database values or paths.
"""
import codecs
import itertools
import json
import re
import os
import sqlite3
import stat
import sys
import time
import traceback
import zlib
from pathlib import Path

stage = 'arguments'
connections = []


def emit(event, **values):
    print(json.dumps(dict(event=event, **values), ensure_ascii=True), flush=True)


def enter(name):
    global stage
    stage = name
    emit('stage', name=name)


def require(value):
    if not value:
        raise ValueError('check')


def chain(value):
    p = Path(os.path.abspath(value))
    for part in (p, *p.parents):
        s = os.lstat(part)
        require(not stat.S_ISLNK(s.st_mode) and not (getattr(s, 'st_file_attributes', 0) & 0x400))
    return p


def preflight():
    require(len(sys.argv) == 3 and 'PI_SCRATCH_DIR' in os.environ)
    root, work, ref = chain(os.environ['PI_SCRATCH_DIR']), chain(sys.argv[2]), chain(sys.argv[1])
    require(work.parent == root and work.is_dir() and not any(work.iterdir()))
    require(re.fullmatch(r'reference-measure-[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}', work.name) is not None)
    require(ref.is_file() and work != ref.parent and ref.parent not in work.parents)
    require(work not in ref.parents and not os.path.samefile(work, ref.parent))
    s = os.lstat(ref)
    require(stat.S_ISREG(s.st_mode) and s.st_nlink == 1)
    if os.name == 'nt':
        require(bool(getattr(s, 'st_file_attributes', 0) & 1))
    else:
        require(not (s.st_mode & 0o222))
        for p in (work.parent, work):
            s = p.stat()
            require(s.st_uid == os.getuid() and not (s.st_mode & 0o077))
    for suffix in ('-wal', '-shm', '-journal'):
        require(not os.path.lexists(str(ref) + suffix))
    for key in ('TEMP', 'TMP', 'SQLITE_TMPDIR'):
        require(key in os.environ and chain(os.environ[key]) == work)
    return work, ref


def connect(path, readonly=False):
    db = sqlite3.connect(path.as_uri() + '?mode=ro&immutable=1', uri=True) if readonly else sqlite3.connect(str(path))
    connections.append(db)
    db.execute('PRAGMA temp_store=MEMORY')
    if readonly:
        db.execute('PRAGMA query_only=ON')
    return db


def fresh_copy(source, work, arm):
    require(arm in ('A', 'I', 'C', 'M', 'Z', 'X', 'H', 'S', 'E'))
    path = chain(work) / (arm + '.db')
    require(all(not os.path.lexists(str(path) + s) for s in ('-wal', '-shm', '-journal')))
    fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
    os.close(fd)
    db = connect(path)
    source.backup(db)
    require(db.execute('PRAGMA journal_mode=DELETE').fetchone()[0].lower() == 'delete')
    return db


def vacuum_files(db, work, arm):
    start = time.perf_counter()
    db.execute('VACUUM')
    seconds = time.perf_counter() - start
    check(db)
    files = {}
    for suffix in ('', '-wal', '-shm', '-journal'):
        path = work / (arm + '.db' + suffix)
        files[suffix or 'main'] = path.stat().st_size if path.exists() else 0
    return files, seconds


def close(db):
    db.close()
    connections.remove(db)


def check(db):
    require(db.execute('PRAGMA integrity_check').fetchall() == [('ok',)])
    require(db.execute('PRAGMA foreign_key_check').fetchone() is None)
    for table in ('history_fts', 'favorites_fts'):
        db.execute(f"INSERT INTO {table}({table},rank) VALUES('integrity-check',1)")
    db.commit()


def keys(db):
    return db.execute("SELECT id FROM history_items WHERE item_kind='text' AND typeof(text_content)='text' ORDER BY id")


def grams(db, rowid):
    # blobopen streams SQLite's stored UTF-16LE bytes, including embedded NUL.
    decoder = codecs.getincrementaldecoder('utf-16le')('surrogatepass')
    seen, tail = set(), ''
    with db.blobopen('history_items', 'text_content', rowid, readonly=True) as blob:
        while True:
            raw = blob.read(65536)
            text = decoder.decode(raw, final=not raw)
            for char in text:
                n = ord(char)
                if n == 0:
                    return seen
                if 65 <= n <= 90:
                    n += 32
                if 97 <= n <= 122 or 48 <= n <= 57:
                    tail = (tail + chr(n))[-3:]
                    if len(tail) == 3:
                        seen.add(tail)
                else:
                    tail = ''
            if not raw:
                return seen


def build_index(db, *, fixed_slots=None, defer_over_bytes=None):
    start = time.perf_counter()
    if fixed_slots is None:
        freq = {}
        for doc_number, (key,) in enumerate(keys(db), 1):
            if doc_number % 4096 == 0:
                emit('build_progress', phase='frequency', documents=doc_number)
            for gram in grams(db, key):
                freq[gram] = freq.get(gram, 0) + 1
        selected = sorted(freq, key=lambda x: (-freq[x], x))[:512]
    else:
        # Identical raw derivatives use I's fixed dictionary. Do not scan B's
        # long documents for frequencies or doc bits ahead of the fused writer.
        selected = sorted(fixed_slots, key=fixed_slots.__getitem__)
    slots = {word: i for i, word in enumerate(selected)}
    # df is only used when selecting this fixed dictionary, never advertised as a live counter.
    db.execute('CREATE TABLE trial_dictionary(slot INTEGER PRIMARY KEY, gram TEXT NOT NULL UNIQUE)')
    db.executemany('INSERT INTO trial_dictionary VALUES(?,?)', ((i, x) for i, x in enumerate(selected)))
    db.execute('CREATE TABLE trial_bitmap(doc INTEGER PRIMARY KEY, bits BLOB NOT NULL CHECK(length(bits)=64))')
    # The fixed reference is UTF-16LE. Leave qualifying B rows absent until J
    # itself populates both tables; a missing J write cannot inherit correct bits.
    documents = (keys(db) if defer_over_bytes is None else db.execute(
        "SELECT id FROM history_items WHERE item_kind='text' AND typeof(text_content)='text' "
        "AND length(CAST(text_content AS BLOB))<=? ORDER BY id", (defer_over_bytes,)))
    for (key,) in documents:
        bits = bytearray(64)
        for word in grams(db, key):
            pos = slots.get(word)
            if pos is not None:
                bits[pos // 8] |= 1 << (pos % 8)
        db.execute('INSERT INTO trial_bitmap VALUES(?,?)', (key, bits))
        # No document content or row identifiers are emitted.
    db.commit()
    return slots, time.perf_counter() - start


def compress(db):
    start = time.perf_counter()
    changed = 0
    for table in ('history_items', 'favorites'):
        db.execute(f'ALTER TABLE {table} ADD COLUMN text_z BLOB')
        # One body at a time; no corpus-sized list or huge batch of long bodies.
        cursor = db.execute(f"SELECT rowid, CAST(text_content AS BLOB) FROM {table} WHERE item_kind='text' AND typeof(text_content)='text' ORDER BY rowid")
        for key, raw in cursor:
            packed = zlib.compress(raw, 6)
            if len(packed) < len(raw):
                db.execute(f'UPDATE {table} SET text_content=NULL,text_z=? WHERE rowid=?', (packed, key))
                changed += 1
    db.commit()
    return changed, time.perf_counter() - start


def verify_rows(a, b, compressed):
    for table in ('history_items', 'favorites'):
        ca = a.execute(f'SELECT id,rowid,CAST(text_content AS BLOB) FROM {table} ORDER BY id')
        cb = b.execute(f"SELECT id,rowid,CAST(text_content AS BLOB),{'text_z' if compressed else 'NULL'} FROM {table} ORDER BY id")
        while True:
            x, y = ca.fetchone(), cb.fetchone()
            require((x is None) == (y is None))
            if x is None:
                break
            require(x[:2] == y[:2])
            if y[3] is not None:
                require(y[2] is None)
                value = zlib.decompress(y[3])
            else:
                value = y[2]
            require(x[2] == value)


def body(variant):
    return "CASE WHEN text_z IS NULL THEN text_content ELSE inflate_text(text_z) END" if variant == 'B' else 'text_content'


def selected_slots(word, slots, intersect):
    # Only literal trigrams may be required. Never interpret wildcard characters as literal bytes.
    if not word.isascii() or not word.isalnum() or len(word) < 3:
        return ()
    grams = (word[i:i+3].lower() for i in range(len(word)-2 if intersect else 1))
    return tuple(dict.fromkeys(slots[g] for g in grams if g in slots))


def all_bits(required):
    masks = {}  # One comparison per occupied nibble, in query order.
    for slot in required:
        require(type(slot) is int and 0 <= slot < 512)
        key = (slot // 8 + 1, 2 if slot % 8 < 4 else 1)
        masks[key] = masks.get(key, 0) | (1 << (slot % 4))
    return ' AND '.join(f"((instr('0123456789ABCDEF',substr(hex(substr(bits,{byte},1)),{nibble},1))-1)&{mask})={mask}"
                        for (byte, nibble), mask in masks.items())


PREVIEW_INPUT = 4096


def preview512(blob, partial=False):
    # A Unicode scalar takes at most four UTF-16 bytes. Do not finalize a cut surrogate pair.
    stream = zlib.decompressobj()
    raw = stream.decompress(blob, 512 * 4)
    text = codecs.getincrementaldecoder('utf-16le')('strict').decode(raw, final=stream.eof)
    if len(text) >= 512 or stream.eof:
        return text[:512], len(raw)
    if partial and len(blob) == PREVIEW_INPUT:
        return None, len(raw)  # A valid stream can start with many empty deflate blocks.
    raise ValueError('incomplete preview stream')


def sql(variant, word, slot, mode, restrict=False, split_projection=False, preview=None, matcher=None, long_blocks=False, extra=False):
    # R and D replace only the compressed predicate; projection/FTS/path expressions stay native.
    text = body('B' if variant in ('R', 'D') else variant)
    predicate = text
    if variant in ('R', 'D'):
        predicate = text.replace('inflate_text(text_z)', 'CAST(inflate_raw(text_z) AS TEXT)' if variant == 'R' else 'd(id,text_z)')
    verify = f"COALESCE({predicate},'') LIKE ?"
    if matcher is not None:
        require(variant == 'B' and matcher in ('whole_match', 'stream_match') and
                word.isascii() and word.isalnum() and 0 < len(word) <= 64)
        # The only interpolated literal is restricted above. Raw rows retain SQLite semantics.
        verify = f"CASE WHEN text_z IS NULL THEN COALESCE(text_content,'') LIKE ? ELSE {matcher}(text_z,'{word}') END"
    # Indexed documents are exact for three ASCII alphanumeric characters;
    # unusual non-text SQLite values retain the original LIKE fallback.
    required = (slot,) if isinstance(slot, int) else slot
    if long_blocks and (required or extra) and 3 < len(word) <= 64 and word.isascii() and word.isalnum():
        if extra:
            require(variant == 'B' and matcher is None)
            # Nest inside the P32 CASE. Missing extra rows and raw bodies retain native LIKE.
            keep = ('CASE WHEN text_z IS NULL THEN 1 ELSE COALESCE('
                    '(SELECT extra_possible(bits) FROM extra WHERE doc=history_items.id),1) END')
            verify = f'CASE WHEN {keep} THEN {verify} ELSE 0 END'
        if required:  # The independent extra summary still works without a selected dictionary trigram.
            verify = ("CASE WHEN long_possible((SELECT masks FROM trial_long_blocks WHERE doc=history_items.id)) "
                      f"THEN {verify} ELSE 0 END")
    if variant != 'A' and required:
        test = all_bits(required)
        positive = f'id IN (SELECT doc FROM trial_bitmap WHERE {test})'
        outside = 'id NOT IN (SELECT doc FROM trial_bitmap)'
        literal = (f"({positive} OR ({outside} AND {verify}))" if len(word) == 3 else
                   f"(({positive} OR {outside}) AND {verify})")
    else:
        literal = verify
    where = (" FROM history_items WHERE (item_kind='text' AND (id IN "
             "(SELECT rowid FROM history_fts WHERE history_fts MATCH ?) OR " + literal + ")) OR "
             "image_rel_path LIKE ? OR thumb_rel_path LIKE ?")
    if restrict:
        where = ' FROM history_items WHERE id=? AND (' + where.split(' WHERE ', 1)[1] + ')'
    if mode == 'count':
        select = 'SELECT count(*)'
    elif mode == 'ids':
        select = 'SELECT id'
    else:
        if split_projection:
            text = text.replace('inflate_text(', 'project_text(')
        if preview and variant in ('B', 'R', 'D'):
            decode = 'prefix_text(text_z)' if preview == 'bounded' else f'coalesce(try_prefix(substr(text_z,1,{PREVIEW_INPUT})),prefix_text(text_z))'
            text = f'CASE WHEN text_z IS NULL THEN text_content ELSE {decode} END'
        select = ("SELECT id,item_kind,image_rel_path,thumb_rel_path,source_app,dedup_key,search_terms,"
                  "is_pinned,paste_count,order_rank,created_at,updated_at,imported_legacy_id,imported_legacy_uuid,"
                  f"substr(COALESCE({text},''),1,512)")
    order = '' if mode == 'count' else (' ORDER BY id' if mode == 'ids' else ' ORDER BY is_pinned DESC,order_rank DESC,updated_at DESC,id DESC LIMIT 50')
    return select + where + order


def args(word, key=None):
    p = '%' + word + '%'
    return (() if key is None else (key,)) + (word + '*', p, p, p)


def update_bitmap(db, key, slots):
    db.execute('DELETE FROM trial_bitmap WHERE doc=?', (key,))
    if db.execute("SELECT 1 FROM history_items WHERE id=? AND item_kind='text' AND typeof(text_content)='text'", (key,)).fetchone():
        bits = bytearray(64)
        for word in grams(db, key):
            pos = slots.get(word)
            if pos is not None:
                bits[pos // 8] |= 1 << (pos % 8)
        db.execute('INSERT INTO trial_bitmap VALUES(?,?)', (key, bits))


def fused_update(db, key, slots, blocks, *, threshold=1048576):
    masks = blocks['update'](db, key, slots, unique=True, threshold=threshold)
    if masks is None:
        update_bitmap(db, key, slots)  # Includes clearing a deleted/non-text row.
    else:
        db.execute('INSERT OR REPLACE INTO trial_bitmap(doc,bits) VALUES(?,?)',
                   (key, blocks['document_mask'](masks)))


def write_texts(size):
    return tuple((unit * (size // len(unit) + 1))[:size]
                 for unit in ('con fixed 123 ', 'xyz fixed 789 '))


def summary_oracle(text, slots, blocks, *, threshold=1048576):
    if text is None:
        return None, None
    visible = text.partition('\0')[0].translate(ASCII_FOLD)
    bits = bytearray(64)
    for gram, pos in slots.items():
        if gram in visible:
            bits[pos // 8] |= 1 << (pos % 8)
    masks = None
    if len(text.encode('utf-16le', 'surrogatepass')) > threshold:
        dense = blocks['block_masks'](text, slots)
        masks = b''.join(dict.fromkeys(dense[n:n+64] for n in range(0, len(dense), 64)))
    return bytes(bits), masks


def verify_maintenance(db, key, expected):
    for query, value in zip(('SELECT bits FROM trial_bitmap WHERE doc=?',
                             'SELECT masks FROM trial_long_blocks WHERE doc=?'), expected):
        require(db.execute(query, (key,)).fetchone() == (None if value is None else (value,)))


def writes(db, variant, slots, block_update=None, sizes=(32, 16384), *, fused=False, expected=None, post_commit=None,
           packer=None, raw_bytes=False, store_frame=None, adapt_sql=None):
    adapt = adapt_sql or (lambda stmt: stmt)
    result = []
    # Exercise insert, replacement removing the original hit, and deletion.
    for size in sizes:
        first, second = write_texts(size)
        times, stages = [], {}
        for action in ('insert', 'update', 'delete'):
            start = time.perf_counter_ns()
            db.execute('BEGIN')
            if action == 'insert':
                key = db.execute("INSERT INTO history_items(item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) VALUES('text',?,'trial','trial',0,0,0)", (first,)).lastrowid
            elif action == 'update':
                reset = ',text_z=NULL' if variant == 'B' else ''
                if raw_bytes:
                    reset += ',text_raw_bytes=NULL'
                db.execute(f'UPDATE history_items SET text_content=?{reset} WHERE id=?', (second, key))
            else:
                require(db.execute('DELETE FROM history_items WHERE id=?', (key,)).rowcount == 1)
            base_end = time.perf_counter_ns()
            doc_end = base_end
            if variant != 'A' and not fused:
                update_bitmap(db, key, slots)
                doc_end = time.perf_counter_ns()
            if block_update:
                block_update(db, key, slots)
            index_end = time.perf_counter_ns()
            if variant == 'B' and action != 'delete':
                text = first if action == 'insert' else second
                raw = text.encode('utf-16le')
                packed = zlib.compress(raw, 6) if packer is None else packer(raw)
                if store_frame is not None:
                    store_frame(db, key, len(raw), packed)
                elif len(packed) < len(raw):
                    if raw_bytes:
                        db.execute('UPDATE history_items SET text_content=NULL,text_z=?,text_raw_bytes=? WHERE id=?',
                                   (packed, len(raw), key))
                    else:
                        db.execute('UPDATE history_items SET text_content=NULL,text_z=? WHERE id=?', (packed, key))
            compression_end = time.perf_counter_ns()
            db.commit()
            end = time.perf_counter_ns()
            times.append((end - start) / 1e6)
            stages[action] = dict(base_sql_begin_fts=(base_end-start)/1e6,
                                  doc_bitmap=(doc_end-base_end)/1e6,
                                  block_or_combined=(index_end-doc_end)/1e6,
                                  compression_sql=(compression_end-index_end)/1e6,
                                  commit=(end-compression_end)/1e6)
            if expected is not None:
                verify_maintenance(db, key, expected[size, action])
            if post_commit is not None:
                post_commit(db, key, size, action)
            fts_hit = db.execute("SELECT count(*) FROM history_fts WHERE history_fts MATCH 'trial*' AND rowid=?", (key,)).fetchone()[0]
            require(fts_hit == int(action != 'delete'))
            for word, expected_hit in (('con', action == 'insert'), ('xyz', action == 'update')):
                # Compare with the independent native LIKE oracle, including after delete.
                actual = db.execute(adapt(sql(variant, word, slots.get(word), 'count', True)), args(word, key)).fetchone()[0]
                oracle = db.execute(adapt(f"SELECT count(*) FROM history_items WHERE id=? AND COALESCE({body(variant)},'') LIKE ?"), (key, '%' + word + '%')).fetchone()[0]
                require(actual == oracle == int(expected_hit))
            if variant != 'A' and action == 'delete':
                require(db.execute('SELECT count(*) FROM trial_bitmap WHERE doc=?', (key,)).fetchone()[0] == 0)
        result.append({'size_chars': size, 'insert_update_delete_ms': times, 'stages_ms': stages})
    return result


LENGTH_LIMITS = (4096, 16384, 65536, 262144, 1048576)
BLOCK_CHARS = (256, 4096)
ASCII_FOLD = str.maketrans('ABCDEFGHIJKLMNOPQRSTUVWXYZ', 'abcdefghijklmnopqrstuvwxyz')


def block_possible(visible, grams, step):
    # All fixed dictionary slots of the query must coexist in one overlapping window.
    # Runtime fallback for unsupported queries/rows would be native LIKE, not exclusion.
    if not grams:
        return True
    for start in range(0, len(visible), step):
        window = visible[start:start + step + 63]
        if all(g in window for g in grams):
            return True
    return False


def diagnose(b, word, slots, oracle, normal_decoder, long_blocks=False):
    required = selected_slots(word, slots, True)
    grams = tuple(g for g, slot in slots.items() if slot in required)
    rows = [[0] * 6 for _ in range(len(LENGTH_LIMITS) + 1)]
    def observe(blob):
        raw = zlib.decompress(blob)
        text = raw.decode('utf-16le')
        hit, = b.execute('SELECT ? LIKE ?', (text, '%' + word + '%')).fetchone()
        n = len(raw)
        row = rows[sum(n > limit for limit in LENGTH_LIMITS)]
        row[2*hit] += 1
        row[2*hit+1] += n
        visible = text.partition('\0')[0].translate(ASCII_FOLD)
        for j, step in enumerate(BLOCK_CHARS):
            if not block_possible(visible, grams, step):
                require(not hit)
                row[4+j] += n
        return text
    b.create_function('inflate_text', 1, observe, deterministic=True)
    try:
        result = b.execute(sql('B', word, required, 'count', long_blocks=long_blocks), args(word)).fetchone()[0]
        require(result == oracle)
    finally:
        b.create_function('inflate_text', 1, normal_decoder, deterministic=True)
    return rows


P29_MAIN = {'A': 213266432, 'I': 218591232, 'B': 154124288}
# [negative calls, negative decoded bytes, positive calls, positive decoded bytes]
P28_SIDES = {
    'connect': ((111, 17129698, 41, 397610), (105, 6887234, 41, 397610)),
    'connection': ((96, 17244944, 13, 152768), (90, 7002480, 13, 152768)),
}


def main():
    enter('preflight')
    work, ref = preflight()
    source = connect(ref, True)
    require(source.execute('PRAGMA integrity_check').fetchall() == [('ok',)])
    require(source.execute('PRAGMA encoding').fetchone()[0].lower() == 'utf-16le')
    enter('copies')
    dbs = {arm: fresh_copy(source, work, arm) for arm in 'AIC'}
    close(source)
    a = dbs['A']
    for variant, db in dbs.items():
        check(db)
        if variant != 'A':
            verify_rows(a, db, False)
    enter('build')
    import runpy
    blocks = runpy.run_path(str(Path(__file__).with_name('space_long_blocks.py')))
    trial = runpy.run_path(str(Path(__file__).with_name('space_gram_diagnostic.py')))
    native = runpy.run_path(str(Path(__file__).with_name('space_native_alloc_trial.py')))
    layout = runpy.run_path(str(Path(__file__).with_name('space_native_layout_trial.py')))
    driver = sys.modules[__name__]
    slots = trial['build'](dbs, blocks, driver)
    index_i, _ = build_index(dbs['I'], fixed_slots=slots)
    require(index_i == slots)
    blocks['build'](dbs['I'], slots, unique=True, threshold=262144)
    for table, fields in (('trial_dictionary','slot,gram'),('trial_bitmap','doc,bits'),('trial_long_blocks','doc,masks')):
        stmt = f'SELECT {fields} FROM {table} ORDER BY 1'
        for left, right in itertools.zip_longest(dbs['I'].execute(stmt),dbs['C'].execute(stmt)):
            require(left == right)
    enter('p40_derivatives')
    codec = native['Zstd']()
    require(codec.digest == '8c973bc89a330f31ea758cdad49b413a473188869ea6a060981ff414acb54403')
    body_sizes = native['build'](dbs, work, codec, driver, arms='Z')
    moved = layout['build'](dbs, work, driver)
    enter('vacuum')
    sizes, vacuum = {}, {}
    for variant, db in dbs.items():
        enter('vacuum_' + variant)
        sizes[variant], vacuum[variant] = vacuum_files(db, work, variant)
    emit('p40_files', bytes=sizes, vacuum_seconds=vacuum,
         includes='database and existing SQLite sidecars, excludes external images')
    require([sizes[k]['main'] for k in 'AICZ'] == [213266432,219168768,154701824,153899008])
    require(not any(s[k] for s in sizes.values() for k in ('-wal', '-shm', '-journal')))
    enter('p40_verify_before')
    baseline = layout['verify'](dbs, moved, codec, native, final=False)
    for db in list(dbs.values()):
        close(db)
    layout['clean_sidecars'](work)
    layout['measure'](work, slots, body_sizes, driver, native)
    layout['clean_sidecars'](work)
    enter('p40_write_maintenance')
    dbs = {}
    for arm in 'AICZSE':
        path = chain(work / (arm+'.db'))
        info = path.stat()
        require(path.parent == work and stat.S_ISREG(info.st_mode) and info.st_nlink == 1)
        dbs[arm] = connect(path, readonly=arm in 'AIC')
    layout['maintenance'](dbs, slots, blocks, codec, driver)
    enter('p40_verify_after')
    for arm in 'ZSE':
        check(dbs[arm])
    require(layout['verify'](dbs, moved, codec, native, final=True) == baseline)
    for db in list(dbs.values()):
        close(db)
    layout['clean_sidecars'](work)
    emit('p40_verified', moved_rows=len(moved), body=True, indexes=True, maintenance=True, sidecars=True)
    emit('complete', verified=True)


if __name__ == '__main__':
    try:
        main()
    except BaseException as exc:
        frames = traceback.extract_tb(exc.__traceback__)
        # Point to the failed control, not the generic assertion; only fixed module labels escape.
        frame = frames[-2] if len(frames) > 1 and frames[-1].name in ('require', 'check') else frames[-1]
        module = {'space_count_profile.py':'profile', 'space_threshold_trial.py':'threshold',
                  'space_gram_diagnostic.py':'grams', 'space_gram_positive_audit.py':'positive_audit',
                  'space_partition_trial.py':'partition', 'space_partition_codec.py':'codec', 'space_sparse_windows.py':'windows',
                  'space_index_disk_trial.py':'driver', 'space_native_alloc_trial.py':'native_alloc',
                  'space_native_layout_trial.py':'native_layout', 'space_long_blocks.py':'blocks'}.get(Path(frame.filename).name, 'other')
        emit('error', stage=stage, module=module, line=frame.lineno)
        sys.exit(1)
    finally:
        for db in connections[:]:
            try:
                db.close()
            except Exception:
                pass
