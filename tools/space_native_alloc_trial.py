"""P38/P39: disposable derivatives and serial, aggregate-only native measurements."""
import ctypes as ct
from functools import partial
from hashlib import sha256
from itertools import permutations, zip_longest
import math
import os
from pathlib import Path
import time
import zlib

RELEASE = Path(__file__).resolve().parents[1] / 'out/build/local/release'
SAFE_LOAD = 0x100 | 0x800  # LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | SYSTEM32
TABLES = ('history_items', 'favorites')
ARMS = 'ICMZG'
CASES = ('small', 'middle', 'large')
COUNTS = {'connect': 185, 'function': 121, 'return': 193}
THRESHOLD = 262144


def require(ok):
    if not ok:
        raise ValueError('trial check')  # Never render arguments, SQL, data or paths.


def signature(fn, result, *args):
    fn.restype, fn.argtypes = result, list(args)
    return fn


class Zstd:
    """One-shot level-3 standard frames, including checksum and pledged source size."""
    def __init__(self):
        path = RELEASE / 'libzstd.dll'
        self.digest = sha256(path.read_bytes()).hexdigest()
        z = self.lib = ct.CDLL(str(path), winmode=SAFE_LOAD)
        p, n, i = ct.c_void_p, ct.c_size_t, ct.c_int
        signature(z.ZSTD_createCCtx, p)
        signature(z.ZSTD_freeCCtx, n, p)
        signature(z.ZSTD_CCtx_setParameter, n, p, i, i)
        signature(z.ZSTD_compressBound, n, n)
        signature(z.ZSTD_compress2, n, p, p, n, p, n)
        signature(z.ZSTD_getFrameContentSize, ct.c_ulonglong, p, n)
        signature(z.ZSTD_findFrameCompressedSize, n, p, n)
        signature(z.ZSTD_decompress, n, p, n, p, n)
        signature(z.ZSTD_isError, ct.c_uint, n)

    def checked(self, result):
        require(not self.lib.ZSTD_isError(result))
        return result

    def pack(self, raw):
        z = self.lib
        ctx = z.ZSTD_createCCtx()
        require(ctx)
        try:
            # Stable public ZSTD_c_compressionLevel/contentSizeFlag/checksumFlag.
            for param, value in ((100, 3), (200, 1), (201, 1)):
                self.checked(z.ZSTD_CCtx_setParameter(ctx, param, value))
            cap = self.checked(z.ZSTD_compressBound(len(raw)))
            out = ct.create_string_buffer(cap)
            used = self.checked(z.ZSTD_compress2(ctx, out, cap, raw, len(raw)))
            return out[:used]
        finally:
            self.checked(z.ZSTD_freeCCtx(ctx))

    def unpack(self, frame, expected):
        require(type(expected) is int and expected >= 0 and not expected % 2)
        # Reject skippable/concatenated/trailing frames, missing checksum/size,
        # reserved flags, truncation, size disagreement, and checksum mismatch.
        require(len(frame) >= 6 and frame[:4] == b'\x28\xb5\x2f\xfd' and frame[4] & 0x1c == 4)
        z = self.lib
        require(z.ZSTD_getFrameContentSize(frame, len(frame)) == expected)
        require(self.checked(z.ZSTD_findFrameCompressedSize(frame, len(frame))) == len(frame))
        out = ct.create_string_buffer(expected)
        require(self.checked(z.ZSTD_decompress(out, expected, frame, len(frame))) == expected)
        return out.raw


def inflate(blob):
    stream = zlib.decompressobj()
    raw = stream.decompress(blob)
    require(stream.eof and not stream.unused_data and not stream.unconsumed_tail and len(raw) % 2 == 0)
    return raw


