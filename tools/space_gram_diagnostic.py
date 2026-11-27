"""P33: observe P32 count callbacks; only P32's C representation is written."""
from collections import namedtuple
from functools import partial
import re
import zlib

THRESHOLD = 262144
STEP, OVERLAP = 256, 63
WORDS = ('connect', 'connection', 'function', 'return')  # Fixed before measurement; last is the independent holdout.
STRATEGIES = ('selected3', 'exact3', 'exact4', 'selected3_hash4')
FOLD = str.maketrans('ABCDEFGHIJKLMNOPQRSTUVWXYZ', 'abcdefghijklmnopqrstuvwxyz')
RUN = re.compile(rb'[a-z0-9]{4,}')
Plan = namedtuple('Plan', 'selected tri quad buckets')

# First four fields from the six C bins in P32 receipt 6b5f7143-346a-4f9c-9d79-cc21119764e6.
# Negative calls/UTF-16LE bytes, positive calls/UTF-16LE bytes. No expected holdout outcome.
P32 = {
    'connect': [[17,29026,29,13806], [43,447812,0,0], [27,842574,12,383804], [11,1492220,0,0], [0]*4, [0]*4],
    'connection': [[6,15808,7,3140], [38,384722,3,44572], [29,924914,3,105056], [10,1601434,0,0], [0]*4, [0]*4],
    'function': [[220,249082,2,5172], [111,1032340,1,15634], [38,1009412,6,291354], [13,1987034,0,0],
                 [1,330300,0,0], [2,2537684,0,0]],
}


def plan(word, slots):
    literal = word.isascii() and word.isalnum() and len(word) <= OVERLAP + 1
    word = word.lower() if literal else ''
    def grams(n):
        return tuple(dict.fromkeys(word[i:i+n] for i in range(len(word)-n+1)))
    tri, quad = grams(3), grams(4)
    return Plan(tuple(g for g in tri if g in slots), tri, quad,
                frozenset(zlib.crc32(g.encode('ascii')) & 255 for g in quad))


def hash_possible(window, buckets):
    # A 256-bit, one-hash bitmap over ALL folded ASCII alphanumeric 4-grams.
    # Only track the queried buckets still missing. Same bits as building a full
    # bitmap, independent of the query when defining which grams set which bits.
    if not buckets:
        return True
    missing = set(buckets)
    data = window.encode('ascii', 'replace')  # Non-ASCII is a run boundary, not dropped.
    for run in RUN.finditer(data):
        for i in range(run.start(), run.end()-3):
            missing.discard(zlib.crc32(data[i:i+4]) & 255)
            if not missing:
                return True
    return False


def window_flags(window, p):
    selected = all(g in window for g in p.selected)
    tri = selected and all(g in window for g in p.tri)
    # For a contiguous literal >=4 every query trigram belongs to some query 4-gram.
    quad = not p.quad or (tri and all(g in window for g in p.quad))
    hashed = selected and hash_possible(window, p.buckets)  # Do NOT require all exact trigrams here.
    return selected, tri, quad, hashed


def witness_possible(window, word, slots):
    """Test the actual approximate condition on one P32 window; used by the A oracle audit."""
    return window_flags(window.partition('\0')[0].translate(FOLD), plan(word, slots))[-1]


def evaluate(text, p):
    visible = text.partition('\0')[0].translate(FOLD)
    counts = [0]*4
    windows = 0
    for start in range(0, len(visible), STEP):
        flags = window_flags(visible[start:start+STEP+OVERLAP], p)
        for i, flag in enumerate(flags):
            counts[i] += flag
        windows += 1
    # Missing requirements (including unsupported queries) fall through even for no windows.
    retained = tuple(n > 0 or not needed for n, needed in zip(counts, (p.selected, p.tri, p.quad, p.selected or p.buckets)))
    return retained, counts, windows


