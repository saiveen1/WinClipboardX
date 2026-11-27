"""P28–P30 standalone long-document block summaries; callers own transactions.

Only ASCII alphanumeric trigrams in the supplied fixed dictionary are indexed.
The screen is a necessary condition for literal queries of at most 64 Unicode
characters, not a substitute for the full predicate. Missing summaries fall back.
"""
import re

BLOCK_CHARS = 256
OVERLAP = 63
MASK_BYTES = 64
LONG_BYTES = 1048576
_RUN = re.compile(r'[a-z0-9]{3,}')
_FOLD = str.maketrans('ABCDEFGHIJKLMNOPQRSTUVWXYZ', 'abcdefghijklmnopqrstuvwxyz')


def _slot(slot):
    if type(slot) is not int or not 0 <= slot < 512:
        raise ValueError('invalid bitmap slot')
    return slot


def block_masks(text, slots, *, unique=False):
    """Encode windows up to the first NUL, optionally keeping only first occurrences."""
    for slot in slots.values():
        _slot(slot)
    visible = text.split('\0', 1)[0].translate(_FOLD)
    result = bytearray()
    seen = set() if unique else None
    get = slots.get
    for start in range(0, len(visible), BLOCK_CHARS):
        bits = bytearray(MASK_BYTES)
        window = visible[start:start + BLOCK_CHARS + OVERLAP]
        for match in _RUN.finditer(window):
            run = match.group()
            for i in range(len(run) - 2):
                slot = get(run[i:i + 3])
                if slot is not None:
                    bits[slot >> 3] |= 1 << (slot & 7)
        if seen is not None:
            mask = bytes(bits)
            if mask in seen:
                continue
            seen.add(mask)
        result.extend(bits)
    return bytes(result)


def document_mask(masks):
    """Union of windows: overlap covers every trigram; repeats add no bits."""
    if len(masks) % MASK_BYTES:
        raise ValueError('invalid block summary length')
    bits = 0
    for start in range(0, len(masks), MASK_BYTES):
        bits |= int.from_bytes(masks[start:start + MASK_BYTES], 'little')
    return bits.to_bytes(MASK_BYTES, 'little')


def possible(masks, required):
    """Return 0 only when a valid summary rules out all required slots."""
    if masks is not None and len(masks) % MASK_BYTES:
        raise ValueError('invalid block summary length')
    bits = bytearray(MASK_BYTES)
    for slot in required:
        slot = _slot(slot)
        bits[slot >> 3] |= 1 << (slot & 7)
    if masks is None or not any(bits):
        return 1
    occupied = [(i, value) for i, value in enumerate(bits) if value]
    for start in range(0, len(masks), MASK_BYTES):
        if all(masks[start + i] & value == value for i, value in occupied):
            return 1
    return 0


def setup(db):
    db.execute('CREATE TABLE IF NOT EXISTS trial_long_blocks(doc INTEGER PRIMARY KEY, masks BLOB NOT NULL)')


def _encoding(db):
    return db.execute('PRAGMA encoding').fetchone()[0].lower()


def _minimum_blob_bytes(encoding, threshold):
    # UTF-8 can use half as many bytes as UTF-16 for ASCII; UTF-16 is exact.
    return threshold // 2 if encoding == 'utf-8' else threshold


def update(db, key, slots, *, unique=False, threshold=LONG_BYTES):
    """Replace one summary; return its bytes (including b''), or None if ineligible."""
    db.execute('DELETE FROM trial_long_blocks WHERE doc=?', (key,))
    encoding = _encoding(db)
    row = db.execute("SELECT CAST(text_content AS BLOB) FROM history_items "
                     "WHERE id=? AND item_kind='text' AND typeof(text_content)='text' "
                     "AND length(CAST(text_content AS BLOB))>?",
                     (key, _minimum_blob_bytes(encoding, threshold))).fetchone()
    if row is None:
        return
    raw = row[0]
    text = raw.decode(encoding, 'surrogatepass')
    if encoding == 'utf-8':
        size = len(text.encode('utf-16le', 'surrogatepass'))
    else:
        size = len(raw)
    if size > threshold:
        masks = block_masks(text, slots, unique=unique)
        db.execute('INSERT INTO trial_long_blocks(doc,masks) VALUES(?,?)', (key, masks))
        return masks


def build(db, slots, *, unique=False, maintain=None, threshold=LONG_BYTES):
    """Rebuild using ordinary summaries or the caller's combined maintenance path."""
    setup(db)
    db.execute('DELETE FROM trial_long_blocks')
    encoding = _encoding(db)
    keys = db.execute("SELECT id FROM history_items WHERE item_kind='text' "
                      "AND typeof(text_content)='text' AND length(CAST(text_content AS BLOB))>?",
                      (_minimum_blob_bytes(encoding, threshold),))
    for (key,) in keys:
        if maintain is None:
            update(db, key, slots, unique=unique, threshold=threshold)
        else:
            maintain(db, key, slots)
    db.commit()
