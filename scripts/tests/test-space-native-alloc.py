"""P38/39 protocol regression tests. Generated inputs only, never a retained/live store."""
from collections import Counter
import ctypes as ct
from itertools import permutations
import os
from pathlib import Path
import runpy
import sqlite3
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zlib

TOOLS = Path(__file__).resolve().parents[2] / 'tools'
trial = runpy.run_path(str(TOOLS / 'space_native_alloc_trial.py'))
driver = runpy.run_path(str(TOOLS / 'space_index_disk_trial.py'))


class Schedule(unittest.TestCase):
    def exercise(self, wrong=False):
        events, closed = [], []
        sizes = (400002, 600004, 800006)
        def body(arm, ordinal, profile, metrics, units):
            metrics[0] = 4.
            if profile:
                for i in range(1, 6): metrics[i] = 1.
            ct.cast(units, ct.POINTER(ct.c_longlong))[0] = sizes[ordinal] - int(wrong)
            return 0
        def query(arm, op, sql, oracle, word, slots, ms, units):
            self.assertIn(arm, (0, 1, 3)); self.assertIn('long_possible', sql)
            self.assertNotIn('long_possible', oracle); self.assertEqual('text_z' in sql, arm != 0)
            self.assertEqual('prefix_text' in sql, bool(op and arm)); self.assertTrue(slots.isdigit())
            ct.cast(units, ct.POINTER(ct.c_longlong))[0] = 50 if op else trial['COUNTS'][word]
            ct.cast(ms, ct.POINTER(ct.c_double))[0] = 2.
            return 0
        lib = SimpleNamespace(p38_selftest=lambda: 0, p38_open=lambda _: 0, p38_body=body, p39_query=query,
                              p37_close=lambda: closed.append(True))
        d = SimpleNamespace(**{**driver, 'enter': lambda _: None, 'emit': lambda evt, **row: events.append((evt, row))})
        with patch.dict(trial['measure'].__globals__, library=lambda: (lib, 'test')):
            if wrong:
                with self.assertRaises(ValueError): trial['measure'](Path('.'), {}, sizes, d)
            else:
                trial['measure'](Path('.'), {'con': 0, 'fun': 1, 'ret': 2}, sizes, d)
        self.assertEqual(closed, [True]); return events

    def test_balanced_position_and_replication(self):
        e = self.exercise()
        for case in trial['CASES']:
            rounds = [r for evt, r in e if evt == 'p38_round' and r['case'] == case]
            self.assertEqual(len(rounds), 10)
            for i in range(5): self.assertEqual(Counter(r['order'][i] for r in rounds), dict.fromkeys('ICMZG', 2))
            for r in rounds:
                self.assertEqual(set(r['samples_ms']), set('ICMZG'))
                self.assertTrue(all(v == [4.] for v in r['samples_ms'].values()))
            profiles = [r for evt, r in e if evt == 'p38_profile' and r['case'] == case]
            self.assertEqual(len(profiles), 3)
            self.assertTrue(all(v == [4.] + [1.]*5 for r in profiles for v in r['metrics'].values()))
        for word in trial['COUNTS']:
            for mode in ('count', 'page'):
                rounds = [r for evt, r in e if evt == 'p39_round' and (r['case'], r['operation']) == (word, mode)]
                self.assertEqual([r['order'] for r in rounds], [''.join(p) for p in permutations('ICZ')])
                self.assertTrue(all(v == [2., 2.] for r in rounds for v in r['samples_ms'].values()))
        self.assertEqual(e[-1][0], 'p38_native_verified')
        self.assertNotIn('400002', repr(e)); self.assertNotIn('SELECT ', repr(e))

    def test_wrong_native_units_fail_closed(self):
        self.assertNotIn('p38_native_verified', [evt for evt, _ in self.exercise(True)])


class Derivatives(unittest.TestCase):
    def memory(self):
        db = sqlite3.connect(':memory:'); self.addCleanup(db.close)
        db.execute("PRAGMA encoding='UTF-16le'"); return db

    def test_rebuild_and_independent_checks(self):
        a = self.memory()
        for table in trial['TABLES']:
            a.execute(f'CREATE TABLE {table}(id INTEGER PRIMARY KEY,item_kind TEXT,text_content TEXT)')
            a.executemany(f'INSERT INTO {table}(item_kind,text_content) VALUES(?,?)',
                          [('text', 'q'), ('text', 'K\0😀'*30), ('image', None)] +
                          [('text', 'x'*(131073+n)) for n in range(3)])
        for schema in ('trial_dictionary(slot,gram)', 'trial_bitmap(doc,bits)', 'trial_long_blocks(doc,masks)'):
            a.execute('CREATE TABLE ' + schema)
        a.commit()
        copies = []
        def copy(db, _, arm):
            dest = self.memory(); db.backup(dest); copies.append(arm); return dest
        c = copy(a, None, 'C'); driver['compress'](c)
        # Stub deliberately makes one previously compressed row not worth packing in Z.
        codec = SimpleNamespace(digest='stub', pack=lambda raw: raw if raw.startswith(b'K') else b'S' + zlib.compress(raw),
                                unpack=lambda b, n: zlib.decompress(b[1:]) if b.startswith(b'S') else b'')
        dbs = dict(A=a, I=a, C=c)
        d = SimpleNamespace(fresh_copy=copy, emit=lambda *args, **kw: None, enter=lambda _: None)
        self.assertEqual(trial['build'](dbs, None, codec, d), (262146, 262148, 262150))
        self.assertEqual(copies, list('CMZ'))
        for arm in 'MZ': trial['verify'](a, dbs[arm], arm, codec)
        self.assertEqual(dbs['Z'].execute('SELECT text_content,text_z FROM favorites WHERE id=2').fetchone(), ('K\0😀'*30, None))
        for stmt in ('UPDATE favorites SET text_raw_bytes=1 WHERE id=2',
                     'UPDATE history_items SET text_raw_bytes=0 WHERE id=1',
                     "UPDATE favorites SET item_kind='other' WHERE id=1"):
            dbs['M'].execute(stmt)
            with self.assertRaises(ValueError): trial['verify'](a, dbs['M'], 'M', codec)
            dbs['M'].rollback()
        dbs['Z'].execute('UPDATE history_items SET text_z=NULL WHERE id=5')
        with self.assertRaises(ValueError): trial['chosen'](a, c, dbs['Z'])
        with self.assertRaises(ValueError): trial['verify'](a, dbs['Z'], 'Z', codec)

    @unittest.skipUnless(os.name == 'nt', 'uses the trusted Windows build sibling')
    def test_checksums_lengths_and_exact_frame_end(self):
        codec = trial['Zstd'](); raw = ('\0é😀'*1000).encode('utf-16le'); frame = codec.pack(raw)
        self.assertEqual(codec.unpack(frame, len(raw)), raw)
        for bad in (frame[:-1], frame + b'x', frame + frame, frame[:-1] + bytes([frame[-1] ^ 1]),
                    frame[:4] + bytes([frame[4] & ~4]) + frame[5:-4], b'\x50\x2a\x4d\x18' + frame[4:]):
            with self.assertRaises(ValueError): codec.unpack(bad, len(raw))
        for n in (len(raw)-2, len(raw)+2, len(raw)-1):
            with self.assertRaises(ValueError): codec.unpack(frame, n)
        packed = zlib.compress(raw)
        for bad in (packed[:-1], packed + packed, packed + b'x'):
            with self.assertRaises((ValueError, zlib.error)): trial['inflate'](bad)


if __name__ == '__main__': unittest.main()
