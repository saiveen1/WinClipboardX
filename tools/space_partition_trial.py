"""P35: test aligned exact windows on P32 callbacks before building the widest passing X and P33 H."""
from functools import partial
from hashlib import sha256
from time import perf_counter
import zlib

PINNED = ('connect', 'connection', 'function', 'return')
WORDS = (*PINNED, 'select')  # Independent validation word, never an input to choose().
WINDOWS = ('W4096', 'W1024', 'W256')  # Widest first, fixed before measurement.
KINDS = (*WINDOWS, 'H')
ORDERS = ('CXH', 'XHC', 'HCX', 'HXC', 'XCH', 'CHX')
THRESHOLD = 262144
ELIGIBLE = "item_kind='text' AND typeof(text_content)='text' AND length(CAST(text_content AS BLOB))>?"
P33_TOTALS = ((98,2811632,41,397610), (83,2926878,13,152768), (385,7145852,9,312160), (74,9795196,0,0))
P33_COVERED = ((0,0,0,0), (0,0,0,0), (3,2867984,0,0), (4,7189936,0,0))


def dispatch(windows, paired):
    return {**dict.fromkeys(WINDOWS, windows), 'H': paired}


def covered(a, slots, codec, req, d, kinds=KINDS, label='p35'):
    # Hold only encoded summaries and native truth, never a retained plaintext corpus.
    # A digest joins an actual C decoder argument to A without altering C's SQL signature.
    rows, by_digest = {}, {}
    likes = ','.join('text_content LIKE ?' for _ in WORDS)
    stmt = f'SELECT id,CAST(text_content AS BLOB),{likes} FROM history_items WHERE {ELIGIBLE} ORDER BY id'
    hits = [0]*len(WORDS)
    seconds = dict.fromkeys(kinds, 0.0)
    for key, raw, *native in a.execute(stmt, (*('%'+w+'%' for w in WORDS), THRESHOLD)):
        text = raw.decode('utf-16le', 'surrogatepass')
        blobs = {}
        for k in kinds:
            start = perf_counter()
            blobs[k] = codec[k]['encode'](text, k, slots)
            seconds[k] += perf_counter() - start
            d.emit(label+'_encode_progress', documents_complete=len(rows), kind_complete=k)
        del text
        for i, w in enumerate(WORDS):
            hits[i] += native[i]
            if native[i]:
                for k in kinds:
                    d.require(codec[k]['possible'](blobs[k], k, req[k,w]))
        rows[key] = (blobs, native)
        by_digest[sha256(raw).digest()] = rows[key]
    d.require(len(rows) == 23 and hits[:len(PINNED)] == [8,8,8,3])
    payload = {k: sum(len(b[k]) for b, _ in rows.values()) for k in kinds}
    d.require(payload['H'] == 9943872)
    d.emit(label+'_audit', docs=len(rows), words=WORDS, native_hits=hits, kinds=kinds,
           no_positive_lost=True, payload_bytes=payload, encode_seconds=seconds)
    return rows, by_digest


def totals(bins):
    return tuple(map(sum, zip(*bins)))


def observed(db, stmt, params, oracle, word, decoder, d, on_covered=None):
    bins = [[0]*4 for _ in range(len(d.LENGTH_LIMITS)+1)]
    def observe(blob):
        raw = zlib.decompress(blob)
        text = raw.decode('utf-16le', 'surrogatepass')
        hit, = db.execute('SELECT ? LIKE ?', (text, '%'+word+'%')).fetchone()
        n = len(raw)
        band = sum(n > limit for limit in d.LENGTH_LIMITS)
        bins[band][2*hit] += 1
        bins[band][2*hit+1] += n
        if on_covered is not None and n > THRESHOLD:
            on_covered(raw, hit, band)
        return text
    try:
        db.create_function('inflate_text', 1, observe, deterministic=True)
        d.require(db.execute(stmt, params).fetchall() == oracle)
    finally:
        db.create_function('inflate_text', 1, decoder, deterministic=True)
    return bins


def choose(avoided):
    for kind in WINDOWS:
        if all(avoided[w][kind][0] > 0 for w in ('function', 'return')):
            return kind
    return None


def configure(db, slots, blocks, codec, req, d, decoder, word, kind=None):
    required = d.selected_slots(word, slots, True)
    db.create_function('long_possible', 1, partial(blocks['possible'], required=required), deterministic=True)
    db.create_function('inflate_text', 1, decoder, deterministic=True)
    db.create_function('prefix_text', 1, lambda b: d.preview512(b)[0], deterministic=True)
    if kind:
        db.create_function('extra_possible', 1, partial(codec[kind]['possible'], kind=kind, req=req[kind,word]), deterministic=True)
    return {mode: d.sql('B', word, required, mode, preview='bounded', long_blocks=True, extra=bool(kind))
            for mode in ('ids', 'page', 'count')}


