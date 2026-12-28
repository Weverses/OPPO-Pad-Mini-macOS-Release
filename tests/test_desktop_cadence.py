#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from desktop_cadence import long_intervals, read_latches, read_swaps  # noqa: E402


class CadenceTest(unittest.TestCase):
    def test_overlap_and_clock_units(self):
        events = """[F] 4294967294 2000 1 0 1 0
[F] 4294967295 6000 4 1 1 0
[F] 0 7000 1 0 2 1
[F] 1 8000 5 3 2 1
[fb-events] END count=4 unmatched=0
[F] 2 13000 4 2 1 0
[F] 3 22000 5 3 1 0
[fb-events] END count=2 unmatched=0"""
        self.assertEqual(read_latches(events), [8000, 22000])
        jobs = [(3000000, 5500000), (6500000, 12000000)]
        self.assertEqual(long_intervals(read_swaps(events), jobs, 8000, 22000, 144),
                         "long=1 matched=1 mean_ms pre_submit=0.000 between_submits=0.000 "
                         "last_to_irq=4.000 irq_to_flip=1.000 flip_to_latch=9.000")

    def test_missing_and_misordered_timestamps_are_not_fast_frames(self):
        swaps = [(8000, 4000, 6000), (22000, 12000, 14000), (29000, 27000, 28000)]
        for jobs in ([], [(9000000, None)], [(9000000, 16000000)]):
            self.assertEqual(long_intervals(swaps, jobs, 0, 30000, 144), "long=1 matched=0")
        with self.assertRaises(ValueError):
            read_swaps("1 7000 1 0 1 0\n3 9800 5 2 1 0")


if __name__ == "__main__":
    unittest.main()
