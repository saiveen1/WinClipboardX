"""P40 physical layout / P41 native literal count. Only session-owned derivatives are writable."""
import ctypes as ct
from functools import partial
from hashlib import sha256
from itertools import permutations, zip_longest
import math
import os

ARMS = 'IZSE'
LIMIT = 262144
SIDE_TABLE = 'CREATE TABLE p40_bodies(doc INTEGER PRIMARY KEY REFERENCES history_items(id) ON DELETE CASCADE, frame BLOB NOT NULL)'
FRAME = {'S': 'CASE WHEN length(text_z)=0 THEN (SELECT frame FROM p40_bodies WHERE doc=history_items.id) ELSE text_z END',
         'E': "CASE WHEN typeof(text_z)='integer' THEN text_content ELSE text_z END"}
BODY_TABLES = ('history_items', 'favorites')
INDEX_TABLES = {'trial_bitmap', 'trial_dictionary', 'trial_long_blocks'}
WORDS = {'connect': 185, 'function': 121, 'return': 193}


def require(ok):
    if not ok:
        raise ValueError('layout check')


def enable_fk(db):
    require(not db.in_transaction)
    db.execute('PRAGMA foreign_keys=ON')
    require(db.execute('PRAGMA foreign_keys').fetchone() == (1,))


def eligible(a, z):
    raw = a.execute("SELECT id FROM history_items WHERE item_kind='text' AND typeof(text_content)='text' "
                    'AND length(CAST(text_content AS BLOB))>? ORDER BY id', (LIMIT,))
    return tuple(k for k, in raw if z.execute("SELECT 1 FROM history_items WHERE id=? AND text_content IS NULL "
                                              "AND typeof(text_z)='blob' AND length(text_z)>0", (k,)).fetchone())


def migrate(db, arm, keys):
    require(arm in FRAME)
    enable_fk(db)
    with db:
        db.execute('BEGIN')
        if arm == 'S':
            db.execute(SIDE_TABLE)
        for key in keys:
            if arm == 'S':
                require(db.execute('INSERT INTO p40_bodies SELECT id,text_z FROM history_items WHERE id=?', (key,)).rowcount == 1)
                change = 'text_z=zeroblob(0)'
            else:
                change = 'text_content=text_z,text_z=1'
            require(db.execute(f"UPDATE history_items SET {change} WHERE id=? AND text_content IS NULL "
                               "AND typeof(text_z)='blob' AND length(text_z)>0", (key,)).rowcount == 1)


def build(dbs, work, d):
    keys = eligible(dbs['A'], dbs['Z'])
    require(len(keys) == 23)
    for arm in 'SE':
        d.enter('p40_build_' + arm)
        db = dbs[arm] = d.fresh_copy(dbs['Z'], work, arm)
        migrate(db, arm, keys)
    raw_bytes = sum(dbs['A'].execute('SELECT length(CAST(text_content AS BLOB)) FROM history_items WHERE id=?',(k,)).fetchone()[0] for k in keys)
    frame_bytes = sum(dbs['Z'].execute('SELECT length(text_z) FROM history_items WHERE id=?',(k,)).fetchone()[0] for k in keys)
    d.emit('p40_build', moved_rows=len(keys), original_bytes=raw_bytes, frame_bytes=frame_bytes)
    return keys


def clean_sidecars(work):
    require(not any(os.path.lexists(work / (arm+'.db'+ext)) for arm in 'AICZSE' for ext in ('-wal','-shm','-journal')))


def adapt(arm, stmt):
    require(arm in ARMS)
    if arm in FRAME:
        for udf in ('inflate_text', 'prefix_text'):
            stmt = stmt.replace(f'{udf}(text_z)', f'{udf}({FRAME[arm]})')
    return stmt


def p41(stmt, word):
    require(word in WORDS and stmt.startswith('SELECT count(*)'))
    old = f"COALESCE(CASE WHEN text_z IS NULL THEN text_content ELSE inflate_text({FRAME['S']}) END,'') LIKE ?"
    require(stmt.count(old) == 1)
    return stmt.replace(old, f"CASE WHEN text_z IS NULL THEN COALESCE(text_content,'') LIKE ? ELSE z_contains({FRAME['S']}) END")


