"""P31 fixed-reference count controls; per-query scratch truth never leaves memory.

Clean timing: SQL execute through fetchall, no counters or inner clocks. Diagnostic
F/S/O share one prepared statement and d(id,text_z): F returns the real full
string, S inflates and decodes but returns a short native-LIKE token, O returns
that token without inflating. All three receive the BLOB and look up the same
boolean. O is mixed SQL routing, bitmap/block screens, transfers, callback,
lookup and short LIKE, NOT pure filtering. F-S is a handoff/LIKE contrast, not
an isolated LIKE timer. Separate T clocks exclude Python/SQLite bridge work.
"""
from time import perf_counter_ns as clock
import zlib


def check(ok):
    if not ok:
        raise ValueError('count profile control')


def install_raw(db):
    # CAST(BLOB AS TEXT) uses the connection's database encoding. Our zlib
    # writer takes actual CAST(text_content AS BLOB) bytes in that encoding.
    check(db.execute('PRAGMA main.encoding').fetchone()[0].lower() == 'utf-16le')
    db.create_function('inflate_raw', 1, zlib.decompress, deterministic=True)


def inflate_text(blob):
    return zlib.decompress(blob).decode('utf-16le', 'surrogatepass')


def count_ms(db, stmt, params, oracle):
    start = clock()
    got = db.execute(stmt, params).fetchall()
    elapsed = clock() - start
    check(got == oracle)
    return elapsed / 1e6


def balanced(labels, prepare, params, oracle, event, word, emit):
    # Each permutation once, two serial samples per arm per round. Emit all.
    for n, perm in enumerate(('012', '120', '201', '210', '102', '021'), 1):
        order = ''.join(labels[int(k)] for k in perm)
        samples = {}
        for arm in order:
            db, stmt = prepare(arm)
            samples[arm] = [count_ms(db, stmt, params, oracle) for _ in range(2)]
        emit(event, query=word, round=n, order=order, count=oracle[0][0],
             schema='samples[arm][repeat]=execute_to_fetchall_ms', samples=samples)


BLOCK_SCHEMA = ('calls', 'missing', 'possible', 'mask_input_bytes')
ROUTE_SCHEMA = ('d_calls', 'positive_tokens_or_full_hits', 'compressed_input_bytes',
                'inflate_calls', 'inflated_bytes')


def block_meter(possible, totals, core=None):
    def measured(masks):
        if core is None:
            result = possible(masks)
        else:
            t = clock()
            result = possible(masks)
            core[2] += clock() - t
        totals[0] += 1
        totals[1] += masks is None
        totals[2] += result
        totals[3] += 0 if masks is None else len(masks)
        return result
    return measured


def profile_t(db, stmt, params, oracle, possible, expected_calls, expected_raw, word, emit):
    # Actual unary T callbacks. Unclocked work includes counter overhead, VM routing and text handoff/LIKE.
    blocks = [0] * 4
    core = [0] * 3
    route = [0] * 3

    def decode(blob):
        t = clock()
        raw = zlib.decompress(blob)
        u = clock()
        text = raw.decode('utf-16le', 'surrogatepass')
        v = clock()
        core[0] += u-t
        core[1] += v-u
        route[0] += 1
        route[1] += len(blob)
        route[2] += len(raw)
        return text

    db.create_function('long_possible', 1, block_meter(possible, blocks, core), deterministic=True)
    db.create_function('inflate_text', 1, decode, deterministic=True)
    try:
        for n in range(1, 7):
            core[:] = [0] * 3
            blocks[:] = [0] * 4
            route[:] = [0] * 3
            wall = count_ms(db, stmt, params, oracle)
            check((route[0],route[2]) == (expected_calls,expected_raw))
            if n == 1:
                invariant = (tuple(route), tuple(blocks))
            check((tuple(route), tuple(blocks)) == invariant)
            emit('p31_t_profile', query=word, round=n,
                 time_schema=['wall','zlib','python_utf16_decode','block_test','mixed_residual'],
                 ms=[wall, *(ns/1e6 for ns in core), wall-sum(core)/1e6],
                 route_schema=['inflate_calls','compressed_input_bytes','inflated_bytes'], route=route.copy(),
                 block_schema=BLOCK_SCHEMA, blocks=blocks.copy())
        return invariant
    finally:
        db.create_function('inflate_text', 1, inflate_text, deterministic=True)
        db.create_function('long_possible', 1, possible, deterministic=True)