def diagnose(dbs, slots, blocks, codec, req, by_digest, p33, decoder, d):
    a, c = dbs['A'], dbs['C']
    avoided, baseline = {}, {}
    for i, word in enumerate(WORDS):
        d.enter('p35_diagnose_' + word)
        stmts = configure(c, slots, blocks, codec, req, d, decoder, word)
        params = d.args(word)
        for mode, stmt in stmts.items():
            oracle = a.execute(d.sql('A', word, None, mode), params).fetchall()
            d.require(c.execute(stmt, params).fetchall() == oracle)
            if mode == 'count':
                count_oracle = oracle
        if word in PINNED:
            d.require(count_oracle == [((185,78,121,193)[i],)])
        rejected = {k: [[0,0] for _ in range(len(d.LENGTH_LIMITS)+1)] for k in KINDS}
        def candidate(raw, hit, band):
            blobs, native = by_digest[sha256(raw).digest()]
            d.require(hit == native[i])
            kept = {k: codec[k]['possible'](blobs[k], k, req[k,word]) for k in KINDS}
            # Every finer aligned window is contained in a coarser window (including its overlap).
            d.require(kept['W4096'] >= kept['W1024'] >= kept['W256'])
            for k, keep in kept.items():
                if not keep:
                    d.require(not hit)
                    rejected[k][band][0] += 1
                    rejected[k][band][1] += len(raw)
        bins = observed(c, stmts['count'], params, count_oracle, word, decoder, d, candidate)
        baseline[word] = totals(bins)
        if word in PINNED:
            d.require(baseline[word] == P33_TOTALS[i] and totals(bins[-2:]) == P33_COVERED[i])
        if word in p33['P32']:
            d.require(bins == p33['P32'][word])
        avoided[word] = {k: totals(v) for k, v in rejected.items()}
        if word in PINNED:
            d.require(avoided[word]['H'] == ((3,2867984) if word == 'function' else (0,0)))
            d.require(avoided[word]['W256'] == P33_COVERED[i][:2])
        if word == 'function':
            d.require(rejected['H'][-1] == [2,2537684])
        predicted = {k: (baseline[word][0]-n, baseline[word][1]-b, *baseline[word][2:])
                     for k, (n,b) in avoided[word].items()}
        d.emit('p35_word', query=word, validation=word not in PINNED, result_count=count_oracle[0][0],
               baseline=baseline[word], predicted=predicted, nested=True,
               baseline_bins=bins, covered=totals(bins[-2:]), avoided=avoided[word],
               avoided_bins=rejected, no_positive_lost=True, ids_count_page_equal=True)
    return baseline, avoided


def verify_extra(db, rows, kind, codec, req, d):
    cursor = db.execute('SELECT doc,bits FROM extra ORDER BY doc')
    for key, (blobs, native) in rows.items():  # A cursor is ordered by id.
        pair = cursor.fetchone()
        d.require(pair == (key, blobs[kind]))
        for i, w in enumerate(WORDS):
            keep = codec[kind]['possible'](pair[1], kind, req[kind,w])
            d.require(not native[i] or keep)
    d.require(cursor.fetchone() is None)


def extra_update(db, key, slots, kind, codec):
    # Runs after ordinary fused maintenance but before compression, inside the caller's transaction.
    db.execute('DELETE FROM extra WHERE doc=?', (key,))
    row = db.execute(f'SELECT CAST(text_content AS BLOB) FROM history_items WHERE id=? AND {ELIGIBLE}',
                     (key, THRESHOLD)).fetchone()
    if row is not None:
        bits = codec[kind]['encode'](row[0].decode('utf-16le', 'surrogatepass'), kind, slots)
        db.execute('INSERT INTO extra VALUES(?,?)', (key, bits))


