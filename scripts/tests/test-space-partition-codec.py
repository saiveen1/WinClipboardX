"""P34 isolated codec checks. No retained reference or live database access."""
from itertools import product
from pathlib import Path
import runpy
import sqlite3
from types import SimpleNamespace
import unittest
import zlib

TOOLS = Path(__file__).resolve().parents[2] / 'tools'
codec = SimpleNamespace(**runpy.run_path(str(TOOLS / 'space_partition_codec.py')))
p33 = SimpleNamespace(**runpy.run_path(str(TOOLS / 'space_gram_diagnostic.py')))
p32 = SimpleNamespace(**runpy.run_path(str(TOOLS / 'space_long_blocks.py')))


class PartitionCodec(unittest.TestCase):
    def test_dense_full_address_space(self):
        alphabet = 'abcdefghijklmnopqrstuvwxyz0123456789'
        visible = 'abABC09!a99 abc 000 AAA Z9Z 99Z'.lower()
        blob = codec.encode(visible.upper() + '\0qqq', 'D', {})
        self.assertEqual(len(blob), 5832)
        all_grams = []
        for pos, letters in enumerate(product(alphabet, repeat=3)):
            word = ''.join(letters)
            all_grams.append(word)
            req = codec.prepare(word, 'D', {})
            self.assertEqual(req, ((pos // 8, 1 << (pos % 8)),))
            self.assertEqual(codec.possible(blob, 'D', req), word in visible)
        self.assertEqual(codec.encode(' '.join(all_grams), 'D', {}), b'\xff' * 5832)
        # Unique trigram straddling the encoder's internal scan batch.
        blob = codec.encode('!' * 65535 + 'Q7T', 'D', {})
        self.assertTrue(codec.possible(blob, 'D', codec.prepare('q7t', 'D', {})))

    def test_dense_separated_grams_and_same_partition_constraint(self):
        word = 'abcdef'
        for sep, partition_keeps in [('!', True), ('!' * 900, False)]:
            text = sep.join(('abc', 'bcd', 'cde', 'def'))
            self.assertNotIn(word, text)
            for kind, expected in [('D', True), ('P', partition_keeps)]:
                self.assertEqual(codec.possible(codec.encode(text, kind, {}), kind,
                                                codec.prepare(word, kind, {})), expected)
        # Small P bases are not deduplicated, even when their bitmaps are equal.
        self.assertEqual(codec.encode('!!', 'P', {}), bytes(2 * 5832))

    def test_native_like_crossings_64_code_points_and_overlap_limit(self):
        db = sqlite3.connect(':memory:')
        self.addCleanup(db.close)
        word = 'q' + 'a' * 62 + '7'
        slots = {'qaa': 0, 'aa7': 511}
        for kind, width, size in [('P', 128, 5832), ('H', 256, 96)]:
            req = codec.prepare(word, kind, slots)
            for start in (width-1, width, width+1, 960):
                text = '🙂' * start + word.upper() + '.' * (1024-start-len(word))
                self.assertEqual(db.execute('SELECT ? LIKE ?', (text, '%'+word+'%')).fetchone(), (1,))
                blob = codec.encode(text+'\0'+word, kind, slots)
                self.assertTrue(codec.possible(blob, kind, req))
                # First original window ends at width+63 (exclusive).
                self.assertEqual(codec.possible(blob[:size], kind, req), start == width-1)
                if kind == 'P':
                    self.assertEqual(len(blob), 8 * 5832)

    def test_boundaries_empty_missing_summary_and_fallback(self):
        slots = {'abc': 0, 'kin': 1, 'kbc': 2}
        for kind, size in [('D', 5832), ('P', 5832), ('H', 96)]:
            check = lambda text, word: codec.possible(codec.encode(text, kind, slots), kind,
                                                      codec.prepare(word, kind, slots))
            self.assertEqual(codec.encode('\0ABC', kind, slots), b'')
            self.assertFalse(check('irrelevant\0ABC', 'abc'))
            self.assertTrue(check('aBC\0other', 'abc'))
            for text, word in [('a🙂bc', 'abc'), ('a\ud800bc', 'abc'), ('Kind', 'kin'), ('Kbc', 'kbc')]:
                self.assertFalse(check(text, word))
            self.assertTrue(codec.possible(None, kind, codec.prepare('abc', kind, slots)))
            self.assertFalse(check('', 'abc'))
            for word in ('', 'ab', 'a_c', '%AB', 'abc\0d', 'Kind', 'a'*65, None):
                self.assertTrue(check('', word))
            for req in ((), codec.prepare('abc', kind, slots)):
                with self.assertRaises(ValueError):
                    codec.possible(bytes(size+1), kind, req)
        self.assertTrue(codec.possible(b'', 'H', codec.prepare('abc', 'H', {})))
        self.assertFalse(codec.possible(b'', 'H', codec.prepare('abcd', 'H', {})))

    def test_paired_layout_and_first_occurrences(self):
        slots = {'abc': 511}
        # Same tri mask but different quads; identical first/third full pair.
        def block(tail):
            return '!'*100 + 'ABC' + tail + '!'*152
        text = block('d') + block('7') + block('d')
        masks = p32.block_masks(text, slots)
        pairs = []
        for i in range(0, len(text), 256):
            window = text[i:i+319].lower()
            grams = [window[j:j+4] for j in range(len(window)-3)]
            bits = 0
            for gram in grams:
                if gram.isascii() and gram.isalnum():
                    bits |= 1 << (zlib.crc32(gram.encode()) & 255)
            k = i // 256 * 64
            pairs.append(masks[k:k+64] + bits.to_bytes(32, 'little'))
        self.assertEqual(pairs[0], pairs[2])
        self.assertNotEqual(pairs[0], pairs[1])
        self.assertEqual(codec.encode(text, 'H', slots), pairs[0] + pairs[1])

    def test_collision_and_p33_diagnostic_equivalence(self):
        slots = {'abc': 17, 'con': 0, 'urn': 511}
        bucket = zlib.crc32(b'abcd') & 255
        decoy = next(s for i in range(10000) if zlib.crc32((s := f'{i:04d}').encode()) & 255 == bucket)
        req = codec.prepare('abcd', 'H', slots)
        collision = 'abc ' + decoy
        separated = 'ABC' + '-'*500 + decoy
        self.assertNotIn('bcd', collision)
        self.assertTrue(codec.possible(codec.encode(collision, 'H', slots), 'H', req))
        self.assertFalse(codec.possible(codec.encode(separated, 'H', slots), 'H', req))
        for text in (collision, separated, '', 'x'*255+'CONNECTION', 'abcd\0return', 'KRETURN',
                     '🙂'*511+'FUNC\udfffTION', 'abc bcd', '!'*318+'turn'):
            blob = codec.encode(text, 'H', slots)
            for word in ('abcd', 'abc', 'xyz', 'return', 'FUNCTION', 'connect', 'connection', 'no%', 'a'*65):
                expected = p33.evaluate(text, p33.plan(word, slots))[0][-1]
                self.assertEqual(codec.possible(blob, 'H', codec.prepare(word, 'H', slots)), expected)


if __name__ == '__main__':
    unittest.main()
