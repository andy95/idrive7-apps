#!/usr/bin/env python3
import json
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import import_plates as imp  # noqa: E402


class ImportPlatesTests(unittest.TestCase):
    def test_clean_ascii_and_norm(self):
        self.assertEqual(imp.clean_ascii('Wrocław · Łódź\t\n|'), 'Wroclaw · Lodz /')
        self.assertEqual(imp.normalize_plate(' wa-1234x '), 'WA1234X')

    def test_load_tsv_and_build_seed(self):
        with tempfile.TemporaryDirectory() as tmp:
            tsv = os.path.join(tmp, 'plates.tsv')
            with open(tsv, 'w', encoding='utf-8') as f:
                f.write('# plate\tbrand\tmodel\tcolor\tcounty\tprovince\n')
                f.write('WX9001A\tBMW\t330i\tCzarny\tWarszawa\tMazowieckie\n')
                f.write('# comment\n')
                f.write('KR7002B\tSkoda\tSuperb\tSrebrny\tKrakow\tMalopolskie\n')
            records = imp.load_tsv(tsv)
            self.assertEqual(len(records), 2)
            seed_dir = os.path.join(tmp, 'seed')
            seed_path, meta1 = imp.build_seed(records, seed_dir)
            with open(seed_path, encoding='utf-8') as f:
                seed = json.load(f)
            self.assertEqual(seed['WX9001A'], 'BMW|330i|Czarny|Warszawa|Mazowieckie')
            _, meta2 = imp.build_seed(records, seed_dir)
            self.assertEqual(meta1['syncedAt'], meta2['syncedAt'])
            self.assertEqual(meta1['sha256'], meta2['sha256'])


if __name__ == '__main__':
    unittest.main()
