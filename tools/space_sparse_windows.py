"""P35 research codec. A positive means co-window presence, not a substring hit.

SW01 (little endian): <4sHIHI> magic, width, window count, directory count,
postings byte count. Each sorted <HI> is a gram ID and payload-relative offset;
bit 31 of the offset marks a dense bitmap. The next offset (or payload end)
bounds the posting. Sparse window IDs are little endian; dense bit 0 of byte 0
is window 0. Final <I> is CRC32 of everything preceding it (accidental damage,
not authentication). No source text or query results are retained between calls.
"""
import re
from struct import Struct
from zlib import crc32

_WIDTH = {'W4096': 4096, 'W1024': 1024, 'W256': 256}
_HEAD = Struct('<4sHIHI')
_ENTRY = Struct('<HI')
_CRC = Struct('<I')
_DENSE = 1 << 31
_ALPHABET = b'abcdefghijklmnopqrstuvwxyz0123456789'
_DIGIT = {ch: n for n, ch in enumerate(_ALPHABET)}
_TRI = re.compile(rb'(?=([a-z0-9]{3}))')


def _width(kind):
    if kind not in _WIDTH:
        raise ValueError('unknown sparse window kind')
    return _WIDTH[kind]


def _address(gram):
    a, b, c = gram
    return (_DIGIT[a] * 36 + _DIGIT[b]) * 36 + _DIGIT[c]


def _id_bytes(windows):
    return max(1, ((windows - 1).bit_length() + 7) // 8)


def _ids(data, size):
    if size == 1:
        yield from data
    else:
        for i in range(0, len(data), size):
            yield int.from_bytes(data[i:i + size], 'little')


def encode(text, kind, slots):
    """Encode only present grams, independently of historical selected slots."""
    width = _width(kind)
    end = text.find('\0')
    if end < 0:
        end = len(text)
    windows = (end + width - 1) // width
    if windows > 0xffffffff:
        raise ValueError('too many windows')
    size, bitmap = _id_bytes(windows), (windows + 7) // 8
    posts, dense = {}, set()
    for wid, start in enumerate(range(0, end, width)):
        # Replacement is one non-alnum byte per non-ASCII code point, including
        # astral values and unpaired surrogates. Never fold Unicode into ASCII.
        data = text[start:min(end, start + width + 63)].encode('ascii', 'replace').lower()
        packed = wid.to_bytes(size, 'little')
        index, bit = wid >> 3, 1 << (wid & 7)
        for gram in set(_TRI.findall(data)):
            post = posts.get(gram)
            if post is None:
                post = posts[gram] = bytearray()
            if gram not in dense:
                if len(post) + size < bitmap:
                    post.extend(packed)
                    continue
                # Convert once, as soon as the bitmap is no larger. Never
                # materialize a windows-by-alphabet matrix, even temporarily.
                bits = bytearray(bitmap)
                for old in _ids(post, size):
                    bits[old >> 3] |= 1 << (old & 7)
                post = posts[gram] = bits
                dense.add(gram)
            post[index] |= bit

    directory = bytearray(len(posts) * _ENTRY.size)
    pieces = []
    offset = 0
    for i, gram in enumerate(sorted(posts, key=_address)):
        _ENTRY.pack_into(directory, i * _ENTRY.size, _address(gram),
                         offset | (_DENSE if gram in dense else 0))
        pieces.append(posts[gram])
        offset += len(posts[gram])
        if offset >= _DENSE:
            raise ValueError('postings exceed SW01 offset capacity')
    head = _HEAD.pack(b'SW01', width, windows, len(posts), offset)
    checksum = crc32(directory, crc32(head))
    for post in pieces:
        checksum = crc32(post, checksum)
    return b''.join((head, directory, *pieces, _CRC.pack(checksum)))


def prepare(word, kind, slots):
    _width(kind)
    if not (isinstance(word, str) and 3 <= len(word) <= 64 and word.isascii() and word.isalnum()):
        return ()
    return tuple(sorted({_address(g) for g in _TRI.findall(word.encode('ascii').lower())}))


def possible(blob, kind, req):
    """Missing summary or unsafe literal passes. Corrupt summaries are errors.

    CRC scans bytes in native code, without decoding the postings/directory.
    Binary searches unpack only visited directory entries; only required
    postings participate in the intersection. No SQL-side text/summary cache.
    """
    width = _width(kind)
    if blob is None:
        return True
    buf = memoryview(blob)
    if len(buf) < _HEAD.size + _CRC.size:
        raise ValueError('short SW01 header')
    magic, stored_width, windows, count, length = _HEAD.unpack_from(buf)
    base = _HEAD.size + count * _ENTRY.size
    if (magic != b'SW01' or width != stored_width or count > 36**3 or length >= _DENSE
            or (not count) != (not length) or length < count or (count and not windows)
            or base + length + _CRC.size != len(buf)):
        raise ValueError('invalid SW01 metadata/length')
    if crc32(buf[:-_CRC.size]) != _CRC.unpack_from(buf, len(buf) - _CRC.size)[0]:
        raise ValueError('damaged SW01 summary')
    size, bitmap = _id_bytes(windows), (windows + 7) // 8

    def raw_entry(i):
        return _ENTRY.unpack_from(buf, _HEAD.size + i * _ENTRY.size)

    def entry(i):
        gram, tagged = raw_entry(i)
        offset = tagged & (_DENSE - 1)
        if gram >= 36**3 or offset >= length or (not i and offset):
            raise ValueError('invalid SW01 directory entry')
        if i:
            prev, prev_tag = raw_entry(i - 1)
            if prev >= gram or prev_tag & (_DENSE - 1) >= offset:
                raise ValueError('unordered SW01 directory')
        return gram, offset, bool(tagged & _DENSE)

    if not req:
        return True
    sparse, dense = [], None
    for wanted in req:
        if type(wanted) is not int or not 0 <= wanted < 36**3:
            raise ValueError('invalid SW01 requirement')
        lo, hi = 0, count
        while lo < hi:
            mid = (lo + hi) // 2
            if entry(mid)[0] < wanted:
                lo = mid + 1
            else:
                hi = mid
        if lo == count:
            return False
        gram, start, is_dense = entry(lo)
        if gram != wanted:
            return False
        stop = entry(lo + 1)[1] if lo + 1 < count else length
        n = stop - start
        if n <= 0 or (is_dense and n != bitmap) or (not is_dense and (n % size or n >= bitmap)):
            raise ValueError('invalid SW01 posting length')
        post = buf[base + start:base + stop]
        if is_dense:
            mask = int.from_bytes(post, 'little')
            if mask.bit_length() > windows or mask.bit_count() * size < bitmap:
                raise ValueError('invalid SW01 dense posting')
            dense = mask if dense is None else dense & mask
        else:
            sparse.append(post)

    if sparse:
        common = None
        for post in sorted(sparse, key=len):
            hits = set()
            previous = -1
            for wid in _ids(post, size):
                if not previous < wid < windows:
                    raise ValueError('invalid SW01 sparse window ID')
                if common is None or wid in common:
                    hits.add(wid)
                previous = wid
            common = hits
        if dense is None:
            return bool(common)
        bits = dense.to_bytes(bitmap, 'little')
        return any(bits[w >> 3] & (1 << (w & 7)) for w in common)
    return bool(dense)
