"""Synthetic SQLite-oracle and bounded-stream checks; no business data."""
import runpy
import sqlite3
import unittest
import zlib
from pathlib import Path

probe = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools' / 'space_stream_predicate.py'))
match_blob = probe['match_blob']


class PredicateTests(unittest.TestCase):
    def setUp(self):
        self.db = sqlite3.connect(':memory:')
        self.addCleanup(self.db.close)

    def check_oracle(self, text, needle):
        expected, = self.db.execute('SELECT ? LIKE ?', (text, '%' + needle + '%')).fetchone()
        raw = text.encode('utf-16le')
        blob = zlib.compress(raw)
        for streaming in (False, True):
            hit, count = match_blob(blob, needle, streaming)
            self.assertEqual(hit, bool(expected))
            self.assertLessEqual(count, len(raw))
            if not streaming or not hit and '\0' not in text:
                self.assertEqual(count, len(raw))

    def test_sqlite_equivalence(self):
        cases = [
            ('ConNEct' + 'x' * 100, 'connect'),
            ('x' * 100 + 'ConNEct' + 'x' * 100, 'connect'),
            ('x' * 100 + 'ConNEct', 'connect'),
            ('x' * 8190 + 'ConNEct', 'connect'),
            ('x' * 8191 + '🙂ConNEct', 'connect'),
            ('x\0CONNECT', 'connect'), ('ConNEct\0x', 'connect'),
            ('Kſİı', 'ksi'), ('K', 'k'), ('ſ', 's'), ('İ', 'i'), ('ı', 'i'),
            ('\u4100\u0042', 'a'), ('x' * 1000000, 'abc'),
            ('ABC' + 'x' * 1000000, 'abc'), ('abc', 'A' * 64),
        ]
        for text, needle in cases:
            self.check_oracle(text, needle)

    def test_early_exit_and_integrity_boundary(self):
        raw = ('abc' + 'x' * 1000000).encode('utf-16le')
        blob = zlib.compress(raw)
        self.assertLess(match_blob(blob, 'abc')[1], len(raw))
        self.assertEqual(match_blob(blob, 'abc', False), (True, len(raw)))
        self.assertTrue(match_blob(blob[:-4], 'abc')[0])
        with self.assertRaises((ValueError, zlib.error)):
            match_blob(blob[:-4], 'abc', False)
        nul_blob = zlib.compress(('\0' + 'x' * 1000000).encode('utf-16le'))
        self.assertEqual(match_blob(nul_blob[:-4], 'abc')[0], False)

    def test_invalid_and_corrupt(self):
        valid = zlib.compress('hello'.encode('utf-16le'))
        for args in ((valid, ''), (valid, 'x' * 65), (valid, 'a%'),
                     (valid, 'é'), (bytearray(valid), 'x'), (valid, 'x', 1)):
            with self.assertRaisesRegex(ValueError, '^unsupported predicate arguments$'):
                match_blob(*args)
        broken = [b'', b'bad header', valid[:-1], valid[:-4] + b'\0\0\0\0',
                  zlib.compress(b'x'), zlib.compress(b'\x00\xd8')]
        for blob in broken:
            for streaming in (False, True):
                with self.assertRaises((ValueError, UnicodeError, zlib.error)):
                    match_blob(blob, 'xyz', streaming)

    def test_bounded_input_and_multichunk(self):
        # Incompressible deterministic data makes the input span many chunks;
        # ASCII UTF-16 text remains valid and has no target or NUL.
        import random
        rng = random.Random(1234)
        text = ''.join(chr(97 + rng.randrange(20)) for _ in range(200000))
        blob = zlib.compress(text.encode('utf-16le'), 0)
        self.assertGreater(len(blob), probe['INPUT_CHUNK'] * 10)
        self.assertEqual(match_blob(blob, 'ZZZZ'), (False, len(text) * 2))
        self.check_oracle(text + 'ZzZz', 'zzzz')


if __name__ == '__main__':
    unittest.main()
