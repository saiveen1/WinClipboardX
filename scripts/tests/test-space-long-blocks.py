"""Isolated in-memory checks for P28–P30; no real store or filesystem writes."""
from itertools import combinations
import runpy
import sqlite3
import unittest
from pathlib import Path

trial = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools' / 'space_long_blocks.py'))
SLOTS = {'con': 0, 'onn': 7, 'nne': 8, 'nec': 300, 'ect': 511, 'xyz': 5}


class LongBlocks(unittest.TestCase):
    def test_windows_and_fallback(self):
        masks = trial['block_masks']('🙂' * 255 + 'ConNecT', SLOTS)
        self.assertEqual(len(masks), 128)
        self.assertEqual(trial['possible'](masks[:64], [0, 7, 8, 300, 511]), 1)
        self.assertEqual(trial['possible'](trial['block_masks']('con' + '-' * 320 + 'xyz', SLOTS), [0, 5]), 0)
        self.assertEqual(trial['possible'](trial['block_masks']('con\0xyz', SLOTS), [5]), 0)
        self.assertEqual(trial['possible'](trial['block_masks']('éCoN-xyz', SLOTS), [0, 5]), 1)
        self.assertEqual(trial['possible'](None, [0]), 1)
        self.assertEqual(trial['possible'](b'', []), 1)
        self.assertEqual(trial['possible'](b'', [0]), 0)
        self.assertEqual(trial['possible'](trial['block_masks']('con-onn', SLOTS), [0, 7]), 1)
        for required in ([], [0]):
            with self.assertRaises(ValueError):
                trial['possible'](b'bad', required)
        with self.assertRaises(ValueError):
            trial['possible'](b'', [512])

    def test_stable_unique_and_existential_equivalence(self):
        def window(token):
            return ('-' * 100 + token).ljust(256, '-')
        text = ''.join(map(window, ('xyz', 'connect', 'xyz', '', 'connect')))
        dense = trial['block_masks'](text, SLOTS)
        compact = trial['block_masks'](text, SLOTS, unique=True)
        masks = [dense[n:n + 64] for n in range(0, len(dense), 64)]
        self.assertEqual(masks, [masks[0], masks[1], masks[0], bytes(64), masks[1]])
        self.assertEqual(compact, masks[0] + masks[1] + bytes(64))
        for size in range(len(SLOTS) + 1):
            for required in combinations(SLOTS.values(), size):
                self.assertEqual(trial['possible'](dense, required), trial['possible'](compact, required))

    def test_union_is_exact_even_for_empty_or_overlapping_windows(self):
        union = trial['document_mask']
        self.assertEqual(union(b''), bytes(64))
        self.assertEqual(union(bytes(128)), bytes(64))
        with self.assertRaises(ValueError):
            union(bytes(65))
        for text in ('', '!' * 1024, '\0connect', 'CoN\0xYz',
                     '🙂' * 255 + 'CoNnEcT' + '-' * 320 + 'xYz',
                     ('connect' + '-' * 249) * 4, 'coñn-XY-Z'):
            visible = text.partition('\0')[0].lower()
            expected = sum(1 << slot for gram, slot in SLOTS.items() if gram in visible)
            for unique in (False, True):
                masks = trial['block_masks'](text, SLOTS, unique=unique)
                self.assertEqual(union(masks), expected.to_bytes(64, 'little'))

    def test_unique_maintenance(self):
        db = sqlite3.connect(':memory:')
        try:
            db.execute('CREATE TABLE history_items(id INTEGER PRIMARY KEY, item_kind TEXT, text_content)')
            tail = '\0' + 'a' * (1048576 // 2)
            db.execute("INSERT INTO history_items VALUES(1,'text',?)", ('xyz-' * 256 + tail,))
            summary = lambda: db.execute('SELECT masks FROM trial_long_blocks WHERE doc=1').fetchone()
            trial['build'](db, SLOTS, unique=True)
            self.assertEqual(summary(), (trial['block_masks']('xyz', SLOTS),))
            db.execute('UPDATE history_items SET text_content=?', ('con-' * 256 + tail,))
            trial['update'](db, 1, SLOTS, unique=True)
            self.assertEqual(summary(), (trial['block_masks']('con', SLOTS),))
            db.execute('DELETE FROM history_items')
            trial['update'](db, 1, SLOTS, unique=True)
            self.assertIsNone(summary())
        finally:
            db.close()

    def test_build_and_maintenance(self):
        for encoding in ('UTF-8', 'UTF-16le', 'UTF-16be'):
            with self.subTest(encoding=encoding):
                db = sqlite3.connect(':memory:')
                try:
                    db.execute("PRAGMA encoding='" + encoding + "'")
                    db.execute('CREATE TABLE history_items(id INTEGER PRIMARY KEY, item_kind TEXT, text_content)')
                    threshold = 'a' * (1048576 // 2)
                    db.executemany('INSERT INTO history_items VALUES(?,?,?)', [
                        (1, 'text', threshold),
                        (2, 'text', threshold + 'con'),
                        (3, 'image', threshold + 'con'),
                        (4, 'text', sqlite3.Binary(b'x' * 1048580)),
                        (5, 'text', '\0' + threshold),
                        (6, 'text', '🙂' * 262145),
                    ])
                    trial['build'](db, SLOTS)
                    self.assertFalse(db.in_transaction)
                    self.assertEqual(db.execute('SELECT doc FROM trial_long_blocks ORDER BY doc').fetchall(), [(2,), (5,), (6,)])
                    self.assertEqual(db.execute('SELECT masks FROM trial_long_blocks WHERE doc=5').fetchone()[0], b'')
                    summary = lambda: db.execute('SELECT masks FROM trial_long_blocks WHERE doc=2').fetchone()
                    self.assertEqual(trial['possible'](summary()[0], [0]), 1)
                    db.execute('UPDATE history_items SET text_content=? WHERE id=2', (threshold,))
                    trial['update'](db, 2, SLOTS)
                    self.assertIsNone(summary())
                    db.execute('UPDATE history_items SET text_content=? WHERE id=2', (threshold + 'xyz',))
                    trial['update'](db, 2, SLOTS)
                    self.assertEqual(trial['possible'](summary()[0], [0]), 0)
                    self.assertEqual(trial['possible'](summary()[0], [5]), 1)
                    db.execute('DELETE FROM history_items WHERE id=2')
                    trial['update'](db, 2, SLOTS)
                    self.assertIsNone(summary())
                    self.assertEqual(trial['possible'](None, [5]), 1)
                    trial['build'](db, SLOTS)
                    self.assertEqual(db.execute('SELECT doc FROM trial_long_blocks ORDER BY doc').fetchall(), [(5,), (6,)])
                finally:
                    db.close()


if __name__ == '__main__':
    unittest.main()
