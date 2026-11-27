"""Exhaustive D-bit membership check; generated ASCII tokens, no database or disk fixture."""
import itertools
import runpy
import unittest
from pathlib import Path


class Alphabet(unittest.TestCase):
    def test_all_slots_without_assuming_index_order(self):
        codec = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools' / 'space_partition_codec.py'))
        grams = [''.join(t) for t in itertools.product('abcdefghijklmnopqrstuvwxyz0123456789', repeat=3)]
        masks = [codec['encode']('-'.join(grams[k::2]), 'D', {}) for k in (0, 1)]
        for mask in masks:
            self.assertEqual(len(mask), 5832)
            self.assertEqual(sum(x.bit_count() for x in mask), 23328)
        self.assertTrue(all((a ^ b) == 255 for a, b in zip(*masks)))
        for i, gram in enumerate(grams):
            req = codec['prepare'](gram, 'D', {})
            self.assertTrue(codec['possible'](masks[i % 2], 'D', req))
            self.assertFalse(codec['possible'](masks[1-i % 2], 'D', req))


if __name__ == '__main__':
    unittest.main()
