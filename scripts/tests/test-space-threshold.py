"""P32 isolated in-memory checks; no reference, active store, or filesystem derivatives."""
from functools import partial
from pathlib import Path
import runpy
import sqlite3
from types import SimpleNamespace
import unittest
import zlib

TOOLS = Path(__file__).resolve().parents[2] / 'tools'
d = SimpleNamespace(**runpy.run_path(str(TOOLS / 'space_index_disk_trial.py')))
blocks = runpy.run_path(str(TOOLS / 'space_long_blocks.py'))
p32 = runpy.run_path(str(TOOLS / 'space_threshold_trial.py'))
NEW, OLD = p32['EXPANDED'], blocks['LONG_BYTES']
SLOTS = {'con': 0, 'ect': 1}


class Threshold(unittest.TestCase):
    def database(self, encoding='UTF-16le'):
        db = sqlite3.connect(':memory:')
        self.addCleanup(db.close)
        db.execute("PRAGMA encoding='" + encoding + "'")
        db.executescript('''CREATE TABLE history_items(id INTEGER PRIMARY KEY,item_kind TEXT,text_content TEXT,
                            image_rel_path TEXT,thumb_rel_path TEXT);
                            CREATE VIRTUAL TABLE history_fts USING fts5(search_terms);
                            CREATE TABLE favorites(id INTEGER PRIMARY KEY,item_kind TEXT,text_content TEXT);''')
        return db

    def test_covered_native_positive_audit_is_not_vacuous(self):
        audit = runpy.run_path(str(TOOLS / 'space_gram_positive_audit.py'))['run']
        db = self.database()
        text = '🙂'*255 + 'ConNection\0return' + 'x'*131072
        db.executemany("INSERT INTO history_items(item_kind,text_content) VALUES('text',?)", [(text,), ('function',)])
        events = []
        def witness(window, word, slots):
            self.assertLessEqual(len(window), 319)
            return word in window
        audit(db, SLOTS, {'witness_possible': witness}, lambda _, **r: events.append(r))
        self.assertEqual(events, [{'docs': 1, 'verified_hits': dict(connect=1, connection=1, function=0, **{'return':0})}])
        with self.assertRaisesRegex(ValueError, 'native true witness excluded'):
            audit(db, SLOTS, {'witness_possible': lambda *_: False}, lambda *_: None)

    def test_strict_raw_boundaries(self):
        for encoding in ('UTF-8', 'UTF-16le', 'UTF-16be'):
            db = self.database(encoding)
            # Both literal lengths and NUL-terminated visible lengths would misclassify some rows.
            exact = ['con' + '-' * (NEW//2-3), 'con\0' + '-' * (NEW//2-4), '🙂' * (NEW//4)]
            rows = [(s,) for text in exact for s in (text[:-1], text, text+'x')]
            rows.append(('\0' + 'x' * (NEW//2),))
            db.executemany("INSERT INTO history_items(item_kind,text_content) VALUES('text',?)", rows)
            blocks['build'](db, SLOTS, unique=True, threshold=NEW)
            masks = dict(db.execute('SELECT doc,masks FROM trial_long_blocks'))
            self.assertEqual(set(masks), {3, 6, 9, 10})
            self.assertEqual(masks[6], (1).to_bytes(64, 'little'))
            self.assertEqual(masks[9], bytes(64))
            self.assertEqual(masks[10], b'')

    def test_fused_threshold_transitions_and_drop(self):
        for threshold in (NEW, OLD):
            db = self.database()
            db.execute('CREATE TABLE trial_bitmap(doc INTEGER PRIMARY KEY,bits BLOB)')
            blocks['setup'](db)
            db.execute("INSERT INTO history_items(id,item_kind) VALUES(1,'text')")
            exact = 'con\0' + '-'*(threshold//2-4)
            for text, eligible in ((exact, False), (exact+'x', True), ('ect', False), ('\0'+exact, True)):
                db.execute('UPDATE history_items SET text_content=?', (text,))
                d.fused_update(db, 1, SLOTS, blocks, threshold=threshold)
                expected = d.summary_oracle(text, SLOTS, blocks, threshold=threshold)
                self.assertEqual(expected[1] is not None, eligible)
                d.verify_maintenance(db, 1, expected)
            db.execute('DELETE FROM history_items')
            d.fused_update(db, 1, SLOTS, blocks, threshold=threshold)
            d.verify_maintenance(db, 1, (None, None))

    def test_same_masks_and_native_results_across_arms(self):
        stores = {arm: self.database() for arm in 'AIBC'}
        for arm, db in stores.items():
            db.executemany("INSERT INTO history_items(item_kind,text_content) VALUES('text',?)", [
                ('con'+'-'*400+'ect\0'+'-'*(NEW//2),),  # document passes; new blocks can exclude it
                ('-'*254+'CONNECT\0'+'-'*(NEW//2),),  # crosses a window; must still pass
                ('\0'+'connect'*(OLD//14+1),), ('connect',)])
            db.execute("INSERT INTO history_items(item_kind,image_rel_path) VALUES('image','connect')")
            db.execute("INSERT INTO history_fts(rowid,search_terms) VALUES(3,'connect')")
            db.commit()
            if arm == 'A':
                continue
            threshold = OLD if arm == 'B' else NEW
            slots, _ = d.build_index(db, fixed_slots=SLOTS, defer_over_bytes=None if arm == 'I' else threshold)
            writer = None if arm == 'I' else partial(d.fused_update, blocks=blocks, threshold=threshold)
            blocks['build'](db, slots, unique=True, threshold=threshold, maintain=writer)
            if arm != 'I':
                d.compress(db)
                db.create_function('inflate_text', 1, lambda b: zlib.decompress(b).decode('utf-16le'))
        totals = p32['coverage'](stores, SLOTS, blocks, d)
        self.assertEqual([totals[k]['docs'] for k in ('old','incremental','expanded')], [1,2,3])
        for word in ('con','connect','connection'):
            required = d.selected_slots(word, SLOTS, True)
            expected = stores['A'].execute(d.sql('A',word,None,'ids'), d.args(word)).fetchall()
            for arm in 'IBC':
                stores[arm].create_function('long_possible', 1, partial(blocks['possible'], required=required))
                stmt = d.sql('I' if arm == 'I' else 'B',word,required,'ids',long_blocks=True)
                self.assertEqual(stores[arm].execute(stmt, d.args(word)).fetchall(), expected)
        stores['B'].execute('INSERT INTO trial_long_blocks VALUES(1,zeroblob(64))')
        with self.assertRaises(ValueError):  # Extra control coverage must never pass a totals-only check.
            p32['coverage'](stores, SLOTS, blocks, d)


if __name__ == '__main__':
    unittest.main()
