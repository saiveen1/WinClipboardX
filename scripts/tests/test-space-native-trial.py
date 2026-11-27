"""P37 ABI orchestration only; no real DB, UI or clipboard."""
import ctypes as ct
import runpy
from pathlib import Path
from types import SimpleNamespace
import unittest
from unittest.mock import patch

TOOLS = Path(__file__).resolve().parents[2] / 'tools'
trial = runpy.run_path(str(TOOLS / 'space_native_trial.py'))
driver = runpy.run_path(str(TOOLS / 'space_index_disk_trial.py'))


class NativeSchedule(unittest.TestCase):
    def exercise(self, ui, bad=False):
        events = []; closed = []
        def sample(a,op,stmt,oracle,word,slots,n,read,paint,units):
            if op < 2:
                self.assertIn('history_fts',stmt); self.assertNotIn('long_possible',oracle)
                self.assertEqual('text_z' in stmt, bool(a));self.assertFalse(set(slots)-set('0123456789,'))
            elif ui:
                self.assertNotEqual(op,3)
            ct.cast(read,ct.POINTER(ct.c_double))[0] = 1.0
            ct.cast(paint,ct.POINTER(ct.c_double))[0] = 2.0 if op==3 else 0.0
            ct.cast(units,ct.POINTER(ct.c_longlong))[0] = (dict(connect=185,function=121,**{'return':193}).get(word,0) if op==0 else 50 if op==1 else 300000+n)
            return 7 if bad else 0
        lib = SimpleNamespace(p37_selftest=lambda:0,p37_ui_selftest=lambda:ui,p37_open=lambda _:0,p37_close=lambda:closed.append(True),p37_sample=sample)
        d = SimpleNamespace(**{**driver,'emit':lambda event,**r:events.append((event,r)),'enter':lambda _:None})
        with patch.dict(trial['measure'].__globals__,library=lambda:(lib,'test')):
            if bad or ui:
                with self.assertRaises(ValueError):trial['measure'](Path('.'), {},d)
            else:trial['measure'](Path('.'),{},d)
        self.assertEqual(closed,[] if ui else [True]);return events

    def test_complete_orders_and_failed_isolation_stops(self):
        e=self.exercise(0); rounds=[r for k,r in e if k=='p37_round'];self.assertEqual(len(rounds),48)
        for i in range(0,len(rounds),4):
            self.assertEqual([r['order'] for r in rounds[i:i+4]],list(trial['ORDERS']))
        self.assertTrue(all(len(r['samples_ms'][k])==3 for r in rounds for k in 'IC'))
        self.assertTrue(e[-1][1]['isolated_preview'])
        self.assertEqual(self.exercise(1)[-1],('p37_failure',{'operation':'private_desktop_selftest','code':1}))

    def test_native_failure_releases_handles(self):
        self.assertIn(('p37_failure',{'operation':'count','code':7}), self.exercise(0,True))

if __name__=='__main__':unittest.main()
