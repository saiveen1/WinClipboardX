"""Isolated P36 codec fixtures. No database, real document or benchmark access."""
from itertools import islice, product
from pathlib import Path
import random
import runpy
import struct
import unittest
import zlib

codec = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools/space_rare_budget.py'))
encode, prepare, possible = (codec[k] for k in ('encode', 'prepare', 'possible'))
ALPHA = 'abcdefghijklmnopqrstuvwxyz0123456789'
DIR = 10 + 5832
CAP = 44 * 1024


def keep(blob, word):
    return possible(blob, 'B44', prepare(word, 'B44', None))


def key(g):
    return ALPHA.index(g[0])*1296 + ALPHA.index(g[1])*36 + ALPHA.index(g[2])


def oracle(text):
    visible = ''.join(c.lower() if c.isascii() else '!' for c in text.partition('\0')[0])
    posts = {}
    for wid, start in enumerate(range(0, len(visible), 256)):
        w = visible[start:start + 319]
        for i in range(len(w) - 2):
            g = w[i:i+3]
            if g.isalnum():
                posts.setdefault(g, set()).add(wid)
    return posts


def sealed(body):
    return body + struct.pack('<I', zlib.crc32(body))


def block(words):
    return ('!' * 100 + words).ljust(256, '!')


class RareBudget(unittest.TestCase):
    def compare_format(self, text):
        """Reconstruct expected selection and every wire byte without codec helpers."""
        posts = oracle(text)
        n = (len(text.partition('\0')[0]) + 255) // 256
        size = next(s for s in (1, 2, 4) if n <= 256**s)
        bits, retained, length = bytearray(5832), {}, DIR + 4
        for g in posts:
            addr = key(g)
            bits[addr // 8] |= 2 ** (addr % 8)
        for g in sorted(posts, key=lambda g: (len(posts[g]), key(g))):
            k = len(posts[g])
            if k > 8 or length + 4 + size*k > CAP:
                break
            length += 4 + size*k
            retained[g] = posts[g]
        directory, data = bytearray(), bytearray()
        for g in sorted(retained, key=key):
            directory.extend(struct.pack('<HH', key(g), len(data)))
            data.extend(b''.join(w.to_bytes(size, 'little') for w in sorted(retained[g])))
        expected = sealed(struct.pack('<4sIH', b'RB01', n, len(retained)) + bits + directory + data)
        blob = encode(text, 'B44', {'ignored': 2})
        self.assertLessEqual(len(blob), CAP)
        self.assertEqual(len(blob), length)
        self.assertEqual(blob, expected)
        return blob, posts, retained

    def test_frequency_overflow_not_partial_posting(self):
        text = ''.join(block('ABC!ABC!xyz' if i < 8 else 'aBc' if i == 8 else 'ABCDE') for i in range(10))
        blob, posts, retained = self.compare_format(text)
        self.assertEqual(len(posts['abc']), 10)
        self.assertNotIn('abc', retained)
        self.assertEqual(len(retained['xyz']), 8)
        self.assertTrue(keep(blob, 'abcde'))  # Only true hit is after the ninth-window eviction.
        self.assertTrue(keep(blob, 'abc'))
        self.assertFalse(keep(blob, 'abcdf'))

    def test_disjoint_postings_and_unknown_gram(self):
        # 'aaa' is too frequent. For 'aaabcd', aab/abc/bcd intersect pairwise,
        # but their three-way intersection is empty: no real match is possible.
        text = ''.join(block('aaa!' + row) for row in ['aab!abc', 'abc!bcd', 'aab!bcd'] + ['']*6)
        blob = encode(text, 'B44', None)
        self.assertTrue(keep(blob, 'aaabc'))
        self.assertFalse(keep(blob, 'aaabcd'))
        self.assertFalse(keep(blob, 'aaabce'))

    def test_budget_omission_and_tie_order(self):
        grams = [''.join(t) for t in islice(product(ALPHA, repeat=3), 12000)]
        text = '!'.join(reversed(grams))
        blob, posts, retained = self.compare_format(text)
        self.assertLess(CAP - len(blob), 5)  # Even the cheapest next posting cannot fit.
        omitted = set(posts) - retained.keys()
        self.assertTrue(omitted)
        self.assertTrue(all(len(posts[g]) <= 2 for g in omitted))
        self.assertTrue(keep(blob, min(omitted, key=key)))
        self.assertFalse(keep(blob, '999'))
        self.assertEqual(blob, encode(text, 'B44', None))

    def test_boundary_fold_and_fallback(self):
        word = 'X' + '9'*62 + 'Z'
        for start in (255, 256, 257):
            text = '🙂'*start + word.lower() + '\0ABC'
            blob, _, retained = self.compare_format(text)
            self.assertEqual(0 in retained['99z'], start == 255)
            self.assertTrue(keep(blob, word))
            self.assertFalse(keep(blob, 'abc'))
            self.assertEqual(blob, encode(text.partition('\0')[0], 'B44', None))
        self.assertTrue(keep(None, 'abc'))
        for text in ('', '\0abc', 'a\udfffbc', 'a🙂bc', 'Kbc'):
            blob = encode(text, 'B44', {})
            for g in ('abc', 'kbc'):
                self.assertFalse(keep(blob, g))
            for word in (None, '', 'ab', 'a%b', 'x_y', 'abK', 'abc\0d', 'x'*65):
                self.assertEqual(prepare(word, 'B44', {}), ())
                self.assertTrue(keep(blob, word))

    def test_seeded_small_reference_predicate(self):
        rng = random.Random(36044)
        words = [''.join(rng.choices('abc123', k=rng.randint(3, 8))) for _ in range(90)]
        text = ''.join(block('!'.join(rng.sample(words, 12))) for _ in range(23))
        blob, posts, retained = self.compare_format(text)
        for word in words + ['abc123', 'c123c', '32ab', 'z2x']:
            grams = {word[i:i+3] for i in range(len(word)-2)}
            known = [retained[g] for g in grams if g in retained]
            expected = grams <= posts.keys() and (not known or bool(set.intersection(*known)))
            self.assertEqual(keep(blob, word), expected)

    def test_compact_id_boundaries(self):
        for n in (256, 257):
            blob, _, retained = self.compare_format('!'*(256*(n-1)) + block('abc'))
            self.assertEqual(retained['abc'], {n-1})
            self.assertTrue(keep(blob, 'abc'))
        # Exercise large-window decoding without scanning a 16 MiB fixture.
        bits = bytearray(5832)
        bits[0] = 1  # aaa, address zero
        for n, size in ((65536, 2), (65537, 4)):
            body = struct.pack('<4sIH', b'RB01', n, 1) + bits + bytes(4)
            self.assertTrue(keep(sealed(body + (n-1).to_bytes(size, 'little')), 'aaa'))
            self.assertEqual(codec['_size'](n), size)

    def test_corrupt_summary_never_a_negative(self):
        good = encode(block('aaa!abc') + block('abc'), 'B44', None)
        for bad in (b'', good[:-1], good+b'!', good[:-1]+bytes([good[-1]^1]), bytes(CAP+1)):
            for word in ('abc', None):
                with self.assertRaises(ValueError):
                    keep(bad, word)
        for at, value in [(0, 0), (8, 255), (10, 0), (DIR+2, 1), (DIR+4, 0),
                          (DIR+6, 0), (len(good)-5, 0), (len(good)-5, 2)]:
            body = bytearray(good[:-4])
            body[at] = value
            # Query both the absent bit (or directory neighbor) and malformed
            # touched posting. A negative answer must not hide a parser failure.
            with self.assertRaises(ValueError):
                possible(sealed(body), 'B44', (0, key('abc')))
        for req in ((-1,), (46656,), (False,)):
            with self.assertRaises(ValueError):
                possible(good, 'B44', req)


if __name__ == '__main__':
    unittest.main()