def chosen(a, c, z):
    sizes = a.execute("SELECT id,length(CAST(text_content AS BLOB)) AS n FROM history_items WHERE item_kind='text' "
                      "AND typeof(text_content)='text' AND length(CAST(text_content AS BLOB))>? ORDER BY n,id", (THRESHOLD,))
    stmt = "SELECT typeof(text_z)='blob' AND text_content IS NULL FROM history_items WHERE id=?"
    eligible = [(key, n) for key, n in sizes if c.execute(stmt, (key,)).fetchone() == (1,)]
    require(len(eligible) >= 3)
    selected = [eligible[i] for i in (0, len(eligible)//2, -1)]
    require(all(z.execute(stmt, (key,)).fetchone() == (1,) for key, _ in selected))
    return tuple(n for _, n in selected)  # In-memory ABI check only; never emitted.


def build(dbs, work, codec, d, arms='MZ'):
    require(arms in ('MZ', 'Z'))
    a, c = dbs['A'], dbs['C']
    d.emit('p38_codec', zstd_sha256=codec.digest)
    for arm in arms:
        d.enter('build_' + arm)
        start = time.perf_counter()
        # Start Z from the indexed *plain* derivative: keep unprofitable text in
        # its original SQLite representation, including embedded NUL/BOM values.
        dst = dbs[arm] = d.fresh_copy(c if arm == 'M' else dbs['I'], work, arm)
        compressed = 0
        for table in TABLES:
            if arm == 'M':
                dst.execute(f'ALTER TABLE {table} ADD COLUMN text_raw_bytes INTEGER')
                # Length comes from decoding C, not from A (which is an independent check).
                rows = c.execute(f'SELECT rowid,text_z FROM {table} WHERE text_z IS NOT NULL ORDER BY rowid')
            else:
                dst.execute(f'ALTER TABLE {table} ADD COLUMN text_z BLOB')
                rows = a.execute(f"SELECT rowid,CAST(text_content AS BLOB) FROM {table} "
                                 "WHERE item_kind='text' AND typeof(text_content)='text' ORDER BY rowid")
            for n, (key, blob) in enumerate(rows, 1):
                if arm == 'M':
                    length = len(inflate(blob))
                    require(dst.execute(f'UPDATE {table} SET text_raw_bytes=? WHERE rowid=? AND text_z IS NOT NULL',
                                        (length, key)).rowcount == 1)
                    compressed += 1
                else:
                    frame = codec.pack(blob)
                    if len(frame) < len(blob):
                        require(dst.execute(f'UPDATE {table} SET text_content=NULL,text_z=? WHERE rowid=?',
                                            (frame, key)).rowcount == 1)
                        compressed += 1
                if n % 4096 == 0:
                    d.emit('p38_build_progress', arm=arm, table=table, processed=n)
        dst.commit()
        verify_indexes(dbs['I'], dst)
        d.emit('p38_build', arm=arm, compressed_rows=compressed, seconds=time.perf_counter()-start)
    return chosen(a, c, dbs['Z'])


def verify_indexes(oracle, db):
    for table, cols in (('trial_dictionary', 'slot,gram'), ('trial_bitmap', 'doc,bits'), ('trial_long_blocks', 'doc,masks')):
        sql = f'SELECT {cols} FROM {table} ORDER BY 1'
        for left, right in zip_longest(oracle.execute(sql), db.execute(sql)):
            require(left == right)


def verify(a, db, arm, codec):
    require(arm in ('C', 'M', 'Z'))
    for table in TABLES:
        # Compare every original column, not just keys and output lengths. Text metadata
        # is compared as SQLite bytes to avoid transcoding or truncation at embedded NUL.
        columns = [r[1] for r in a.execute(f'PRAGMA table_info({table})') if r[1] != 'text_content']
        require(all(col.isascii() and col.replace('_', '').isalnum() for col in columns))
        fields = ','.join(f'typeof("{col}"),CASE typeof("{col}") WHEN \'text\' THEN CAST("{col}" AS BLOB) ELSE "{col}" END'
                          for col in columns)
        src = f'SELECT rowid,{fields},typeof(text_content),CAST(text_content AS BLOB)'
        tail = f' FROM {table} ORDER BY rowid'
        length = 'text_raw_bytes' if arm == 'M' else 'NULL'
        for left, right in zip_longest(a.execute(src+tail), db.execute(src+',text_z,'+length+tail)):
            require(left is not None and right is not None and left[:-2] == right[:-4])
            kind, raw = left[-2:]
            storage, value, packed, meta = right[-4:]
            if packed is None:
                require((kind, raw) == (storage, value) and meta is None)
            else:
                require(kind == 'text' and storage == 'null' and value is None and type(packed) is bytes and len(packed) < len(raw))
                if arm == 'M':
                    require(type(meta) is int and meta == len(raw))
                require((codec.unpack(packed, len(raw)) if arm == 'Z' else inflate(packed)) == raw)


def clean_sidecars(work):
    require(not any(os.path.lexists(work / (arm + '.db' + suffix))
                    for arm in 'AICMZ' for suffix in ('-wal', '-shm', '-journal')))


def library():
    path = RELEASE / 'space_native_probe.dll'
    lib = ct.CDLL(str(path), winmode=SAFE_LOAD)
    i, w = ct.c_int, ct.c_wchar_p
    ms, units = ct.POINTER(ct.c_double), ct.POINTER(ct.c_longlong)
    signature(lib.p38_selftest, i)
    signature(lib.p38_open, i, w)
    signature(lib.p37_close, None)
    signature(lib.p38_body, i, i, i, i, ms, units)
    signature(lib.p39_query, i, i, i, w, w, w, w, ms, units)
    return lib, sha256(path.read_bytes()).hexdigest()


def balanced(arms):
    rotations = [arms[i:] + arms[:i] for i in range(len(arms))]
    return rotations + [order[::-1] for order in rotations]


def measure(work, slots, sizes, d):
    lib, digest = library()
    def check(rc, label):
        if rc:
            d.emit('p38_failure', operation=label, code=rc)
            raise ValueError('native probe')
    check(lib.p38_selftest(), 'selftest')
    d.emit('p38_setup', binary_sha256=digest, codec_verified=True,
           profile_fields=['total_ms', 'sqlite_ms', 'output_ms', 'codec_ms', 'remaining_ms', 'capacity_growths'])
    def body(arm, ordinal, profile):
        metrics, units = (ct.c_double * 6)(), ct.c_longlong()
        check(lib.p38_body(ARMS.index(arm), ordinal, int(profile), metrics, ct.byref(units)), 'body')
        require(units.value == sizes[ordinal] and units.value > THRESHOLD and units.value % 2 == 0)
        require(all(math.isfinite(v) and v >= 0 for v in metrics))
        return list(metrics) if profile else metrics[0]
    try:
        check(lib.p38_open(str(work)), 'open')
        for ordinal, case in enumerate(CASES):
            d.enter('native_body_' + case)
            for arm in ARMS:
                body(arm, ordinal, False)
            for n, order in enumerate(balanced(ARMS), 1):
                samples = {arm: [body(arm, ordinal, False)] for arm in order}
                d.emit('p38_round', case=case, round=n, order=order, samples_ms=samples)
        # Diagnostic clocks run separately and never enter main latency samples.
        for ordinal, case in enumerate(CASES):
            for n, order in enumerate((ARMS, ARMS[::-1], ARMS), 1):
                samples = {arm: body(arm, ordinal, True) for arm in order}
                d.emit('p38_profile', case=case, round=n, order=order, metrics=samples)
        for word, count in COUNTS.items():
            d.enter('native_query_' + word)
            required = d.selected_slots(word, slots, True)
            slot_arg = ','.join(map(str, required))
            for op, mode in enumerate(('count', 'page')):
                stmts = {arm: d.sql('I' if arm == 'I' else 'B', word, required, mode, preview='bounded', long_blocks=True)
                         for arm in 'ICZ'}
                oracle = d.sql('A', word, None, mode)
                def query(arm):
                    ms, units = ct.c_double(), ct.c_longlong()
                    check(lib.p39_query(ARMS.index(arm), op, stmts[arm], oracle, word, slot_arg,
                                        ct.byref(ms), ct.byref(units)), mode)
                    require(units.value == (count if not op else min(count, 50)) and math.isfinite(ms.value) and ms.value >= 0)
                    return ms.value
                for arm in 'ICZ':
                    query(arm)
                for n, perm in enumerate(permutations('ICZ'), 1):
                    order = ''.join(perm)
                    samples = {arm: [query(arm), query(arm)] for arm in order}
                    d.emit('p39_round', operation=mode, case=word, round=n, order=order, samples_ms=samples)
        d.emit('p38_native_verified', body=True, queries=True)
    finally:
        lib.p37_close()


def maintenance(dbs, slots, blocks, codec, d):
    size = 262144  # 512 KiB fixed UTF-16LE inputs, identical to P32.
    texts = dict(zip(('insert', 'update', 'delete'), (*d.write_texts(size), None)))
    expected = {(size, action): d.summary_oracle(text, slots, blocks, threshold=THRESHOLD) for action, text in texts.items()}
    writer = partial(d.fused_update, blocks=blocks, threshold=THRESHOLD)
    for n, perm in enumerate(permutations('CMZ'), 1):
        order = ''.join(perm)
        for arm in order:
            db = dbs[arm]
            decode = (lambda packed: codec.unpack(packed, 2*size)) if arm == 'Z' else inflate
            db.create_function('inflate_text', 1, lambda b: decode(b).decode('utf-16le'), deterministic=True)
            # Restore this derivative's pre-run logical sequence outside all clocks.
            has_seq = db.execute("SELECT 1 FROM sqlite_schema WHERE type='table' AND name='sqlite_sequence'").fetchone()
            seq = db.execute("SELECT seq FROM sqlite_sequence WHERE name='history_items'").fetchall() if has_seq else []
            def verified(conn, key, _, action):
                length = 'text_raw_bytes' if arm == 'M' else 'NULL'
                row = conn.execute('SELECT text_content,text_z,'+length+' FROM history_items WHERE id=?', (key,)).fetchone()
                if action == 'delete':
                    require(row is None)
                else:
                    raw = texts[action].encode('utf-16le')
                    require(row is not None and row[0] is None and type(row[1]) is bytes and len(row[1]) < len(raw))
                    require(decode(row[1]) == raw and row[2] == (len(raw) if arm == 'M' else None))
            result, = d.writes(db, 'B', slots, writer, (size,), fused=True, expected=expected, post_commit=verified,
                               packer=codec.pack if arm == 'Z' else None, raw_bytes=arm == 'M')
            if has_seq:
                db.execute("DELETE FROM sqlite_sequence WHERE name='history_items'")
                db.executemany("INSERT INTO sqlite_sequence(name,seq) VALUES('history_items',?)", seq)
                db.commit()
                require(db.execute("SELECT seq FROM sqlite_sequence WHERE name='history_items'").fetchall() == seq)
            d.emit('p39_write', round=n, order=order, arm=arm, insert_update_delete_ms=result['insert_update_delete_ms'],
                   stages_ms=result['stages_ms'])
