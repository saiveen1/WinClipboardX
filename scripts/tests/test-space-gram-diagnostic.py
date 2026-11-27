"""P33 protocol/logic checks; in-memory only, never evidence about the retained store."""
from functools import partial
from pathlib import Path
import runpy
import sqlite3
from types import SimpleNamespace
import unittest
import zlib

TOOLS = Path(__file__).resolve().parents[2] / 'tools'
def load(name):
    return runpy.run_path(str(TOOLS / (name + '.py')))

g = SimpleNamespace(**load('space_gram_diagnostic'))
d = SimpleNamespace(**load('space_index_disk_trial'))
blocks = load('space_long_blocks')


def full_bitmap(window):
    bitmap = 0
    for i in range(len(window)-3):
        gram = window[i:i+4]
        if gram.isascii() and gram.isalnum():
            bitmap |= 1 << (zlib.crc32(gram.encode('ascii')) & 255)
    return bitmap


class GramDiagnostic(unittest.TestCase):
    def test_target_buckets_equal_full_bitmap_without_strengthening_hash(self):
        for word in ('abcd', '123ab', 'aaaaaa', 'function', 'connection'):
            p = g.plan(word, {word[:3]: 0})
            query_bits = full_bitmap(word)
            for window in ('', word, word[:-1], 'xx'+word+'xx', word[:3]+'界'+word[3:],
                           ' '.join(p.tri), ' '.join(p.quad), word[::-1], 'abcd '*60):
                selected = all(s in window for s in p.selected)
                tri = all(s in window for s in p.tri)
                quad = all(s in window for s in p.quad)
                hashed = full_bitmap(window) & query_bits == query_bits
                self.assertEqual(g.window_flags(window, p), (selected, tri, quad, selected and hashed))
                if quad:  # Independent unpruned containment oracle; true even with separated exact 4-grams.
                    self.assertTrue(tri and selected and hashed)

    def test_collision_and_same_window_constraint(self):
        key = full_bitmap('abcd')
        decoy = next(f'{i:04d}' for i in range(10000) if full_bitmap(f'{i:04d}') == key)
        p = g.plan('abcd', {'abc': 17})
        self.assertEqual(g.window_flags('abc '+decoy, p), (True, False, False, True))
        self.assertEqual(g.evaluate('abc'+'-'*500+decoy, p)[0], (True, False, False, False))
        self.assertTrue(g.witness_possible('ABC '+decoy, 'abcd', {'abc': 17}))
        self.assertFalse(g.witness_possible('ABC\0'+decoy, 'abcd', {'abc': 17}))

    def test_overlap_nul_ascii_case_final_window_vs_sqlite(self):
        db = sqlite3.connect(':memory:')
        self.addCleanup(db.close)
        for word in ('return', 'ab'*32):
            p = g.plan(word, {word[:3]: 3})
            for offset in (0, 254, 255, 256, 318, 319, 510, 512, 599):
                text = '🙂'*offset + word.upper() + '\0' + 'Q'*512
                self.assertEqual(db.execute('SELECT ? LIKE ?', (text, '%'+word+'%')).fetchone(), (1,))
                kept, counts, windows = g.evaluate(text, p)
                self.assertEqual(kept, (True,)*4)
                self.assertTrue(all(counts))
                self.assertEqual(windows, (offset+len(word)+255)//256)
            invisible = '\0'+word
            self.assertEqual(db.execute('SELECT ? LIKE ?', (invisible, '%'+word+'%')).fetchone(), (0,))
            self.assertEqual(g.evaluate(invisible, p), ((False,)*4, [0]*4, 0))
        self.assertFalse(g.witness_possible('KIND', 'kind', {}))  # No Unicode casefold to ASCII k.

    def test_missing_slots_short_unsupported_and_separated_exact_grams(self):
        self.assertEqual(g.evaluate('', g.plan('abcd', {}))[0], (True, False, False, False))
        for word in ('', 'ab', '%', 'ret_rn', 'nonasciié', 'x'*65):
            self.assertEqual(g.evaluate('', g.plan(word, {}))[0], (True,)*4)
        self.assertEqual(g.evaluate('xyz', g.plan('abc', {}))[0], (True, False, True, True))
        p = g.plan('abcdef', {'abc': 1})
        self.assertEqual(g.evaluate('abc bcd cde def', p)[0], (True, True, False, False))
        self.assertEqual(g.evaluate('abcd bcde cdef', p)[0], (True,)*4)  # Not a substring match.
        self.assertEqual(g.evaluate('ab'+'-'*400+'cdef', p)[0], (False, False, False, False))

    def test_real_sql_callback_population_and_threshold_fallback(self):
        db = sqlite3.connect(':memory:')
        self.addCleanup(db.close)
        db.executescript('''PRAGMA encoding='UTF-16le';
            CREATE TABLE history_items(id INTEGER PRIMARY KEY,item_kind TEXT,text_content TEXT,image_rel_path TEXT,thumb_rel_path TEXT);
            CREATE TABLE favorites(id INTEGER PRIMARY KEY,item_kind TEXT,text_content TEXT);
            CREATE VIRTUAL TABLE history_fts USING fts5(search_terms);''')
        suffix = '\0'+'x'*(g.THRESHOLD//2)
        hit, miss = '-'*255+'ABCD'+suffix, 'abc bcd'+suffix
        exact_threshold = 'abc bcd\0' + 'x'*(g.THRESHOLD//2-8)
        db.executemany("INSERT INTO history_items(item_kind,text_content) VALUES('text',?)",
                       [(x,) for x in (hit, miss, 'abc'+'-'*500+'bcd'+suffix, miss, 'abcd', exact_threshold)])
        db.execute("INSERT INTO history_fts(rowid,search_terms) VALUES(4,'abcd')")
        db.execute("INSERT INTO history_items(item_kind,image_rel_path) VALUES('image','abcd')")
        word, slots = 'abcd', {'abc': 0, 'bcd': 1}
        oracle = db.execute(d.sql('A', word, None, 'count'), d.args(word)).fetchall()
        self.assertEqual(oracle, [(4,)])  # Literal hit, FTS hit, raw short hit, path hit.
        d.build_index(db, fixed_slots=slots, defer_over_bytes=g.THRESHOLD)
        blocks['build'](db, slots, unique=True, threshold=g.THRESHOLD,
                        maintain=partial(d.fused_update, blocks=blocks, threshold=g.THRESHOLD))
        d.compress(db)
        required = d.selected_slots(word, slots, True)
        db.create_function('long_possible', 1, partial(blocks['possible'], required=required), deterministic=True)
        stmt = d.sql('B', word, required, 'count', preview='bounded', long_blocks=True)
        def observed(expected):
            return g.observed_count(db, stmt, d.args(word), expected, word, g.plan(word, slots), lambda blob: 'restored', d)
        bins = observed(oracle)
        self.assertEqual(bins[4]['baseline'], [1,2*len(miss),1,2*len(hit)])
        self.assertEqual(bins[4]['avoidable_negative']['selected3_hash4'], [1,2*len(miss)])
        self.assertEqual(bins[4]['negative_cause']['missing_exact4'], [1,2*len(miss)])
        self.assertEqual(bins[3]['baseline'], [1,g.THRESHOLD,0,0])
        self.assertEqual(bins[3]['avoidable_negative']['selected3_hash4'], [0,0])
        self.assertEqual(bins[3]['windows'], [0,0])
        self.assertEqual(sum(b['baseline'][0]+b['baseline'][2] for b in bins), 3)
        with self.assertRaises(ValueError):
            observed([(-1,)])
        self.assertEqual(db.execute("SELECT inflate_text(x'00')").fetchone(), ('restored',))


if __name__ == '__main__':
    unittest.main()