def maintenance(dbs, kinds, slots, blocks, codec, d):
    sizes = (32, 262144)
    expected, extras = {}, {arm: {} for arm in 'XH'}
    for size in sizes:
        for action, text in zip(('insert', 'update', 'delete'), (*d.write_texts(size), None)):
            expected[size,action] = d.summary_oracle(text, slots, blocks, threshold=THRESHOLD)
            for arm in 'XH':
                extras[arm][size,action] = (None if text is None or len(text.encode('utf-16le')) <= THRESHOLD
                                            else (codec[kinds[arm]]['encode'](text, kinds[arm], slots),))
    for n, order in enumerate(ORDERS, 1):
        for arm in order:
            def writer(db, key, slots):
                d.fused_update(db, key, slots, blocks, threshold=THRESHOLD)
                if arm != 'C':
                    extra_update(db, key, slots, kinds[arm], codec)
            def verify(db, key, size, action):
                d.require(db.execute('SELECT bits FROM extra WHERE doc=?', (key,)).fetchone() == extras[arm][size,action])
            results = d.writes(dbs[arm], 'B', slots, writer, sizes, fused=True, expected=expected,
                               post_commit=None if arm == 'C' else verify)
            d.emit('p35_write_round', round=n, order=order, variant=arm, results=results)


def queries(dbs, kinds, slots, blocks, codec, req, d, profile, baseline, avoided):
    decoder = profile['inflate_text']
    for word in WORDS:
        d.enter('p35_query_' + word)
        params = d.args(word)
        stmts = {arm: configure(dbs[arm], slots, blocks, codec, req, d, decoder, word, kinds[arm]) for arm in 'CXH'}
        for mode in ('ids','count','page'):
            oracle = dbs['A'].execute(d.sql('A', word, None, mode), params).fetchall()
            for arm in 'CXH':
                d.require(dbs[arm].execute(stmts[arm][mode], params).fetchall() == oracle)
                if mode == 'count' and arm != 'C':
                    bins = observed(dbs[arm], stmts[arm][mode], params, oracle, word, decoder, d)
                    removed = avoided[word][kinds[arm]]
                    predicted = tuple(a-b for a,b in zip(baseline[word], (*removed,0,0)))
                    d.require(totals(bins) == predicted)
                    d.emit('p35_actual', query=word, variant=arm, totals=totals(bins), avoided=removed, bins=bins)
            if mode == 'ids' or (mode == 'page' and word not in ('function','return')):
                continue
            for n, order in enumerate(ORDERS, 1):
                samples = {arm: [profile['count_ms'](dbs[arm], stmts[arm][mode], params, oracle) for _ in range(2)]
                           for arm in order}
                d.emit('p35_query_round', query=word, mode=mode, round=n, order=order, samples_ms=samples)
        d.emit('p35_equal', query=word, ids_count_page_equal=True)


def run(dbs, slots, blocks, d, profile, codec, p33, work, c_files):
    d.enter('p35_raw_audit')
    req = {(k,w): codec[k]['prepare'](w, k, slots) for k in KINDS for w in WORDS}
    rows, by_digest = covered(dbs['A'], slots, codec, req, d)
    baseline, avoided = diagnose(dbs, slots, blocks, codec, req, by_digest, p33, profile['inflate_text'], d)
    del by_digest
    chosen = choose(avoided)
    d.emit('p35_gate', selected=chosen, disk_eligible=bool(chosen))
    if chosen is None:
        return
    kinds = {'C': None, 'X': chosen, 'H': 'H'}
    for blobs, _ in rows.values():
        for k in WINDOWS:
            if k != chosen:
                del blobs[k]
    disk(dbs, slots, blocks, d, profile, codec, req, work, c_files, rows, kinds, baseline, avoided)


def disk(dbs, slots, blocks, d, profile, codec, req, work, c_files, rows, kinds, baseline, avoided):
    # P36 deliberately uses these same P35 physical arms, timing and maintenance events.
    for arm in 'XH':
        d.enter('p35_build_' + arm)
        db = dbs[arm] = d.fresh_copy(dbs['C'], work, arm)
        db.execute('CREATE TABLE extra(doc INTEGER PRIMARY KEY, bits BLOB NOT NULL)')
        kind = kinds[arm]
        db.executemany('INSERT INTO extra VALUES(?,?)', ((key, blobs[kind]) for key,(blobs, _) in rows.items()))
        db.commit()
        files, seconds = d.vacuum_files(db, work, arm)
        d.require(files['main'] > 0 and not any(files[s] for s in ('-wal','-shm','-journal')))
        verify_extra(db, rows, kind, codec, req, d)
        d.emit('p35_files', variant=arm, kind=kind, bytes=files, c_bytes=c_files, delta_bytes=sum(files.values())-sum(c_files.values()),
               payload_bytes=sum(len(blobs[kind]) for blobs,_ in rows.values()), vacuum_seconds=seconds, verified=True)
    queries(dbs, kinds, slots, blocks, codec, req, d, profile, baseline, avoided)
    d.enter('p35_maintenance')
    maintenance(dbs, kinds, slots, blocks, codec, d)
    for arm in 'XH':
        verify_extra(dbs[arm], rows, kinds[arm], codec, req, d)
