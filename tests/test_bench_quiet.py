#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline protocol and rollback checks; no device I/O or hardware results."""
import contextlib
import io
import re
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import bench_quiet as bench
from bench_quiet_power import battery_tick

# Handwritten serial fixtures following runPmQuiet, dumpSysSnap and dumpPmIdle.
QUIET = """[pm] quiet mask=0x0 window=15042ms idle_exits=963/s
[pm]   perf6  together idle 41% long enough 2% longest 12.1ms gaps 63/s
[pm]   prime2 together idle 85% long enough 61% longest 102.0ms gaps 12/s
[pm]   all8   together idle 39% long enough 0% longest 9.7ms gaps 75/s
[pm]   wifi   on=0 armed=0 loops=126.5/s irq=0 kick=0 clock=0 lost=0
[pm]   usbcon on=0 armed=0 waits=0 irq=0 stray=0 clock=0
[pm]   wstick on=0 deferred=0 kicks=0 retries=0
"""
INACTIVE = "[pm] quiet mask=0x0 idle gaps inactive\n" + QUIET[QUIET.index("[pm]   wifi"):]
IDLE = ("[pm] idle mode=1 (0=wfi,1=c4,2=cl5,3=ss3) osi=0 wfi=16764836(5%) "
        "c4=32311800(94%) cl5=0(0%) ss3=0(0%) ui_skip=80493 fail=0 err=0")
SNAP = "[sys] snap: chg_susp=0 gpu_dcvs=1 gpu_ifpc=1/100% cstate=1(95/0/0%) gov=1 press=0 bl_pct=67 smmu_err=0"


class QuietTests(unittest.TestCase):
    def test_window_and_truncated_lines(self):
        row = bench.parse_quiet(QUIET.replace("\n", "\r\n"))
        self.assertEqual(row["groups"]["prime2"]["long_pct"], 61)
        self.assertEqual(row["sources"]["wifi"]["loops"], 126.5)
        self.assertEqual(row["idle_exits_per_s"], 963)
        for bad in ("lost=0", "retries=0", "all8", "window="):
            with self.assertRaises(ValueError):
                bench.parse_quiet(QUIET.replace(bad, ""))
        with self.assertRaises(ValueError):
            bench.parse_quiet(QUIET.replace("61%", "96%"))

    def test_inactive_is_status_not_a_measurement(self):
        self.assertEqual(bench.parse_quiet(INACTIVE, allow_inactive=True)["mask"], 0)
        with self.assertRaises(ValueError):
            bench.parse_quiet(INACTIVE)
        with self.assertRaises(ValueError):
            bench.parse_quiet(INACTIVE.replace("retries=0", ""), allow_inactive=True)

    def test_power_requires_isolated_discharge(self):
        # OPD2515 .310, actual INPUT_SUSPEND sample. Serial mW truncates to an integer.
        s = dict(chg_susp=1, dischg=1, battery_mv=4011, battery_ma=-866, power_mw=3473,
                 uptime_ms=545603, tsens_max_c=42.6, bat_c=32, cpu_perf_mhz=1651,
                 cpu_prime_mhz=384, press=0, gpu_mhz=0, gpu_busy_pct=0, smmu_err=0)
        self.assertEqual(battery_tick(s)["power"]["est_total_mw"], 3473.5)
        for change in (dict(chg_susp=0), dict(dischg=0), dict(battery_ma=866), dict(power_mw=3000)):
            with self.assertRaises(ValueError):
                battery_tick({**s, **change})

    def test_mask_excludes_touch_and_orders_governors(self):
        mask = 0
        for name, bit in bench.STEPS:
            self.assertFalse(mask & bit)
            if name == "cpu":
                self.assertTrue(mask & 0x40)
            mask |= bit
            self.assertFalse(mask & 2)
        self.assertEqual(mask, 0x17fd)

    @patch.object(bench.time, "sleep")
    def test_abort_and_restore(self, _sleep):
        class Transcript:
            def __init__(self):
                self.commands = []

            def serial_exec(self, cmd, pattern, timeout):
                self.commands.append(cmd)
                if len(self.commands) > 1 and self.commands[-2] == "pm quiet 0x1":
                    raise TimeoutError("interrupted after first switch")
                reply = {"sys id": "[opd-id] build_id=test boot=ramdisk",
                         "pm quiet": QUIET if "pm quiet reset" in self.commands else INACTIVE,
                         "sys snap": SNAP, "pm idle status": IDLE,
                         "pm quiet reset": "[pm] quiet mask=0x0, counters reset",
                         "pm quiet 0x1": "[pm] quiet mask=0x1, counters reset",
                         "pm quiet off": "[pm] quiet mask=0x0, counters reset"}[cmd]
                if not re.search(pattern, reply):
                    raise AssertionError((pattern, reply))
                return reply

        with tempfile.TemporaryDirectory() as tmp:
            pad = Transcript()
            with self.assertRaises(RuntimeError):
                bench.sweep(pad, {"build_id": "wrong"}, Path(tmp))
            self.assertEqual(pad.commands, ["sys id"])
            with contextlib.redirect_stdout(io.StringIO()), self.assertRaises(TimeoutError):
                bench.sweep(pad, {"build_id": "test"}, Path(tmp))
            self.assertEqual(pad.commands[-1], "pm quiet off")


if __name__ == "__main__":
    unittest.main()
