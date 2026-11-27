"""P36 independent upper bound and gate checks; no database access."""
import runpy
import unittest
from pathlib import Path

trial = runpy.run_path(str(Path(__file__).resolve().parents[2]/'tools'/'space_budget_trial.py'))


class BudgetTrial(unittest.TestCase):
    def test_upper_bound_distinguishes_missing_rare_and_common(self):
        oracle = lambda s: trial['rarity_oracle'](s.encode('utf-16le'), 'abcd')
        self.assertEqual(oracle('ABC!xyz\0abcd'), (False,False))
        self.assertEqual(oracle('ABC'+'!'*512+'bcd'), (True,False))
        self.assertEqual(oracle('🙂'*255+'AbCd'), (True,True))
        # The nine separated abc occurrences are too common for positional constraints;
        # native LIKE is false, but the ideal <=8-window policy cannot reject.
        self.assertEqual(oracle(('abc'+'!'*509)*9+'bcd'), (True,True))

    def test_both_words_and_inclusive_payload_limit(self):
        ev={w:{'B44':[1,10]} for w in ('function','return')}
        self.assertTrue(trial['eligible'](ev,1048576))
        self.assertFalse(trial['eligible'](ev,1048577))
        ev['return']['B44']=[0,10]
        self.assertFalse(trial['eligible'](ev,100))


if __name__=='__main__':
    unittest.main()
