"""P36 research-only B44 codec. RB01 freezes step 256, lookahead 63, DF <= 8.

Little endian: <4sIH> magic, window count, retained gram count; 5832 B of
exact whole-document presence (direct base-36 ID, least-significant bit first);
sorted <HH> gram ID / payload-relative byte offset pairs; consecutive sorted
window-ID lists; trailing CRC32 of all preceding bytes. Window IDs occupy 1,
2 or 4 bytes. A directory miss never proves a gram absent.
"""
import re
from struct import Struct
from zlib import crc32

_BUDGET = 44 * 1024
_GRAMS = 36 ** 3
_HEAD = Struct('<4sIH')
_ENTRY = Struct('<HH')
_CRC = Struct('<I')
_DIR = _HEAD.size + _GRAMS // 8
_DIGIT = {c: i for i, c in enumerate(b'abcdefghijklmnopqrstuvwxyz0123456789')}
_TRI = re.compile(rb'(?=([a-z0-9]{3}))')


def _kind(kind):
    if kind != 'B44':
        raise ValueError('unknown rare-window kind')


def _address(gram):
    a, b, c = gram
    return (_DIGIT[a] * 36 + _DIGIT[b]) * 36 + _DIGIT[c]


def _size(windows):
    return 1 if windows <= 256 else 2 if windows <= 65536 else 4


def encode(text, kind, slots):
    _kind(kind)
    end = text.find('\0')
    if end == -1:
        end = len(text)
    windows = (end + 255) // 256
    if windows > 0xffffffff:
        raise ValueError('too many RB01 windows')
    size = _size(windows)
    # Dictionary membership supplies exact presence. None is permanent eviction:
    # even a gram covering every window never accumulates more than eight IDs.
    posts = {}
    for wid, start in enumerate(range(0, end, 256)):
        data = text[start:min(start + 319, end)].encode('ascii', 'replace').lower()
        for gram in set(_TRI.findall(data)):
            if gram not in posts:
                posts[gram] = [wid]
            else:
                ids = posts[gram]
                if ids is not None:
                    if len(ids) == 8:
                        posts[gram] = None
                    else:
                        ids.append(wid)

    bits = bytearray(_GRAMS // 8)
    eligible = []
    for gram, ids in posts.items():
        key = _address(gram)
        bits[key >> 3] |= 1 << (key & 7)
        if ids is not None:
            eligible.append((len(ids), key, ids))
    room = _BUDGET - _DIR - _CRC.size
    retained = []
    for freq, key, ids in sorted(eligible):
        cost = _ENTRY.size + freq * size
        if cost > room:
            break  # Candidates are in nondecreasing cost order.
        retained.append((key, ids))
        room -= cost

    directory, payload = bytearray(), bytearray()
    for key, ids in sorted(retained):
        directory.extend(_ENTRY.pack(key, len(payload)))
        for wid in ids:
            payload.extend(wid.to_bytes(size, 'little'))
    body = b''.join((_HEAD.pack(b'RB01', windows, len(retained)), bits, directory, payload))
    return body + _CRC.pack(crc32(body))


def prepare(word, kind, slots):
    _kind(kind)
    if not (isinstance(word, str) and 3 <= len(word) <= 64 and word.isascii() and word.isalnum()):
        return ()
    return tuple(sorted({_address(g) for g in _TRI.findall(word.lower().encode('ascii'))}))


def possible(blob, kind, req):
    """False proves a miss. Missing summary/unsafe query passes; damage is an error."""
    _kind(kind)
    if blob is None:
        return True
    buf = memoryview(blob)
    if not _DIR + _CRC.size <= len(buf) <= _BUDGET:
        raise ValueError('invalid RB01 length')
    magic, windows, count = _HEAD.unpack_from(buf)
    size = _size(windows)
    base = _DIR + count * _ENTRY.size
    end = len(buf) - _CRC.size
    length = end - base
    if (magic != b'RB01' or not count * size <= length <= count * size * min(8, windows)
            or length % size or (not windows and any(buf[_HEAD.size:_DIR]))):
        raise ValueError('invalid RB01 metadata')
    if crc32(buf[:end]) != _CRC.unpack_from(buf, end)[0]:
        raise ValueError('damaged RB01 summary')
    if not req:
        return True

    def present(key):
        return bool(buf[_HEAD.size + (key >> 3)] & (1 << (key & 7)))

    def entry(i):
        key, offset = _ENTRY.unpack_from(buf, _DIR + i * _ENTRY.size)
        if key >= _GRAMS or not present(key) or offset >= length or offset % size or (i == 0 and offset):
            raise ValueError('invalid RB01 directory entry')
        return key, offset

    common = None  # No evidence about location yet, distinct from empty intersection.
    absent = False
    for wanted in req:
        if type(wanted) is not int or not 0 <= wanted < _GRAMS:
            raise ValueError('invalid RB01 requirement')
        absent |= not present(wanted)
        lo, hi = 0, count
        while lo < hi:
            mid = (lo + hi) // 2
            if entry(mid)[0] < wanted:
                lo = mid + 1
            else:
                hi = mid
        if lo == count:
            continue
        key, start = entry(lo)
        if key != wanted:
            continue
        if lo:
            prev, off = entry(lo - 1)
            if prev >= key or off >= start:
                raise ValueError('unordered RB01 directory')
        stop = length
        if lo + 1 < count:
            nxt, stop = entry(lo + 1)
            if nxt <= key:
                raise ValueError('unordered RB01 directory')
        if not size <= stop - start <= min(8, windows) * size:
            raise ValueError('invalid RB01 posting length')
        hits = set()
        previous = -1
        for i in range(base + start, base + stop, size):
            wid = int.from_bytes(buf[i:i + size], 'little')
            if not previous < wid < windows:
                raise ValueError('invalid RB01 window ID')
            hits.add(wid)
            previous = wid
        common = hits if common is None else common & hits
    return not absent and (common is None or bool(common))
