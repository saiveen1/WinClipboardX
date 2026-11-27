"""P35 protocol regressions, in-memory only; not retained-reference coverage."""
from itertools import permutations
from pathlib import Path
import runpy
import sqlite3
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zlib

TOOLS = Path(__file__).resolve().parents[2] / 'tools'
d = SimpleNamespace(**runpy.run_path(str(TOOLS / 'space_index_disk_trial.py')))
p = SimpleNamespace(**runpy.run_path(str(TOOLS / 'space_partition_trial.py')))
codec = p.dispatch(runpy.run_path(str(TOOLS / 'space_sparse_windows.py')),
                   runpy.run_path(str(TOOLS / 'space_partition_codec.py')))
blocks = runpy.run_path(str(TOOLS / 'space_long_blocks.py'))


class PartitionTrial(unittest.TestCase):
    def setUp(self):
        self.db = sqlite3.connect(':memory:')
        self.addCleanup(self.db.close)
        self.db.executescript("""
        PRAGMA encoding='UTF-16le';
        CREATE TABLE history_items(id INTEGER PRIMARY KEY,item_kind,text_content,text_z,image_rel_path,thumb_rel_path);
        CREATE VIRTUAL TABLE history_fts USING fts5(term);
        CREATE TABLE trial_long_blocks(doc INTEGER PRIMARY KEY,masks);
        CREATE TABLE trial_bitmap(doc INTEGER PRIMARY KEY,bits);
        CREATE TABLE extra(doc INTEGER PRIMARY KEY,bits BLOB NOT NULL);
        """)

    def test_sql_callback_order_fallback_and_independent_routes(self):
        db = self.db
        word = 'function'
        calls = []
        def fn(label, op):
            def traced(value):
                calls.append(label)
                return op(value)
            return traced
        db.create_function('long_possible', 1, fn('block',lambda b: int(b != b'no')))
        db.create_function('extra_possible', 1, fn('extra',lambda b: int(b != b'no')))
        db.create_function('inflate_text', 1, fn('inflate',lambda b: zlib.decompress(b).decode('utf-16le')))
        stmt = d.sql('B', word, (0,), 'count', restrict=True, long_blocks=True, extra=True)
        def check(key, expected, trace):
            calls.clear()
            self.assertEqual(db.execute(stmt, d.args(word,key)).fetchone(), (expected,))
            self.assertEqual(calls, trace)
        packed = zlib.compress(word.encode('utf-16le'))
        for i in range(1,8):
            db.execute("INSERT INTO history_items VALUES(?,'text',?,?,?,NULL)",
                       (i, word if i == 5 else None, None if i == 5 else packed, word if i == 7 else None))
            db.execute('INSERT INTO trial_bitmap VALUES(?,?)', (i, b'\x01'+bytes(63)))
        db.execute("INSERT INTO trial_long_blocks VALUES(1,?)", (b'no',))
        db.executemany('INSERT INTO extra VALUES(?,?)', [(1,b'yes'),(2,b'no'),(3,b'yes'),(5,b'no'),(6,b'no'),(7,b'no')])
        db.execute("INSERT INTO history_fts(rowid,term) VALUES(6,'function')")
        check(1,0,['block']); check(2,0,['block','extra']); check(3,1,['block','extra','inflate'])
        check(4,1,['block','inflate']); check(5,1,['block']); check(6,1,[])
        check(7,1,['block','extra'])
        for bad in ('fun','f%nction','f_nction','字'*4,'a'*65):
            self.assertNotIn('extra_possible', d.sql('B',bad,(),'ids',long_blocks=True,extra=True))
        self.assertNotIn('extra_possible', d.sql('B',word,(0,),'ids',long_blocks=True))
        self.assertIn('prefix_text(text_z)', d.sql('B',word,(0,),'page',preview='bounded',long_blocks=True,extra=True))

    def test_extra_threshold_replacement_rollback_and_removal(self):
        db = self.db
        db.execute("INSERT INTO history_items(id,item_kind) VALUES(1,'text')")
        edge = 'a' * (p.THRESHOLD//2)
        slots = {'fun': 4}
        def change(text):
            db.execute('UPDATE history_items SET text_content=? WHERE id=1', (text,))
            p.extra_update(db, 1, slots, 'W1024', codec)
        def read():
            return db.execute('SELECT bits FROM extra WHERE doc=1').fetchone()
        change(edge); db.commit(); self.assertIsNone(read())
        first, second = edge+'z', edge+'x'
        change(first); db.commit(); self.assertEqual(read(), (codec['W1024']['encode'](first,'W1024',slots),))
        change(second); self.assertEqual(read(), (codec['W1024']['encode'](second,'W1024',slots),))
        db.rollback(); self.assertEqual(read(), (codec['W1024']['encode'](first,'W1024',slots),))
        change(edge); db.commit(); self.assertIsNone(read())
        change(first); db.execute('DELETE FROM history_items'); p.extra_update(db, 1, slots, 'W1024', codec)
        db.commit(); self.assertIsNone(read())

    def test_gate_whole_rows_both_terms_and_no_disk_path(self):
        avoided = {w:{k:(0,0) for k in p.KINDS} for w in p.WORDS}
        avoided['function']['W4096'] = (3,2000)
        avoided['return']['W256'] = (2,2000)
        avoided['return']['W4096'] = (0,999)  # Bytes alone do not qualify.
        for w in p.WORDS:
            avoided[w]['H'] = (9,9000)  # Comparator is never a candidate for X.
        avoided['select']['W4096'] = (9,9000)  # Validation cannot rescue a failed gate.
        self.assertIsNone(p.choose(avoided))
        # No copies, vacuum, timing, or maintenance can be invoked on failure.
        with patch.dict(p.run.__globals__, covered=lambda *a: ({},{}), diagnose=lambda *a: ({},avoided)):
            events = []
            p.run({'A':None}, {}, {}, SimpleNamespace(enter=lambda *_:None, emit=lambda e,**v:events.append((e,v))),
                  {'inflate_text':None}, codec, {}, None, {})
        self.assertEqual(events, [('p35_gate', {'selected':None,'disk_eligible':False})])
        avoided['function']['W256'] = (1,100); self.assertEqual(p.choose(avoided), 'W256')
        for w in ('function','return'):
            avoided[w]['W1024'] = (1,100)
        self.assertEqual(p.choose(avoided), 'W1024')
        avoided['return']['W4096'] = (1,100); self.assertEqual(p.choose(avoided), 'W4096')
        self.assertEqual(set(p.ORDERS), {''.join(order) for order in permutations('CXH')})

    def test_live_sql_uses_dispatched_summary_and_preserves_native_ids(self):
        db, word = self.db, 'select'
        # Both reach the P32 decoder; only the first is a LIKE hit. Also exercise a
        # query for which the fixed dictionary provides no pruning whatsoever.
        texts = [' ' * (p.THRESHOLD//2) + s for s in ('SeLeCt', 'sel')]
        for slots in ({'sel': 0}, {}):
            for kind in p.KINDS:
                with self.subTest(kind=kind, selected=bool(slots)):
                    for table in ('history_items', 'trial_bitmap', 'trial_long_blocks', 'extra'):
                        db.execute('DELETE FROM ' + table)
                    for key, text in enumerate(texts, 1):
                        db.execute("INSERT INTO history_items(id,item_kind,text_content) VALUES(?,'text',?)", (key,text))
                        d.fused_update(db, key, slots, blocks, threshold=p.THRESHOLD)
                        p.extra_update(db, key, slots, kind, codec)
                    oracle = db.execute(d.sql('A',word,None,'ids'), d.args(word)).fetchall()
                    self.assertEqual(oracle, [(1,)])
                    for key, text in enumerate(texts, 1):
                        db.execute('UPDATE history_items SET text_content=NULL,text_z=? WHERE id=?',
                                   (zlib.compress(text.encode('utf-16le')), key))
                    req = {(kind,word): codec[kind]['prepare'](word,kind,slots)}
                    calls = []
                    def decode(b):
                        calls.append(1)
                        return zlib.decompress(b).decode('utf-16le')
                    for arm, expected_calls in ((None,2), (kind,1)):
                        stmt = p.configure(db, slots, blocks, codec, req, d, decode, word, arm)['ids']
                        calls.clear()
                        self.assertEqual(db.execute(stmt, d.args(word)).fetchall(), oracle)
                        self.assertEqual(len(calls), expected_calls)

    def test_actual_counter_classification_and_restore(self):
        db = self.db
        db.execute('CREATE TABLE z(b)')
        texts = ('small', 'FUNCTIONx', 'x' * (p.THRESHOLD//2+1))
        db.executemany('INSERT INTO z VALUES(?)', [(zlib.compress(t.encode('utf-16le')),) for t in texts])
        seen = []
        bins = p.observed(db, "SELECT count(*) FROM z WHERE inflate_text(b) LIKE ?", ('%function%',), [(1,)],
                          'function', lambda b:'restored', d, lambda raw,hit,band:seen.append((len(raw),hit,band)))
        self.assertEqual(p.totals(bins), (2,10+p.THRESHOLD+2,1,18))
        self.assertEqual(seen, [(p.THRESHOLD+2,0,4)])
        self.assertEqual(db.execute("SELECT inflate_text(x'')").fetchone(), ('restored',))


if __name__ == '__main__':
    unittest.main()