def build(dbs, blocks, d):
    a, c = dbs['A'], dbs['C']
    d.require((blocks['BLOCK_CHARS'], blocks['OVERLAP'], blocks['MASK_BYTES']) == (STEP, OVERLAP, 64))
    slots, _ = d.build_index(c, defer_over_bytes=THRESHOLD)
    d.require(len(slots) == 512 and 'con' in slots)
    writer = partial(d.fused_update, blocks=blocks, threshold=THRESHOLD)
    blocks['build'](c, slots, unique=True, threshold=THRESHOLD, maintain=writer)
    d.enter('verify_p32_document_bits')
    # A is exclusively an oracle: independently recompute whole-document bits,
    # including the qualifying rows that C populated through the fused writer.
    rows = c.execute('SELECT doc,bits FROM trial_bitmap ORDER BY doc')
    for (key,) in d.keys(a):
        bits = bytearray(64)
        for gram in d.grams(a, key):
            pos = slots.get(gram)
            if pos is not None:
                bits[pos//8] |= 1 << (pos%8)
        d.require(rows.fetchone() == (key, bits))
    d.require(rows.fetchone() is None)
    d.enter('verify_p32_masks')
    rows = c.execute('SELECT doc,masks FROM trial_long_blocks ORDER BY doc')
    raw = a.execute("SELECT id,CAST(text_content AS BLOB) FROM history_items WHERE item_kind='text' "
                    "AND typeof(text_content)='text' AND length(CAST(text_content AS BLOB))>? ORDER BY id", (THRESHOLD,))
    totals = [[0]*4 for _ in range(2)]  # Incremental and old coverage.
    for key, value in raw:
        dense = blocks['block_masks'](value.decode('utf-16le', 'surrogatepass'), slots)
        unique = b''.join(dict.fromkeys(dense[n:n+64] for n in range(0, len(dense), 64)))
        d.require(rows.fetchone() == (key, unique))
        band = totals[int(len(value) > blocks['LONG_BYTES'])]
        for i, x in enumerate((1, len(value), len(dense), len(unique))):
            band[i] += x
    d.require(rows.fetchone() is None and totals == [[13,5989708,749120,572480], [10,58044794,7255872,3893184]])
    changed, _ = d.compress(c)
    d.require(changed == 10539)
    d.emit('p33_build', compressed_rows=changed, slots=len(slots), coverage=totals, doc_bits_equal=True, masks_equal=True)
    return slots


def new_band():
    return dict(baseline=[0]*4, retained={s: [0]*4 for s in STRATEGIES},
                avoidable_negative={s: [0,0] for s in STRATEGIES},
                windows=[0,0], retained_windows={s: [0,0] for s in STRATEGIES},
                negative_cause={s: [0,0] for s in ('missing_exact3', 'missing_exact4', 'all_exact4')},
                hash_without_exact4=[0,0])


def observe(c, word, p, text, size, bins, d):
    hit, = c.execute('SELECT ? LIKE ?', (text, '%' + word + '%')).fetchone()
    band = bins[sum(size > limit for limit in d.LENGTH_LIMITS)]
    def add(pair, offset=0):
        pair[offset] += 1
        pair[offset+1] += size
    add(band['baseline'], 2*hit)
    kept, counts, windows = (True,)*4, (0,)*4, 0
    if size > THRESHOLD:
        kept, counts, windows = evaluate(text, p)
        selected, tri, quad, hashed = kept
        d.require(selected and (not p.quad or not quad or (tri and hashed)))
        d.require(not hit or all(kept))
        if not hit:
            # Exclusive document-level cause among P32 survivors, not the union of grams across windows.
            cause = 'missing_exact3' if not tri else ('missing_exact4' if not quad else 'all_exact4')
            add(band['negative_cause'][cause])
            if hashed and not quad:
                add(band['hash_without_exact4'])
    band['windows'][hit] += windows
    for strategy, keep, count in zip(STRATEGIES, kept, counts):
        band['retained_windows'][strategy][hit] += count
        if keep:
            add(band['retained'][strategy], 2*hit)
        else:
            d.require(not hit)
            add(band['avoidable_negative'][strategy])


def observed_count(c, stmt, params, oracle, word, p, decoder, d):
    bins = [new_band() for _ in range(len(d.LENGTH_LIMITS)+1)]
    def inflate(blob):
        raw = zlib.decompress(blob)
        text = raw.decode('utf-16le', 'surrogatepass')
        observe(c, word, p, text, len(raw), bins, d)
        return text  # Full P30 TEXT; outer SQL still runs its native LIKE.
    try:
        c.create_function('inflate_text', 1, inflate, deterministic=True)
        d.require(c.execute(stmt, params).fetchall() == oracle)
    finally:
        c.create_function('inflate_text', 1, decoder, deterministic=True)
    return bins


def queries(dbs, slots, blocks, d, profile):
    a, c = dbs['A'], dbs['C']
    decoder = profile['inflate_text']
    c.create_function('inflate_text', 1, decoder, deterministic=True)
    c.create_function('prefix_text', 1, lambda blob: d.preview512(blob)[0], deterministic=True)
    known_counts = {'connect': 185, 'connection': 78, 'function': 121}
    gate = {}
    for word in WORDS:
        d.enter('p33_' + word)
        p, required = plan(word, slots), d.selected_slots(word, slots, True)
        d.require(tuple(slots[g] for g in p.selected) == required)
        c.create_function('long_possible', 1, partial(blocks['possible'], required=required), deterministic=True)
        params = d.args(word)
        for mode in ('ids', 'page', 'count'):
            oracle = a.execute(d.sql('A', word, None, mode), params).fetchall()
            stmt = d.sql('B', word, required, mode, preview='bounded', long_blocks=True)
            d.require(c.execute(stmt, params).fetchall() == oracle)
        if word in known_counts:
            d.require(oracle == [(known_counts[word],)])
        # The last stmt/params are exactly the P32 C count call just verified above.
        bins = observed_count(c, stmt, params, oracle, word, p, decoder, d)
        baseline = [band['baseline'] for band in bins]
        if word in P32:
            d.require(baseline == P32[word])
        d.emit('p33_word', query=word, holdout=word == 'return', oracle_equal=True,
               limits=d.LENGTH_LIMITS, baseline_total=list(map(sum, zip(*baseline))))
        for i, band in enumerate(bins):
            d.emit('p33_band', query=word, band=i, **band)
        if word == 'function':
            rejected = bins[-1]['avoidable_negative']['selected3_hash4']
            gate.update(function_over_1m_rejected=rejected, next_disk_experiment_eligible=rejected == [2,2537684])
        if word == 'return':
            gate['holdout_covered_negative'] = [sum(b['baseline'][i] for b in bins[-2:]) for i in (0,1)]
            gate['holdout_covered_rejected'] = [sum(b['avoidable_negative']['selected3_hash4'][i] for b in bins[-2:]) for i in (0,1)]
    return gate
