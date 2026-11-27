"""Protocol/correctness checks only, no real inputs or filesystem writes."""
import runpy
import sqlite3
import unittest
import zlib
from unittest.mock import patch
from pathlib import Path

trial = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools' / 'space_index_disk_trial.py'))
blocks = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools' / 'space_long_blocks.py'))


class DiskBitmap(unittest.TestCase):
    def setUp(self):
        self.db = sqlite3.connect(':memory:')
        self.addCleanup(self.db.close)
        self.db.executescript("""
          PRAGMA encoding='UTF-16le';
          CREATE TABLE history_items(id INTEGER PRIMARY KEY,item_kind TEXT,text_content TEXT,search_terms TEXT,
            dedup_key TEXT,image_rel_path TEXT,thumb_rel_path TEXT,is_pinned INTEGER DEFAULT 0,
            order_rank INTEGER,created_at INTEGER,updated_at INTEGER);
          CREATE TABLE favorites(id TEXT PRIMARY KEY,item_kind TEXT,text_content TEXT);
          CREATE VIRTUAL TABLE history_fts USING fts5(search_terms,content='history_items',content_rowid='id');
          CREATE TRIGGER ai AFTER INSERT ON history_items BEGIN
            INSERT INTO history_fts(rowid,search_terms) VALUES(new.id,new.search_terms); END;
          CREATE TRIGGER ad AFTER DELETE ON history_items BEGIN
            INSERT INTO history_fts(history_fts,rowid,search_terms) VALUES('delete',old.id,old.search_terms); END;
        """)
        self.db.executemany('INSERT INTO history_items(item_kind,text_content,search_terms,image_rel_path) VALUES(?,?,?,?)', [
            ('text','insideCONnect' * 32,'none',None),('text','z\0connect','none',None),
            ('text','c-o-n','none',None),('text','con','none',None),('text','other','connect',None),
            ('image',None,'','connect'),('text','x' * 32767 + 'Con','none',None)])
        self.db.commit()
        self.slots, _ = trial['build_index'](self.db)

    def hits(self, variant, word):
        return self.db.execute(trial['sql'](variant,word,self.slots.get(word[:3]),'ids'),trial['args'](word)).fetchall()

    def test_isolated_doc_screen_counts_candidates_only(self):
        probe = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools' / 'space_screen_cost.py'))
        observed = []
        required = trial['selected_slots']('connect', self.slots, True)
        probe['run'](self.db, self.db, required, 'connect', trial['all_bits'],
                     lambda event, **payload: observed.append(payload))
        self.assertEqual([r['order'] for r in observed], ['IB', 'BI', 'BI', 'IB'])
        self.assertEqual({r['candidates'] for r in observed}, {1})
        self.assertEqual(len(self.hits('A', 'connect')), 3)  # FTS and path hits not in screen.
        for r in observed:
            self.assertEqual(set(r), {'query', 'order', 'candidates', 'samples'})
            self.assertTrue(all(len(r['samples'][a]) == 2 for a in 'IB'))

    def test_query_and_maintenance(self):
        oracle = {w:self.hits('A',w) for w in ('con','connect','xyz')}
        self.assertEqual(oracle['con'], [(1,), (4,), (5,), (6,), (7,)])
        self.assertEqual(oracle['connect'], [(1,), (5,), (6,)])
        for word in oracle:
            self.assertEqual(self.hits('I',word), oracle[word])
        trial['compress'](self.db)
        decoded=[]
        def inflate(blob):
            decoded.append(1)
            return zlib.decompress(blob).decode('utf-16le')
        self.db.create_function('inflate_text',1,inflate)
        self.assertEqual(self.hits('B','con'), oracle['con']); self.assertFalse(decoded)
        self.assertEqual(self.hits('B','connect'), oracle['connect']); self.assertTrue(decoded)
        results = trial['writes'](self.db,'B',self.slots)
        self.assertEqual(len(results), 2)
        for row in results:
            for action, total in zip(('insert','update','delete'), row['insert_update_delete_ms']):
                stages = row['stages_ms'][action]
                self.assertEqual(set(stages), {'base_sql_begin_fts','doc_bitmap','block_or_combined','compression_sql','commit'})
                self.assertTrue(all(n >= 0 for n in stages.values()))
                self.assertAlmostEqual(sum(stages.values()), total)
        for word in oracle:
            self.assertEqual(self.hits('B',word), oracle[word])

    def test_fused_writes_check_expected_across_actions(self):
        db = self.db
        blocks['setup'](db)
        trial['compress'](db)
        db.create_function('inflate_text', 1, lambda blob: zlib.decompress(blob).decode('utf-16le'))
        sizes = (32, 524320)
        expected = {(size, action): trial['summary_oracle'](text, self.slots, blocks)
                    for size in sizes for action, text in zip(('insert', 'update', 'delete'),
                                                              (*trial['write_texts'](size), None))}
        def maintain(db, key, slots):
            trial['fused_update'](db, key, slots, blocks)
        results = trial['writes'](db, 'B', self.slots, maintain, sizes, fused=True, expected=expected)
        self.assertEqual([row['size_chars'] for row in results], list(sizes))
        for row in results:
            for action, total in zip(('insert', 'update', 'delete'), row['insert_update_delete_ms']):
                stages = row['stages_ms'][action]
                self.assertEqual(stages['doc_bitmap'], 0)
                self.assertAlmostEqual(sum(stages.values()), total)

    def test_fused_maintenance_transitions_and_rollback(self):
        db = self.db
        blocks['setup'](db)
        slots = {'con': 0, 'ect': 511, 'xyz': 16}
        fused = trial['fused_update']
        tail = '\0' + 'xyz' * 174763
        key = db.execute("INSERT INTO history_items(item_kind,text_content) VALUES('text',?)",
                         ('-' * 255 + 'CoNnEcT' + tail,)).lastrowid
        def check(doc, masks):
            for sql, expected in [('SELECT bits FROM trial_bitmap WHERE doc=?', doc),
                                  ('SELECT masks FROM trial_long_blocks WHERE doc=?', masks)]:
                self.assertEqual(db.execute(sql, (key,)).fetchone(), None if expected is None else (expected,))
        def no_scan(*args):
            self.fail('qualifying row used ordinary document scanner')
        hit = ((1 << 511) | 1).to_bytes(64, 'little')
        # Adjacent windows: first sees both grams, second sees only 'ect'.
        with patch.dict(fused.__globals__, grams=no_scan):
            fused(db, key, slots, blocks)
        check(hit, hit + (1 << 511).to_bytes(64, 'little'))
        db.commit()
        db.execute('UPDATE history_items SET text_content=? WHERE id=?', ('XYZ\0connect', key))
        fused(db, key, slots, blocks)
        check((1 << 16).to_bytes(64, 'little'), None)
        db.rollback()
        check(hit, hit + (1 << 511).to_bytes(64, 'little'))
        for text, masks in ((tail, b''), ('!' + tail, bytes(64))):
            db.execute('UPDATE history_items SET text_content=? WHERE id=?', (text, key))
            with patch.dict(fused.__globals__, grams=no_scan):
                fused(db, key, slots, blocks)
            db.commit()
            check(bytes(64), masks)
        db.execute("UPDATE history_items SET item_kind='image' WHERE id=?", (key,))
        fused(db, key, slots, blocks)
        db.commit()
        check(None, None)
        db.execute("UPDATE history_items SET item_kind='text',text_content=? WHERE id=?", ('Con' + tail, key))
        fused(db, key, slots, blocks)
        db.commit()
        one = (1).to_bytes(64, 'little')
        check(one, one)
        db.execute('DELETE FROM history_items WHERE id=?', (key,))
        fused(db, key, slots, blocks)
        db.commit()
        check(None, None)

    def test_intersection_is_only_a_necessary_condition(self):
        self.db.execute("INSERT INTO history_items(item_kind,text_content,search_terms) VALUES('text','ectnec-nne-onn-con','none')")
        self.db.execute('DROP TABLE trial_dictionary'); self.db.execute('DROP TABLE trial_bitmap')
        slots,_ = trial['build_index'](self.db)
        select = trial['selected_slots']
        self.assertEqual(select('aaaaa',{'aaa':7},True),(7,))
        self.assertEqual(select('CONNECT',{'nec':1},True),(1,))
        self.assertEqual(select('con%ect',slots,True),())
        ss=select('connect',slots,True)
        self.assertGreater(len(ss),1)
        ids=[x[0] for x in self.db.execute('SELECT doc FROM trial_bitmap WHERE '+trial['all_bits'](ss))]
        self.assertIn(8,ids)  # All grams are present, but not the ordered substring.
        trial['compress'](self.db)
        self.db.create_function('inflate_text',1,lambda blob:zlib.decompress(blob).decode('utf-16le'))
        for required in (ss,(slots['nec'],),()):
            self.assertEqual(self.db.execute(trial['sql']('B','connect',required,'ids'),trial['args']('connect')).fetchall(),[(1,),(5,),(6,)])


    def test_fixed_literal_predicate_routing(self):
        expected = {word:self.hits('A',word) for word in ('con','connect','xyz')}
        trial['compress'](self.db)
        calls=[]
        match = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools' / 'space_stream_predicate.py'))['match_blob']
        def matcher(blob, word):
            calls.append(word)
            return int(match(blob, word)[0])
        self.db.create_function('stream_match',2,matcher)
        for word in expected:
            stmt=trial['sql']('B',word,trial['selected_slots'](word,self.slots,True),'ids',matcher='stream_match')
            self.assertEqual(self.db.execute(stmt,trial['args'](word)).fetchall(),expected[word])
        self.assertIn('connect',calls)
        self.assertNotIn('con',calls)
        for bad in ('a_b','a%b','',"ab'cd",'é','a'*65):
            with self.assertRaises(ValueError):
                trial['sql']('B',bad,(),'ids',matcher='stream_match')

    def test_block_screen_and_length_bins(self):
        possible = trial['block_possible']
        for step in trial['BLOCK_CHARS']:
            self.assertTrue(possible('x'*(step-1)+'connection', ('con','ion'), step))
            self.assertFalse(possible('con'+'x'*(step+63)+'ion', ('con','ion'), step))
            self.assertTrue(possible('', (), step))
        self.db.execute("INSERT INTO history_items(item_kind,text_content,search_terms) VALUES('text',?,'none')",
                        ('con'+'x'*4096+'onn-nne-nec-ect',))
        trial['update_bitmap'](self.db,8,self.slots)
        trial['compress'](self.db)
        rows = trial['diagnose'](self.db,'connect',self.slots,3,lambda b:zlib.decompress(b).decode('utf-16le'))
        self.assertEqual(rows[0][2:4], [1,len(('insideCONnect'*32).encode('utf-16le'))])
        self.assertEqual(rows[1][0], 1)
        self.assertEqual(rows[1][1], rows[1][4])

    def test_bounded_preview_matches_sqlite(self):
        preview = trial['preview512']
        for text in ('', '短', '🙂' * 513, 'a' * 511 + '🙂末', '字' * 1023 + '🙂',
                     'before\0after' * 100, 'x' * 100000 + 'connect'):
            blob = zlib.compress(text.encode('utf-16le'))
            expected, = self.db.execute('SELECT substr(?,1,512)', (text,)).fetchone()
            for data,partial in ((blob,False),(blob[:4096],True)):
                result,n = preview(data,partial)
                self.assertLessEqual(n,2048)
                got, = self.db.execute('SELECT substr(?,1,512)', (result,)).fetchone()
                self.assertEqual(got,expected)
        # Legal empty DEFLATE blocks can postpone even the first byte beyond the input cap.
        raw = ('abc🙂'*200).encode('utf-16le'); normal=zlib.compress(raw)
        padded = normal[:2] + b'\x00\x00\x00\xff\xff'*900 + normal[2:]
        self.assertEqual(zlib.decompress(padded),raw)
        self.assertEqual(preview(padded[:4096],True),(None,0))
        self.assertEqual(preview(padded)[0],raw.decode('utf-16le')[:512])
        for bad in (b'', zlib.compress(b'a\x00')[:-2], zlib.compress(b'x'), b'invalid stream'):
            with self.assertRaises((ValueError,zlib.error)):
                preview(bad)


if __name__ == '__main__':
    unittest.main()
