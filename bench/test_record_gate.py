"""Strict completeness and deterministic-output checks for RECORD gates."""
import csv
import tempfile
import unittest
from pathlib import Path

import record_gate
from record_bench import COLUMNS


class RecordGateTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.path = Path(tmp.name) / "measurements.csv"
        self.manifest = [{"suite": "group", "input": "one", "bytes": 100, "hash": "a" * 64}]
        self.rows = []
        for rep in range(1, 4):
            self.rows.extend([
                ["group", "one", 100, "a" * 64, "base", rep, 70, "b" * 64,
                 1.0, 1.0, 900, 1.0, 1.0, 800, True, "c" * 64, "default"],
                ["group", "one", 100, "a" * 64, "candidate", rep, 60, "d" * 64,
                 0.2, 0.2, 300, 0.1, 0.1, 250, True, "e" * 64, "-3 --transform split"],
            ])

    def load(self):
        with self.path.open("w", newline="") as out:
            writer = csv.writer(out)
            writer.writerow(COLUMNS)
            writer.writerows(self.rows)
        return record_gate.load(self.path, self.manifest, "default")

    def test_complete(self):
        metrics, candidate, archives = self.load()
        self.assertEqual(metrics["group", "candidate"], (60, .2, .1, 300, 250))
        self.assertEqual(candidate, "e" * 64)
        self.assertEqual(archives["group", "one", "candidate"], (60, "d" * 64))

    def test_reject_missing_repetition(self):
        self.rows.pop()
        with self.assertRaisesRegex(ValueError, "incomplete repetitions"):
            self.load()

    def test_reject_inconsistent_archive(self):
        self.rows[-1][6] = 61
        with self.assertRaisesRegex(ValueError, "nondeterministic"):
            self.load()

    def test_reject_inexact(self):
        self.rows[-1][14] = False
        with self.assertRaisesRegex(ValueError, "exact restore"):
            self.load()

    def test_reject_mixed_binary(self):
        self.rows[-1][15] = "f" * 64
        with self.assertRaisesRegex(ValueError, "mixed binaries"):
            self.load()

    def test_reject_duplicate(self):
        self.rows.append(self.rows[-1])
        with self.assertRaisesRegex(ValueError, "duplicate"):
            self.load()


if __name__ == "__main__":
    unittest.main()