def quote(name):
    require(name and name.isascii() and name.replace('_', '').isalnum())
    return '"' + name + '"'


def columns(db, table):
    return [r[1] for r in db.execute('PRAGMA table_info('+quote(table)+')')]


def typed(col):
    q = quote(col)
    return f"typeof({q}),CASE typeof({q}) WHEN 'text' THEN CAST({q} AS BLOB) ELSE {q} END"


def rows(db, table, fields=None):
    # FTS shadow tables can be WITHOUT ROWID; compare their declared primary keys instead.
    info = db.execute('PRAGMA table_info('+quote(table)+')').fetchall()
    is_wr = db.execute('SELECT wr FROM pragma_table_list WHERE schema=\'main\' AND name=?', (table,)).fetchone()[0]
    order = ','.join(quote(r[1]) for r in sorted(info, key=lambda r: r[5]) if r[5]) if is_wr else 'rowid'
    fields = fields or ','.join(typed(r[1]) for r in info)
    return db.execute(f'SELECT {order},{fields} FROM {quote(table)} ORDER BY {order}')


def same(left, right):
    for a, b in zip_longest(left, right):
        require(a is not None and a == b)


def catalog(db):
    return {(kind, name): (tbl, sql) for kind, name, tbl, sql in db.execute('SELECT type,name,tbl_name,sql FROM sqlite_schema')}


def layout_rows(z, db, arm, moved):
    """Every original field and frame has the exact Z bytes and storage class, including unusual raw values."""
    require(arm in FRAME)
    meta = [typed(c) for c in columns(z, 'history_items') if c not in ('text_content', 'text_z')]
    fields = ','.join(meta + [typed('text_content'), typed('text_z')])
    side = 'SELECT doc,typeof(frame),frame FROM p40_bodies ORDER BY doc'
    external = iter(db.execute(side)) if arm == 'S' else iter(())
    seen = set()
    for left, right in zip_longest(rows(z, 'history_items', fields), rows(db, 'history_items', fields)):
        require(left is not None and right is not None)
        key = left[0]
        if key not in moved:
            require(left == right)
            continue
        seen.add(key)
        require(left[:-4] == right[:-4] and left[-4:-1] == ('null', None, 'blob') and left[-1])
        if arm == 'S':
            require(right[-4:] == ('null', None, 'blob', b'') and next(external, None) == (key, 'blob', left[-1]))
        else:
            require(right[-4:] == ('blob', left[-1], 'integer', 1))
    require(seen == set(moved) and next(external, None) is None)
    same(rows(z, 'favorites'), rows(db, 'favorites'))


def verify(dbs, moved, codec, native, *, final):
    a, i, c, z = [dbs[arm] for arm in 'AICZ']
    require(eligible(a, z) == moved)
    base, indexed, packed = map(catalog, (a, i, z))
    require({k:v for k,v in indexed.items() if v[0] not in INDEX_TABLES} == base)
    require(catalog(c) == packed and set(packed) == set(indexed))
    for k, v in indexed.items():
        if k[0] == 'table' and k[1] in BODY_TABLES:
            require(list(z.execute('PRAGMA table_info('+k[1]+')'))[:-1] == list(a.execute('PRAGMA table_info('+k[1]+')')))
            require(columns(z,k[1]) == columns(a,k[1])+['text_z'])
        else:
            require(packed[k] == v)
    for arm in 'SE':
        schema = catalog(dbs[arm])
        if arm == 'S':
            require(schema.pop(('table','p40_bodies')) == ('p40_bodies', SIDE_TABLE))
        require(schema == packed)
        layout_rows(z, dbs[arm], arm, set(moved))
    if not final:  # A/I/C reopen immutable; only Z/S/E can have changed after native reads.
        native['verify'](a, c, 'C', codec)
        for table in BODY_TABLES:
            same(rows(a, table), rows(i, table))
    native['verify'](a, z, 'Z', codec)
    for (kind, table) in packed:
        if kind != 'table' or table in BODY_TABLES:
            continue
        source = i if table in INDEX_TABLES else a
        # A committed insert/delete may change FTS segment structure, not FTS contents.
        # Compare post-write history shadow bytes among the identically exercised arms;
        # logical FTS rows still match A and rank=1 integrity recomputes the index.
        shadow = final and table.startswith('history_fts_')
        for arm in ('ZSE' if final else 'ICZSE'):
            db = dbs[arm]
            oracle = z if shadow and arm in 'ZSE' else source
            if db is not oracle:
                same(rows(oracle, table), rows(db, table))
    # Guard against a valid but newly packed/re-encoded Z row after writes. This fingerprint
    # stays in memory and never appears in reports. Original uncompressed bytes are checked above.
    digest = sha256()
    count = 0
    for table in BODY_TABLES:
        for key, frame in z.execute(f'SELECT rowid,text_z FROM {table} WHERE text_z IS NOT NULL ORDER BY rowid'):
            digest.update(table.encode()+key.to_bytes(8, 'little', signed=True)+len(frame).to_bytes(8,'little'))
            digest.update(frame)
            count += 1
    require(count == 8016)
    return digest.digest()


