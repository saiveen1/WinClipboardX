"""Isolated P35 checks; no files/databases are opened other than the codec source."""
from itertools import product
from pathlib import Path
import random
import runpy
import struct
import unittest
import zlib

codec = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools/space_sparse_windows.py'))
encode, prepare, possible = (codec[name] for name in ('encode', 'prepare', 'possible'))
ALPHABET = 'abcdefghijklmnopqrstuvwxyz0123456789'
WIDTHS = (4096, 1024, 256)


def oracle(text, width):
    visible = ''.join(c.lower() if c.isascii() else '!' for c in text.partition('\0')[0])
    windows = []
    for i in range(0, len(visible), width):
        window = visible[i:i + width + 63]
        windows.append({window[j:j+3] for j in range(len(window)-2) if window[j:j+3].isalnum()})
    return windows


def decode(case, blob, width):
    """Independent reader: account for every byte and the exact posting choice."""
    magic, actual, n, k, length = struct.unpack_from('<4sHIHI', blob)
    case.assertEqual((magic, actual), (b'SW01', width))
    case.assertEqual(len(blob), 16 + 6*k + length + 4)
    case.assertEqual(int.from_bytes(blob[-4:], 'little'), zlib.crc32(blob[:-4]))
    size = next(s for s in (1, 2, 3, 4) if n <= 256**s)
    start = 16 + 6*k
    entries = list(struct.iter_unpack('<HI', blob[16:start]))
    windows, modes = [set() for _ in range(n)], {}
    prev, consumed = -1, 0
    for i, (address, tag) in enumerate(entries):
        case.assertLess(prev, address)
        case.assertLess(address, 46656)
        prev = address
        gram = ''.join(ALPHABET[address // divisor % 36] for divisor in (1296, 36, 1))
        off = tag % 2**31
        stop = entries[i+1][1] % 2**31 if i+1 < k else length
        case.assertEqual(off, consumed)
        case.assertGreater(stop, off)
        consumed = stop
        data = blob[start+off:start+stop]
        modes[gram] = tag >= 2**31
        if modes[gram]:
            mask = int.from_bytes(data, 'little')
            case.assertLess(mask.bit_length(), n+1)
            ids = [w for w in range(n) if mask & (1 << w)]
        else:
            ids = [int.from_bytes(data[j:j+size], 'little') for j in range(0, len(data), size)]
            case.assertEqual(ids, sorted(set(ids)))
        case.assertTrue(ids)
        case.assertEqual(modes[gram], (n+7)//8 <= len(ids)*size)
        case.assertEqual(len(data), min((n+7)//8, len(ids)*size))
        for w in ids:
            windows[w].add(gram)
    case.assertEqual(consumed, length)
    return windows, modes


class SparseWindows(unittest.TestCase):
    def test_full_alphabet(self):
        grams = [''.join(g) for g in product(ALPHABET, repeat=3)]
        text = '!'.join(grams)
        windows, _ = decode(self, encode(text, 'W4096', {}), 4096)
        self.assertEqual(windows, oracle(text, 4096))
        for address, word in enumerate(grams):
            self.assertEqual(prepare(word, 'W4096', None), (address,))

    def test_sparse_dense_tie_and_mixed_intersection(self):
        # 257 windows => 2-byte IDs and 33-byte bitmaps. Exercise ID 256,
        # non-byte-aligned bitmaps and both positive/negative mixed lookups.
        blocks = ['!'*100 + 'abc!' + ('bcd!' if i in (23, 256) else '!!!!') +
                  ('cde!' if i == 256 else '!!!!') + ('def!' if i == 23 else '!!!!') + '!'*140
                  for i in range(257)]
        blob = encode(''.join(blocks), 'W256', None)
        windows, modes = decode(self, blob, 256)
        self.assertEqual(windows, oracle(''.join(blocks), 256))
        self.assertEqual(modes, {'abc': True, 'bcd': False, 'cde': False, 'def': False})
        for word, expected in [('abcde', True), ('abcdef', False), ('zz9', False)]:
            self.assertEqual(possible(blob, 'W256', prepare(word, 'W256', None)), expected)
        # Exactly two one-byte IDs in sixteen windows: dense wins the tie.
        text = ('!'*100 + 'xyz' + '!'*153)*2 + '!'*(14*256)
        self.assertEqual(decode(self, encode(text, 'W256', {}), 256)[1], {'xyz': True})

    def test_seeded_full_window_equivalence(self):
        rng = random.Random(35135)
        for width in WIDTHS:
            kind = 'W'+str(width)
            text = ''.join(rng.choices('aABbC09zF_!%Kß🙂\udfff', k=13*width+29))
            text += 'q\0hiddenABC'
            ref = oracle(text, width)
            blob = encode(text, kind, {'zzz': 511})
            self.assertEqual(decode(self, blob, width)[0], ref)
            self.assertEqual(blob, encode(text.partition('\0')[0], kind, None))
            for _ in range(160):
                word = ''.join(rng.choices('aBbC09zF', k=rng.randrange(3, 10)))
                grams = {word[i:i+3].lower() for i in range(len(word)-2)}
                self.assertEqual(possible(blob, kind, prepare(word, kind, {})), any(grams <= w for w in ref))

    def test_boundary_and_separated_grams(self):
        word = 'X' + '0'*62 + 'z'
        for width in WIDTHS:
            kind = 'W'+str(width)
            for start in (width-1, width, width+1):
                text = '🙂'*start + word.swapcase()
                blob = encode(text, kind, None)
                ref = oracle(text, width)
                self.assertEqual(decode(self, blob, width)[0], ref)
                self.assertEqual('00z' in ref[0], start == width-1)
                self.assertTrue(possible(blob, kind, prepare(word, kind, None)))
            for sep, expected in [('!', True), ('!'*(width+63), False)]:
                text = sep.join(('abC', 'Bcd', 'cDE'))
                self.assertNotIn('abcde', text.lower())
                self.assertEqual(possible(encode(text, kind, None), kind,
                                          prepare('ABCDE', kind, None)), expected)

    def test_empty_missing_and_independent_fallback(self):
        for width in WIDTHS:
            kind = 'W'+str(width)
            req = prepare('abc', kind, {})
            self.assertTrue(possible(None, kind, req))
            for text in ('', '\0abc', 'a🙂bc', 'ab\udfffC', 'Kbc'):
                blob = encode(text, kind, None)
                self.assertFalse(possible(blob, kind, req))
                self.assertFalse(possible(blob, kind, prepare('kbc', kind, None)))
                self.assertTrue(possible(blob, kind, None))
                for word in (None, '', 'x', '42', 'A_B', 'a%b', 'abK', 'ßab', 'abc\0d', 'a'*65):
                    self.assertEqual(prepare(word, kind, {}), ())
                    self.assertTrue(possible(blob, kind, prepare(word, kind, {})))

    def test_invalid_blob_is_error_not_negative(self):
        blob = encode('abc!xyz', 'W256', None)
        req = prepare('abc', 'W256', None)
        with self.assertRaises(ValueError):
            possible(blob, 'W1024', req)
        bad = [blob[:i] for i in range(len(blob))] + [blob+b'!']
        for i in range(len(blob)):
            changed = bytearray(blob)
            changed[i] ^= 1
            bad.append(changed)
        for raw in bad:
            for r in (req, (), None):
                with self.assertRaises(ValueError):
                    possible(raw, 'W256', r)
        # Well-checksummed but malformed fixtures: bad magic, width, count,
        # length, dense offset and padding. Check framing separately from CRC.
        for index, value in [(0, 0), (4, 1), (6, 0), (10, 3), (12, 1), (18, 1), (28, 128)]:
            changed = bytearray(blob[:-4])
            changed[index] = value
            with self.assertRaises(ValueError):
                possible(changed + struct.pack('<I', zlib.crc32(changed)), 'W256', req)
        # A duplicate directory key cannot hide the preceding key. Sparse
        # IDs must be in range and strictly increasing even with a valid CRC.
        duplicate = bytearray(blob[:-4])
        duplicate[22:24] = duplicate[16:18]
        with self.assertRaises(ValueError):
            possible(duplicate + struct.pack('<I', zlib.crc32(duplicate)), 'W256', req)
        sparse = encode(('!'*100 + 'abc' + '!'*153)*2 + '!'*(22*256), 'W256', None)
        for invalid_id in (0, 24):
            changed = bytearray(sparse[:-4])
            changed[-1] = invalid_id
            with self.assertRaises(ValueError):
                possible(changed + struct.pack('<I', zlib.crc32(changed)), 'W256', req)


if __name__ == '__main__':
    unittest.main()
