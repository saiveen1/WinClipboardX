"""P34 extra screens, independent of the driver's historical document/block screen.

All three are necessary conditions, not substring predicates. P uses base width
ceil(visible code points / 8); only its final base interval can be shorter.
"""
from functools import lru_cache
import re
import zlib

ALPHABET = b'abcdefghijklmnopqrstuvwxyz0123456789'
DIGIT = {c: i for i, c in enumerate(ALPHABET)}
DENSE_BYTES = 36**3 // 8
PAIR_BYTES = 64 + 32
OVERLAP = 63
# Lookahead counts overlapping grams; '?' from ASCII replacement is a boundary.
TRI = re.compile(rb'(?=([a-z0-9]{3}))')
QUAD = re.compile(rb'(?=([a-z0-9]{4}))')


def _size(kind):
    if kind == 'H':
        return PAIR_BYTES
    if kind in ('D', 'P'):
        return DENSE_BYTES
    raise ValueError('unknown summary kind')


def _address(gram):
    a, b, c = gram
    return (DIGIT[a] * 36 + DIGIT[b]) * 36 + DIGIT[c]


def _slot(i):
    if type(i) is not int or not 0 <= i < 512:
        raise ValueError('invalid selected trigram slot')
    return i


def _bucket(gram):
    return zlib.crc32(gram) & 255


def _dense(data, start, end):
    # Bound even the temporary list of occurrences on very large documents.
    grams = set()
    for i in range(start, end, 65536):
        grams.update(TRI.findall(data, i, min(i + 65536 + 2, end)))
    bits = bytearray(DENSE_BYTES)
    for g in grams:
        pos = _address(g)
        bits[pos >> 3] |= 1 << (pos & 7)
    return bits


def _pairs(data, slots):
    selected = {g.encode('ascii'): 1 << _slot(i) for g, i in slots.items()}

    @lru_cache(maxsize=8192)
    def quad_bit(g):
        return 1 << _bucket(g)

    pairs = {}
    for start in range(0, len(data), 256):
        end = min(start + 256 + OVERLAP, len(data))
        tri = quad = 0
        for g in set(TRI.findall(data, start, end)):
            tri |= selected.get(g, 0)
        for g in set(QUAD.findall(data, start, end)):
            quad |= quad_bit(g)
        pair = tri.to_bytes(64, 'little') + quad.to_bytes(32, 'little')
        pairs[pair] = None  # Deduplicate full pairs only, in first-seen order.
    return b''.join(pairs)


def encode(text, kind, slots):
    """Serialize fixed-size segments, using exactly one byte per visible code point."""
    _size(kind)
    nul = text.find('\0')
    visible = text if nul == -1 else text[:nul]
    data = visible.encode('ascii', 'replace').lower()
    if not data:
        return b''
    if kind == 'H':
        return _pairs(data, slots)
    width = len(data) if kind == 'D' else (len(data) + 7) // 8
    return b''.join(_dense(data, i, min(i + width + OVERLAP, len(data)))
                    for i in range(0, len(data), width))


def prepare(word, kind, slots):
    """Compile the literal into sparse (byte offset, required bits) checks once."""
    _size(kind)
    if not (isinstance(word, str) and 3 <= len(word) <= 64 and word.isascii() and word.isalnum()):
        return ()
    data = word.lower().encode('ascii')
    tris = set(TRI.findall(data))
    if kind == 'H':
        positions = {_slot(slots[s]) for g in tris if (s := g.decode('ascii')) in slots}
        positions.update(512 + _bucket(g) for g in QUAD.findall(data))
    else:
        positions = {_address(g) for g in tris}
    needed = {}
    for pos in positions:
        i = pos >> 3
        needed[i] = needed.get(i, 0) | (1 << (pos & 7))
    return tuple(sorted(needed.items()))


def possible(blob, kind, req):
    """Reject only if requirements exist and no single segment contains them."""
    size = _size(kind)
    if blob is None:
        return True
    if len(blob) % size:
        raise ValueError('invalid summary length')
    if not req:
        return True
    return any(all(blob[start + i] & bits == bits for i, bits in req)
               for start in range(0, len(blob), size))
