"""P32 threshold-only comparison. Receives already-owned disposable connections; no file access."""
from functools import partial
from itertools import zip_longest
from time import perf_counter
import zlib

EXPANDED = 262144
ORDERS = ('IBC', 'BCI', 'CIB', 'CBI', 'BIC', 'ICB')
HOLDOUT = 'function'


def coverage(dbs, slots, blocks, d):
    # I's document bits were built by the original whole-document scanner, not the union.
    stmt = 'SELECT doc,bits FROM trial_bitmap ORDER BY doc'
    for i, b, c in zip_longest(*(dbs[arm].execute(stmt) for arm in 'IBC')):
        d.require(i == b == c)
    raw = dbs['A'].execute("SELECT id,CAST(text_content AS BLOB) FROM history_items WHERE item_kind='text' "
                           "AND typeof(text_content)='text' AND length(CAST(text_content AS BLOB))>? ORDER BY id",
                           (EXPANDED,))
    stmt = ('SELECT l.doc,l.masks,m.bits FROM trial_long_blocks l '
            'LEFT JOIN trial_bitmap m ON m.doc=l.doc ORDER BY l.doc')
    masks = {arm: dbs[arm].execute(stmt) for arm in 'IBC'}
    fields = ('docs', 'raw_bytes', 'dense_payload', 'unique_payload')
    totals = {band: dict.fromkeys(fields, 0) for band in ('old', 'incremental', 'expanded')}
    width = blocks['MASK_BYTES']
    for key, value in raw:
        old = len(value) > blocks['LONG_BYTES']
        dense = blocks['block_masks'](value.decode('utf-16le', 'surrogatepass'), slots)
        unique = b''.join(dict.fromkeys(dense[n:n+width] for n in range(0, len(dense), width)))
        expected = (key, unique, blocks['document_mask'](unique))
        for arm in ('IBC' if old else 'IC'):
            d.require(masks[arm].fetchone() == expected)
        for band in ('old' if old else 'incremental', 'expanded'):
            for field, amount in zip(fields, (1, len(value), len(dense), len(unique))):
                totals[band][field] += amount
    d.require(all(cursor.fetchone() is None for cursor in masks.values()))
    return totals


def build(dbs, blocks, d):
    slots = None
    for arm in 'IBC':
        db = dbs[arm]
        threshold = blocks['LONG_BYTES'] if arm == 'B' else EXPANDED
        actual, index_s = d.build_index(db, fixed_slots=slots, defer_over_bytes=None if arm == 'I' else threshold)
        if arm == 'I':
            slots = actual
            d.require(len(slots) == 512 and 'con' in slots)
        d.require(slots == actual)
        writer = None if arm == 'I' else partial(d.fused_update, blocks=blocks, threshold=threshold)
        start = perf_counter()
        blocks['build'](db, slots, unique=True, threshold=threshold, maintain=writer)
        block_s = perf_counter() - start
        docs, payload = db.execute('SELECT count(*),coalesce(sum(length(masks)),0) FROM trial_long_blocks').fetchone()
        d.emit('long_index', variant=arm, threshold=threshold, docs=docs, payload=payload,
               index_seconds=index_s, block_seconds=block_s, build_seconds=index_s+block_s)
    d.enter('verify_p32_coverage')
    totals = coverage(dbs, slots, blocks, d)
    old = totals['old']
    d.require((old['docs'], old['dense_payload'], old['unique_payload']) == (10, 7255872, 3893184))
    d.emit('block_sets', bands=totals, coverage_equal=True, doc_bits_equal=True)
    changed = {}
    for arm in 'BC':
        changed[arm], seconds = d.compress(dbs[arm])
        d.emit('compress', variant=arm, rows=changed[arm], seconds=seconds)
    d.require(changed['B'] == changed['C'])
    return slots


