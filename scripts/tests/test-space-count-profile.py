"""P31 targeted in-memory controls. No retained/active inputs or filesystem writes."""
import itertools
import runpy
import sqlite3
import unittest
import zlib
from functools import partial
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[2] / 'tools'
trial = runpy.run_path(str(TOOLS / 'space_index_disk_trial.py'))
profile = runpy.run_path(str(TOOLS / 'space_count_profile.py'))
blocks = runpy.run_path(str(TOOLS / 'space_long_blocks.py'))


class CountControls(unittest.TestCase):
    def setUp(self):
        self.a, self.b = sqlite3.connect(':memory:'), sqlite3.connect(':memory:')
        self.addCleanup(self.a.close)
        self.addCleanup(self.b.close)
        self.a.executescript("""
            PRAGMA encoding='UTF-16le';
            CREATE TABLE history_items(id INTEGER PRIMARY KEY,item_kind,text_content TEXT,text_z BLOB,
                image_rel_path,thumb_rel_path,source_app,dedup_key,search_terms,is_pinned,paste_count,
                order_rank,created_at,updated_at,imported_legacy_id,imported_legacy_uuid);
            CREATE VIRTUAL TABLE history_fts USING fts5(search_terms);
            CREATE TABLE trial_bitmap(doc INTEGER PRIMARY KEY,bits BLOB);
            CREATE TABLE trial_long_blocks(doc INTEGER PRIMARY KEY,masks BLOB);
        """)
        self.slots = {'con': 0, 'ect': 511}
        bodies = ['🙂'*511+'字CoNnEcT', 'con-ect\0connect', '字🙂é', 'con'+'-'*640+'ect',
                  'raw cOnNecT', 'fts-only', None, None, '', '\ufeffÉ🙂coNnEcT',
                  '\ufffe字🙂CoNnEcT', '漢'*1024+'CONNECTION\0invisible', None]
        for key, text in enumerate(bodies, 1):
            terms = 'connect' if key == 6 else 'other'
            self.a.execute('INSERT INTO history_items(id,item_kind,text_content,search_terms,image_rel_path,thumb_rel_path) '
                           'VALUES(?,?,?,?,?,?)', (key,'image' if key in (7,8) else 'text',text,terms,
                                                    'CONNECT' if key == 7 else None,'connect' if key == 8 else None))
            self.a.execute('INSERT INTO history_fts(rowid,search_terms) VALUES(?,?)', (key,terms))
            if key in (1,4):  # positive overlapping window; disjoint windows rejected.
                masks = blocks['block_masks'](text, self.slots, unique=True)
                self.a.execute('INSERT INTO trial_bitmap VALUES(?,?)', (key,blocks['document_mask'](masks)))
                self.a.execute('INSERT INTO trial_long_blocks VALUES(?,?)', (key,masks))
        self.a.commit()
        self.a.backup(self.b)
        # Exactly the real codec input, not Python re-encoding of bound text.
        for key, raw in self.a.execute('SELECT id,CAST(text_content AS BLOB) FROM history_items WHERE text_content IS NOT NULL AND id!=5'):
            self.b.execute('UPDATE history_items SET text_z=?,text_content=NULL WHERE id=?', (zlib.compress(raw),key))
        profile['install_raw'](self.b)
        self.b.create_function('inflate_text', 1, profile['inflate_text'])
        self.b.create_function('prefix_text', 1, lambda blob: trial['preview512'](blob)[0])
        self.required = tuple(self.slots.values())
        self.possible = partial(blocks['possible'], required=self.required)
        for db in (self.a,self.b):
            db.create_function('long_possible', 1, self.possible)

    def query(self, variant, mode, word='connect'):
        required = None if variant == 'A' else trial['selected_slots'](word, self.slots, True)
        stmt = trial['sql'](variant, word, required, mode, long_blocks=variant!='A', preview='bounded')
        return (self.b if variant in ('R','B') else self.a).execute(stmt, trial['args'](word)).fetchall()

    def test_raw_predicate_and_unchanged_page(self):
        ids = {row[0] for row in self.query('A','ids')}
        self.assertTrue({1,5,6,7,8,12} <= ids)
        self.assertFalse({2,3,4,9,13} & ids)
        for word in ('connect','connection','é','É','字'):
            for mode in ('ids','count','page'):
                with self.subTest(word=word,mode=mode):
                    self.assertEqual(self.query('R',mode,word), self.query('A',mode,word))
        for mode in ('count','ids','page'):
            native, raw = (trial['sql'](arm,'connect',self.required,mode,preview='bounded',long_blocks=True) for arm in ('B','R'))
            self.assertEqual(raw, native.replace('inflate_text(text_z)', 'CAST(inflate_raw(text_z) AS TEXT)'))
        # Native controls must fail if the candidate only returns the preview:
        # at least one full predicate hit lives past the first 512 characters.
        self.b.create_function('inflate_raw',1,lambda blob:zlib.decompress(blob)[:512])
        with self.assertRaises(ValueError):
            profile['count_ms'](self.b,trial['sql']('R','connect',self.required,'count',long_blocks=True),
                                trial['args']('connect'),self.query('A','count'))

    def test_storage_encoding_cast_and_end_of_stream(self):
        for encoding in ('UTF-8','UTF-16be'):
            db = sqlite3.connect(':memory:')
            try:
                db.execute("PRAGMA encoding='"+encoding+"'")
                db.execute('CREATE TABLE x(v)')
                with self.assertRaises(ValueError):
                    profile['install_raw'](db)
            finally:
                db.close()
        for (key,blob) in self.b.execute('SELECT id,text_z FROM history_items WHERE text_z IS NOT NULL'):
            raw, = self.a.execute('SELECT CAST(text_content AS BLOB) FROM history_items WHERE id=?',(key,)).fetchone()
            self.assertEqual(self.b.execute('SELECT typeof(inflate_raw(?)),inflate_raw(?)',(blob,blob)).fetchone(), ('blob',raw))
            for pattern in ('%CONNECT%','%connection%','%字%', '%🙂%', '%É%', '%é%', '%\ufeff%', '%\ufffe%'):
                native = self.a.execute('SELECT text_content LIKE ? FROM history_items WHERE id=?',(pattern,key)).fetchone()
                self.assertEqual(self.b.execute('SELECT CAST(inflate_raw(?) AS TEXT) LIKE ?',(blob,pattern)).fetchone(),native)
        for bad in (b'', b'not zlib', zlib.compress(b'c\0')[:-1]):
            with self.assertRaises(sqlite3.OperationalError):
                self.b.execute('SELECT CAST(inflate_raw(?) AS TEXT) LIKE ?', (bad,'%c%')).fetchone()

    def test_balanced_counts_and_callback_routes(self):
        word = 'connect'
        # Native LIKE and storage lengths on precisely the compressed predicate rows.
        # Excludes raw/NULL, paths, FTS hit and disjoint-block rejection.
        sides = [0]*4
        for hit, size in self.a.execute("SELECT text_content LIKE '%connect%', length(CAST(text_content AS BLOB)) "
                                        "FROM history_items WHERE id IN (1,2,3,9,10,11,12)"):
            sides[2*hit] += 1
            sides[2*hit+1] += size
        events = {}
        def emit(event, **data):
            events.setdefault(event, []).append(data)
        profile['measure_word'](self.a,self.a,self.b,word,self.required,self.possible,trial['sql'],
                                trial['args'](word),sides,emit)
        for event, arms in (('p31_clean_count','ITR'),('p31_diag_count','FSO')):
            rounds = events[event]
            self.assertEqual({r['order'] for r in rounds}, {''.join(p) for p in itertools.permutations(arms)})
            self.assertEqual([r['round'] for r in rounds], list(range(1,7)))
            self.assertTrue(all(len(r['samples'][arm]) == 2 for r in rounds for arm in arms))
        f,s,o = events['p31_diag_route']
        self.assertEqual(f['route'],s['route'])
        self.assertEqual(o['route'],f['route'][:3]+[0,0])
        self.assertTrue(0 < f['route'][1] < f['route'][0])
        self.assertTrue(0 < f['blocks'][1] < f['blocks'][2] < f['blocks'][0])
        for row in events['p31_t_profile']:
            self.assertAlmostEqual(row['ms'][0],sum(row['ms'][1:]))
            self.assertEqual(row['route'][2],sum(sides[1::2]))
        with self.assertRaises(sqlite3.OperationalError):
            self.b.execute('SELECT d(1,?)', (b'',)).fetchone()

    def test_failed_truth_seed_unregisters_diagnostic_callback(self):
        stmt = trial['sql']('D','connect',self.required,'count',long_blocks=True)
        with self.assertRaises(ValueError):
            profile['counterfactual'](self.a,self.b,stmt,trial['args']('connect'),self.query('A','count'),
                                      self.possible,'connect',(-1,)*4,None,None)
        with self.assertRaises(sqlite3.OperationalError):
            self.b.execute('SELECT d(1,?)', (b'',)).fetchone()


if __name__ == '__main__':
    unittest.main()