def measure(work, slots, sizes, d, native):
    lib, digest = native['library']()
    signature = native['signature']
    i, w = ct.c_int, ct.c_wchar_p
    dp, kp = ct.POINTER(ct.c_double), ct.POINTER(ct.c_longlong)
    signature(lib.p40_open, i, w)
    signature(lib.p40_body, i, i, i, i, dp, kp)
    signature(lib.p40_query, i, i, i, w, w, w, w, dp, kp)
    def check(rc, op):
        if rc:
            d.emit('p40_failure', operation=op, code=rc)
            raise ValueError('native check')
    def body(arm, n, profile):
        metrics, units = (ct.c_double*6)(), ct.c_longlong()
        check(lib.p40_body(ARMS.index(arm), n, int(profile), metrics, ct.byref(units)), 'body')
        require(units.value == sizes[n] and sizes[n] > LIMIT and not sizes[n] % 2)
        require(all(math.isfinite(x) and x >= 0 for x in metrics))
        if profile:
            require(math.isclose(metrics[0], sum(metrics[1:5]), abs_tol=1e-5) and metrics[5] >= 1)
            return list(metrics)
        require(not any(metrics[1:]))
        return metrics[0]
    check(lib.p38_selftest(), 'selftest')
    orders = native['balanced'](ARMS)
    d.emit('p40_setup', binary_sha256=digest, profile_fields=['total_ms','sqlite_ms','output_ms','codec_ms','remaining_ms','capacity_growths'])
    try:
        check(lib.p40_open(str(work)), 'open')
        for n, case in enumerate(native['CASES']):
            d.enter('p40_body_'+case)
            for arm in ARMS:
                body(arm, n, False)
            for r, order in enumerate(orders, 1):
                samples = {arm: [body(arm,n,False) for _ in range(2)] for arm in order}
                d.emit('p40_round', case=case, order=order, round=r, samples_ms=samples)
        for n, case in enumerate(native['CASES']):
            for r, order in enumerate(orders[:4], 1):
                d.emit('p40_profile', case=case, order=order, round=r, metrics={arm:body(arm,n,True) for arm in order})
        for word, count in WORDS.items():
            d.enter('p40_query_'+word)
            required = d.selected_slots(word, slots, True)
            slot_arg = ','.join(map(str, required))
            for op, mode in enumerate(('count','page')):
                oracle = d.sql('A', word, None, mode)
                stmts = {arm:adapt(arm, d.sql('I' if arm=='I' else 'B',word,required,mode,preview='bounded',long_blocks=True)) for arm in ARMS}
                def query(arm):
                    ms, units = ct.c_double(), ct.c_longlong()
                    check(lib.p40_query((ARMS+'T').index(arm),op,stmts[arm],oracle,word,slot_arg,ct.byref(ms),ct.byref(units)), mode)
                    require(math.isfinite(ms.value) and ms.value >= 0 and units.value == (count if not op else min(count,50)))
                    return ms.value
                for arm in ARMS:
                    query(arm)
                for r, order in enumerate(orders, 1):
                    d.emit('p40_query_round', operation=mode, case=word, order=order, round=r, samples_ms={arm:[query(arm)] for arm in order})
                if not op:
                    stmts['T'] = p41(stmts['S'], word)
                    query('T')
                    for r, perm in enumerate(permutations('IST'),1):
                        order = ''.join(perm)
                        d.emit('p41_round', operation=mode, case=word, order=order, round=r,
                               samples_ms={arm:[query(arm),query(arm)] for arm in order})
    finally:
        lib.p37_close()