def counterfactual(a, b, stmt, params, oracle, possible, word, screened, invariant, emit):
    truth = {}  # Only reached integer rowids -> bool; never store body/BLOB/length or emit keys.
    sides = [0] * 4
    def seed(key, blob):
        check(key not in truth)
        hit, raw_bytes = a.execute("SELECT COALESCE(text_content,'') LIKE ?,length(CAST(text_content AS BLOB)) "
                                   "FROM history_items WHERE rowid=?", (params[1], key)).fetchone()
        truth[key] = bool(hit)
        sides[2*hit] += 1
        sides[2*hit+1] += raw_bytes
        return word if hit else ''

    def callbacks(unpack):
        def full(key, blob):
            truth[key]  # Same lookup as the short arms; not used to decide this arm's result.
            return unpack(blob).decode('utf-16le', 'surrogatepass')
        def short(key, blob):
            hit = truth[key]
            unpack(blob).decode('utf-16le', 'surrogatepass')
            return word if hit else ''
        def token(key, blob):
            return word if truth[key] else ''
        return {'F': full, 'S': short, 'O': token}

    try:
        b.create_function('d', 2, seed, deterministic=True)
        check(b.execute(stmt, params).fetchall() == oracle and tuple(sides) == tuple(screened))
        # Audit instrumented routes outside timed rounds. Check the compressed
        # input even for O, which receives the same BLOB but never inflates it.
        for arm in 'FSO':
            route, blocks = [0] * 5, [0] * 4
            def unpack(blob):
                raw = zlib.decompress(blob)
                route[3] += 1
                route[4] += len(raw)
                return raw
            impl = callbacks(unpack)[arm]
            def audit(key, blob):
                route[0] += 1
                route[1] += truth[key]
                route[2] += len(blob)
                value = impl(key, blob)
                # Per-row check outside timings: equal counts could conceal a swapped hit/miss.
                check(a.execute('SELECT ? LIKE ?', (value, params[1])).fetchone() == (truth[key],))
                return value
            b.create_function('long_possible', 1, block_meter(possible, blocks), deterministic=True)
            b.create_function('d', 2, audit, deterministic=True)
            check(b.execute(stmt, params).fetchall() == oracle)
            (calls, packed, raw), expected_blocks = invariant
            check(route == [calls, screened[2], packed, 0 if arm=='O' else calls, 0 if arm=='O' else raw])
            check(tuple(blocks) == expected_blocks)
            emit('p31_diag_route', query=word, arm=arm, route_schema=ROUTE_SCHEMA, route=route,
                 block_schema=BLOCK_SCHEMA, blocks=blocks)
        b.create_function('long_possible', 1, possible, deterministic=True)
        funcs = callbacks(zlib.decompress)
        active = funcs['F']
        b.create_function('d', 2, lambda key, blob: active(key, blob), deterministic=True)
        def prepare(arm):
            nonlocal active
            active = funcs[arm]
            return b, stmt
        balanced('FSO', prepare, params, oracle, 'p31_diag_count', word, emit)
    finally:
        truth.clear()  # Also if seeding, validation, reporting, or a callback fails.
        b.create_function('d', 2, None)
        b.create_function('long_possible', 1, possible, deterministic=True)


def measure_word(a, i, b, word, required, possible, sql, params, screened, emit):
    check(word in ('connect','connection') and bool(required))
    for db in (i,b):
        db.create_function('long_possible', 1, possible, deterministic=True)
    oracle = a.execute(sql('A', word, None, 'count'), params).fetchall()
    arms = {arm: (db, sql(variant, word, required, 'count', long_blocks=True))
            for arm, db, variant in (('I', i, 'I'), ('T', b, 'B'), ('R', b, 'R'))}
    balanced('ITR', arms.__getitem__, params, oracle, 'p31_clean_count', word, emit)
    calls, raw = sum(screened[::2]), sum(screened[1::2])
    invariant = profile_t(b, arms['T'][1], params, oracle, possible, calls, raw, word, emit)
    # Check I/R's real SQL paths outside clean timings. R must inflate as much
    # as T; I and R must perform the same block tests. No per-document output.
    for arm in 'IR':
        db, stmt = arms[arm]
        route, blocks = [0] * 3, [0] * 4
        def inflate(blob):
            value = zlib.decompress(blob)
            route[0] += 1
            route[1] += len(blob)
            route[2] += len(value)
            return value
        db.create_function('long_possible', 1, block_meter(possible, blocks), deterministic=True)
        try:
            if arm == 'R':
                db.create_function('inflate_raw', 1, inflate, deterministic=True)
            check(db.execute(stmt, params).fetchall() == oracle)
            check(tuple(blocks) == invariant[1] and tuple(route) == (invariant[0] if arm == 'R' else (0,0,0)))
            emit('p31_clean_route', query=word, arm=arm, route_schema=['inflate_calls','compressed_input_bytes','inflated_bytes'],
                 route=route, block_schema=BLOCK_SCHEMA, blocks=blocks)
        finally:
            db.create_function('long_possible', 1, possible, deterministic=True)
            if arm == 'R':
                install_raw(db)
    counterfactual(a, b, sql('D', word, required, 'count', long_blocks=True), params,
                   oracle, possible, word, screened, invariant, emit)
