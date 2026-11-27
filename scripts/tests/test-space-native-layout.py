"""Generated in-memory SQLite rows only. No DLL, file, reference, or live data required."""
from pathlib import Path
import runpy
import sqlite3
import unittest
import zlib

TOOLS = Path(__file__).resolve().parents[2] / 'tools'
p = runpy.run_path(str(TOOLS / 'space_native_layout_trial.py'))
d = runpy.run_path(str(TOOLS / 'space_index_disk_trial.py'))


class Layout(unittest.TestCase):
    def memory(self, src=None):
        db = sqlite3.connect(':memory:')
        self.addCleanup(db.close)
        if src is not None:
            src.backup(db)
        return db

    def setUp(self):
        a = self.a = self.memory()
        a.executescript("PRAGMA encoding='UTF-16le'; CREATE TABLE history_items(id INTEGER PRIMARY KEY,"
                        "item_kind TEXT,text_content TEXT,search_terms TEXT,image_rel_path TEXT,thumb_rel_path TEXT);"
                        "CREATE TABLE favorites(id TEXT PRIMARY KEY,item_kind TEXT,text_content TEXT);"
                        "CREATE VIRTUAL TABLE history_fts USING fts5(search_terms);"
                        "CREATE TABLE trial_bitmap(doc INTEGER PRIMARY KEY,bits BLOB);"
                        "CREATE TABLE trial_long_blocks(doc INTEGER PRIMARY KEY,masks BLOB);")
        long = 'CoNnEcT\0function' + 'x'*131073
        a.executemany('INSERT INTO history_items(item_kind,text_content) VALUES(?,?)',
                      [('text',long),('text','x'*131072),('text',b'\x80connect'),('text',None),
                       ('text','return'),('image',long),('text',long)])
        a.execute("INSERT INTO favorites VALUES('generated','text',?)", (long,))
        a.commit()
        self.z = self.memory(a)
        for table in ('history_items','favorites'):
            self.z.execute(f'ALTER TABLE {table} ADD COLUMN text_z BLOB')
            for key, raw in a.execute(f"SELECT rowid,CAST(text_content AS BLOB) FROM {table} WHERE typeof(text_content)='text' AND item_kind='text'"):
                frame = zlib.compress(raw)
                if key != 7 and len(frame) < len(raw):
                    self.z.execute(f'UPDATE {table} SET text_content=NULL,text_z=? WHERE rowid=?', (frame,key))
        self.z.commit()
        self.keys = p['eligible'](a, self.z)
        self.assertEqual(self.keys, (1,))  # Exact cutoff, uncompressed long, BLOB, NULL and non-text kind are excluded.

    def migrated(self, arm):
        db = self.memory(self.z)
        p['migrate'](db, arm, self.keys)
        p['layout_rows'](self.z, db, arm, self.keys)
        return db

    def test_frame_bytes_raw_types_and_rejected_mutations(self):
        for arm in 'SE':
            db = self.migrated(arm)
            db.create_function('inflate_text', 1, lambda f:zlib.decompress(f).decode('utf-16le'))
            body = p['adapt'](arm,d['body']('B'))
            p['same'](db.execute(f'SELECT id,typeof({body}),CAST({body} AS BLOB) FROM history_items ORDER BY id'),
                      self.a.execute('SELECT id,typeof(text_content),CAST(text_content AS BLOB) FROM history_items ORDER BY id'))
            mutations = ["UPDATE history_items SET text_z=NULL WHERE id=1", "UPDATE favorites SET text_z=x'ff'",
                         "UPDATE history_items SET text_content=NULL WHERE id=3", "UPDATE history_items SET search_terms='x' WHERE id=1"]
            mutations += (["DELETE FROM p40_bodies", "UPDATE p40_bodies SET frame=x'01'", "INSERT INTO p40_bodies VALUES(2,x'02')"] if arm=='S'
                          else ["UPDATE history_items SET text_z=x'01' WHERE id=1", "UPDATE history_items SET text_z=2 WHERE id=1"])
            for stmt in mutations:
                db.execute(stmt)
                with self.assertRaises(ValueError):
                    p['layout_rows'](self.z, db, arm, self.keys)
                db.rollback()

    def test_replacement_transitions_and_cascade(self):
        for arm in 'SE':
            db = self.migrated(arm)
            def replace(text, frame):
                db.execute('UPDATE history_items SET text_content=?,text_z=NULL WHERE id=1', (text,))
                p['store_frame'](db,1,len(text.encode('utf-16le')),frame,arm=arm)
            def check(content, marker, side):
                self.assertEqual(db.execute('SELECT text_content,text_z FROM history_items WHERE id=1').fetchone(),(content,marker))
                if arm=='S':
                    self.assertEqual(db.execute('SELECT frame FROM p40_bodies WHERE doc=1').fetchone(),side)
            # Existing big -> unprofitable raw; abort must restore marker AND side row.
            replace('q',b'not-smaller'); check('q',None,None)
            db.rollback(); p['layout_rows'](self.z,db,arm,self.keys)
            # Big -> exactly threshold inline -> moved -> different moved -> actual delete.
            replace('x'*131072,b'inline'); check(None,b'inline',None)
            for frame in (b'first',b'second'):
                replace('x'*131073,frame)
                if arm=='S': check(None,b'',(frame,))
                else: check(frame,1,None)
            db.commit(); db.execute('DELETE FROM history_items WHERE id=1'); db.commit()
            if arm=='S':
                self.assertIsNone(db.execute('SELECT 1 FROM p40_bodies').fetchone())
                with self.assertRaises(sqlite3.IntegrityError): db.execute("INSERT INTO p40_bodies VALUES(1,x'01')")
            self.assertFalse(db.execute('PRAGMA foreign_key_check').fetchall())

    def test_p41_single_literal_replacement_and_bound_fallbacks(self):
        db = self.migrated('S')
        decode = lambda f:zlib.decompress(f).decode('utf-16le')
        db.create_function('inflate_text',1,decode)
        db.create_function('long_possible',1,lambda _:1)
        for word in p['WORDS']:
            db.create_function('z_contains',1,lambda f:int(word in decode(f).split('\0')[0].lower()))
            s = p['adapt']('S',d['sql']('B',word,(0,),'count',long_blocks=True))
            t = p['p41'](s,word)
            self.assertEqual((s.count('?'),t.count('?'),t.count('z_contains('),t.count('inflate_text(')),(4,4,1,0))
            args = d['args'](word)
            expected = self.a.execute(d['sql']('A',word,None,'count'),args).fetchone()
            for stmt in (s,t): self.assertEqual(db.execute(stmt,args).fetchone(),expected)
            for stmt, term in ((t,word),(s+' UNION ALL '+s,word),(s,'con%'),(s.replace('SELECT count(*)','SELECT id'),word)):
                with self.assertRaises(ValueError): p['p41'](stmt,term)


if __name__ == '__main__':
    unittest.main()