def store_frame(db, key, raw_bytes, frame, *, arm):
    """Called after raw replacement/reset, within the writer's transaction. Delete uses FK cascade only."""
    require(arm in 'ZSE' and type(frame) is bytes and frame)
    compressed = len(frame) < raw_bytes
    moved = compressed and raw_bytes > LIMIT
    if arm == 'S' and moved:
        db.execute('INSERT INTO p40_bodies VALUES(?,?) ON CONFLICT(doc) DO UPDATE SET frame=excluded.frame', (key, frame))
        db.execute('UPDATE history_items SET text_content=NULL,text_z=zeroblob(0) WHERE id=?', (key,))
    elif arm == 'E' and moved:
        db.execute('UPDATE history_items SET text_content=?,text_z=1 WHERE id=?', (frame,key))
    else:
        if arm == 'S':
            db.execute('DELETE FROM p40_bodies WHERE doc=?', (key,))
        if compressed:
            db.execute('UPDATE history_items SET text_content=NULL,text_z=? WHERE id=?', (frame,key))


def maintenance(dbs, slots, blocks, codec, d):
    size = 262144
    texts = dict(zip(('insert','update','delete'), (*d.write_texts(size), None)))
    raw = {action:t.encode('utf-16le') for action,t in texts.items() if t is not None}
    frames = {action:codec.pack(v) for action,v in raw.items()}
    expected = {(size, action):d.summary_oracle(t, slots, blocks, threshold=LIMIT) for action,t in texts.items()}
    writer = partial(d.fused_update, blocks=blocks, threshold=LIMIT)
    for arm in 'ZSE':
        enable_fk(dbs[arm])
        dbs[arm].create_function('inflate_text',1,lambda b:codec.unpack(b,2*size).decode('utf-16le'), deterministic=True)
    for r, perm in enumerate(permutations('ZSE'), 1):
        order = ''.join(perm)
        for arm in order:
            db = dbs[arm]
            seq_sql = "SELECT rowid,seq FROM sqlite_sequence WHERE name='history_items'"
            has_seq = db.execute("SELECT 1 FROM sqlite_schema WHERE name='sqlite_sequence'").fetchone()
            before = db.execute(seq_sql).fetchall() if has_seq else []
            require(len(before) <= 1)
            def verified(conn, key, _, action):
                row = conn.execute('SELECT typeof(text_content),text_content,typeof(text_z),text_z FROM history_items WHERE id=?',(key,)).fetchone()
                side = conn.execute('SELECT frame FROM p40_bodies WHERE doc=?',(key,)).fetchone() if arm == 'S' else None
                if action == 'delete':
                    require(row is None and side is None)
                else:
                    f = frames[action]
                    require(codec.unpack(f,len(raw[action])) == raw[action])
                    require(row == {'Z':('null',None,'blob',f),'S':('null',None,'blob',b''),'E':('blob',f,'integer',1)}[arm])
                    require(side == ((f,) if arm=='S' else None))
            result, = d.writes(db, 'B', slots, writer, (size,), fused=True, expected=expected, post_commit=verified,
                               packer=codec.pack, store_frame=partial(store_frame, arm=arm), adapt_sql=partial(adapt, arm))
            if has_seq:
                with db:
                    if before:
                        db.execute("UPDATE sqlite_sequence SET seq=? WHERE name='history_items'", (before[0][1],))
                    else:
                        db.execute("DELETE FROM sqlite_sequence WHERE name='history_items'")
                require(db.execute(seq_sql).fetchall() == before)
            d.emit('p40_write', round=r, order=order, arm=arm, insert_update_delete_ms=result['insert_update_delete_ms'], stages_ms=result['stages_ms'])