def page_path(db, stmt, params, oracle, decoder, prefix, d):
    counts = dict(predicate_calls=0, predicate_output_bytes=0, projection_calls=0, projection_output_bytes=0)

    def full(blob):
        raw = zlib.decompress(blob)
        counts['predicate_calls'] += 1
        counts['predicate_output_bytes'] += len(raw)
        return raw.decode('utf-16le', 'surrogatepass')

    def bounded(blob):
        text, length = d.preview512(blob)
        counts['projection_calls'] += 1
        counts['projection_output_bytes'] += length
        return text

    try:
        db.create_function('inflate_text', 1, full, deterministic=True)
        db.create_function('prefix_text', 1, bounded, deterministic=True)
        d.require(db.execute(stmt, params).fetchall() == oracle)
    finally:
        db.create_function('inflate_text', 1, decoder, deterministic=True)
        db.create_function('prefix_text', 1, prefix, deterministic=True)
    return counts


def queries(dbs, slots, blocks, d, profile):
    decoder = profile['inflate_text']  # P30 TEXT result; never register P31's raw decoder.
    def prefix(blob):
        return d.preview512(blob)[0]
    for arm in 'BC':
        dbs[arm].create_function('inflate_text', 1, decoder, deterministic=True)
        dbs[arm].create_function('prefix_text', 1, prefix, deterministic=True)
    known = {'con': 1359, 'connect': 185, 'connection': 78}
    for word in (*known, HOLDOUT):
        required = d.selected_slots(word, slots, True)
        params = d.args(word)
        for arm in 'IBC':
            dbs[arm].create_function('long_possible', 1, partial(blocks['possible'], required=required), deterministic=True)
        for mode in (('ids', 'count') if word == HOLDOUT else ('ids', 'count', 'page')):
            oracle = dbs['A'].execute(d.sql('A', word, None, mode), params).fetchall()
            if mode == 'count' and word in known:
                d.require(oracle == [(known[word],)])
            stmts = {arm: d.sql('I' if arm == 'I' else 'B', word, required, mode,
                                preview='bounded', long_blocks=True) for arm in 'IBC'}
            for arm in 'IBC':  # Equality/warm-up; never emit rows, including page or ID tuples.
                d.require(dbs[arm].execute(stmts[arm], params).fetchall() == oracle)
            if mode == 'ids' or word == 'con':
                continue
            for n, order in enumerate(ORDERS, 1):
                samples = {arm: [profile['count_ms'](dbs[arm], stmts[arm], params, oracle) for _ in range(2)]
                           for arm in order}  # Generic execute-through-fetchall timer, compares outside the clock.
                d.emit('query_round', query=word, holdout=word == HOLDOUT, mode=mode, round=n, order=order,
                       count=oracle[0][0] if mode == 'count' else len(oracle), samples_ms=samples)
            positive = None
            for arm in 'BC':
                if mode == 'count':
                    bins = d.diagnose(dbs[arm], word, slots, oracle[0][0], decoder, long_blocks=True)
                    sides = tuple(map(sum, zip(*bins)))[:4]
                    d.emit('screened_sides', query=word, variant=arm, totals=sides, limits=d.LENGTH_LIMITS, bins=bins)
                    if arm == 'B':
                        positive = sides[2:]
                        if word in d.P28_SIDES:
                            d.require(sides == d.P28_SIDES[word][1])
                    else:
                        d.require(sides[2:] == positive)
                else:
                    counts = page_path(dbs[arm], stmts[arm], params, oracle, decoder, prefix, d)
                    d.emit('page_path', query=word, variant=arm, **counts)


def maintenance(dbs, slots, blocks, d):
    sizes = (32, 262144, 524320)
    thresholds = {'B': blocks['LONG_BYTES'], 'C': EXPANDED}
    expected = {arm: {(size, action): d.summary_oracle(text, slots, blocks, threshold=threshold)
                      for size in sizes for action, text in zip(('insert', 'update', 'delete'),
                                                                (*d.write_texts(size), None))}
                for arm, threshold in thresholds.items()}
    for n, arm in enumerate('BCCBCBBC', 1):
        writer = partial(d.fused_update, blocks=blocks, threshold=thresholds[arm])
        result = d.writes(dbs[arm], 'B', slots, writer, sizes, fused=True, expected=expected[arm])
        d.emit('write_round', round=n, variant=arm, threshold=thresholds[arm], results=result)
