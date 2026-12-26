#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare quiet off vs. a verified mask on battery, without SSH or changing idle mode."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import time

from bench_quiet import ROOT, parse_quiet
from daily_workload_lib import (estimate_power_mw, evaluate_battery_isolation, parse_ddr_status,
                                parse_kv_numbers, parse_sys_snap, parse_thermal_gov, summarize_phase)
from pad_connect import compare_build_identity, load_image_meta, parse_build_info
from pad_ui import PadUI


def battery_tick(s: dict) -> dict:
    if not (s["chg_susp"] == s["dischg"] == 1 and s["battery_ma"] < 0 and s["battery_mv"] > 0):
        raise ValueError("Power window not on battery")
    # Same gauge and signed-current convention as daily_workload; USB input during
    # INPUT_SUSPEND is modelled as zero. Check measured IBUS separately at both ends.
    power = estimate_power_mw(dict(vbatMv=s["battery_mv"], ibatMa=s["battery_ma"], chgSusp=s["chg_susp"]))
    if abs(power["est_total_mw"] - s["power_mw"]) > 1:
        raise ValueError("Gauge power disagrees with voltage and current")
    return dict(host_ts=time.time(), serial_snap=s, uptime_ms=s["uptime_ms"], power=power,
                battery=dict(chg_susp=s["chg_susp"], dischg=s["dischg"],
                             vbat_mv=s["battery_mv"], ibat_ma=s["battery_ma"]),
                thermal=dict(max_c=s["tsens_max_c"], bat_c=s["bat_c"]),
                cpu=dict(perf_mhz=s["cpu_perf_mhz"], prime_mhz=s["cpu_prime_mhz"], pressure=s["press"]),
                gpu=dict(mhz=s["gpu_mhz"], busy_pct=s["gpu_busy_pct"]), smmu_err=s["smmu_err"])


def measure(pad: PadUI, meta: dict, scene: str, mask: int, root: Path) -> None:
    def query(cmd: str, pattern: str) -> str:
        text = pad.serial_exec(cmd, pattern, timeout=7)
        with (root / "serial.log").open("a") as log:
            print(time.strftime("%H:%M:%S"), ">", cmd, "\n" + text, file=log)
        return text

    def idle() -> dict:
        v = parse_kv_numbers(query("lpm idle", r"ui_skip=.*err="))
        if v["mode"] not in (1, 2) or (v["mode"] == 2 and not v["osi"]) or v["fail"] or v["err"]:
            raise RuntimeError(f"Unexpected idle state: {v}")
        return v

    def panel_epoch() -> int:
        v = parse_kv_numbers(query("btn idle status", r"ulpsOk="))
        if v["screenOff"] != int(scene == "dark") or (scene == "dark" and not (v["dcsOk"] and v["ulpsOk"])):
            raise RuntimeError(f"Expected {scene} screen, see serial.log")
        return v["epoch"]

    def snap() -> dict:
        s = parse_sys_snap(query("sys snap", r"smmu_err="))
        if (s["smmu_err"] or s["soc"] <= 30 or s["press"] or s["tsens_max_c"] >= 80
                or not s["gov"] or s["cstate"] != mode or (scene == "lit" and not s["bl_pct"])):
            raise RuntimeError(f"Unstable system: {s}")
        return s

    def quiet(*, allow_inactive: bool = False) -> dict:
        return parse_quiet(query("pm quiet", r"wstick .*retries=\d+"), allow_inactive=allow_inactive)

    def check_usb() -> None:
        r = query("rproc bat", r"\[bat\] power:.*usb=")
        if not re.search(r"usb=\d+\(\d+mV/0mA\)", r):
            raise RuntimeError("USB input current not confirmed zero; see serial.log")

    live = parse_build_info(query("sys id", r"\[opd-id\].*boot="))
    identity = compare_build_identity(live, meta, expect_boot="ramdisk")
    if not identity["match"]:
        raise RuntimeError("; ".join(identity["reasons"]))
    mode = idle()["mode"]
    epoch = panel_epoch()
    first = snap()
    if first["chg_susp"] or quiet(allow_inactive=True)["mask"]:
        raise RuntimeError("Start with charging allowed and pm quiet off")

    def window(tag: str, bits: int) -> None:
        folder = root / tag
        folder.mkdir()
        query(f"pm quiet {bits:#x}", rf"quiet mask={bits:#x}, counters reset")
        time.sleep(5)
        tg = parse_thermal_gov(query("s6 thermal gov status", r"\[thermal\] gov="))
        if not tg["gov"] or not tg["running"] or tg["pressure"] or panel_epoch() != epoch:
            raise RuntimeError("Thermal policy or screen state changed")
        # A brief UFS boost at start invalidates strict matching. Wait for the
        # automatic governor, never force a vote or drop samples within a window.
        deadline = time.monotonic() + 5
        while True:
            ddr = parse_ddr_status(query("ddr status", r"\[ddr\]"))
            if ddr["auto"] == 1 and ddr["cur_kbps"] == 4800000:
                break
            if time.monotonic() >= deadline:
                raise RuntimeError("DDR did not settle at automatic low vote")
            time.sleep(0.35)
        check_usb()
        start = idle()
        query("pm quiet reset", rf"quiet mask={bits:#x}, counters reset")
        ticks = []
        t = time.monotonic()
        with (folder / "ticks.jsonl").open("w") as f:
            for i in range(21):  # INPUT_SUSPEND refreshes the gauge every two seconds
                time.sleep(max(0, t + i * 2 - time.monotonic()))
                s = snap()
                if any(first[k] != s[k] for k in ("gov", "gpu_ifpc", "gpu_dcvs", "bl_pct")):
                    raise RuntimeError("Governor or brightness changed; see serial.log")
                tick = dict(phase=scene, **battery_tick(s))
                print(json.dumps(tick), file=f, flush=True)
                ticks.append(tick)
        r = quiet()
        end = idle()
        check_usb()
        if (panel_epoch() != epoch or r["mask"] != bits or end["c4"] < start["c4"]
                or start["mode"] != mode or end["mode"] != mode):
            raise RuntimeError(f"{tag}: mode, mask or screen changed")
        if any(s.get("lost") or s.get("armed") == 2 for s in r["sources"].values() if s["on"]):
            raise RuntimeError(f"{tag}: IRQ fallback or lost event")
        delta = {k: end[k] - start[k] for k in ("cl5", "cl5_den", "c4_fb", "fail", "c4", "ui_skip")}
        pre = dict(gpu_dcvs=first["gpu_dcvs"], gpu_ifpc=first["gpu_ifpc"], thermal_gov=tg["gov"],
                   freq_gov=first["gov"], ddr_auto=ddr["auto"], ddr_kbps=ddr["cur_kbps"], idle_mode=mode,
                   bl_pct=first["bl_pct"], interval_s=2, sample_on_spike=False, with_serial=True,
                   chg_susp=ticks[0]["battery"]["chg_susp"])
        info = dict(tag=tag, build_info=live["build_id"], preconditions=pre, source="USB serial sys snap",
                    batt_suspend=dict(requested=True), battery_isolation=evaluate_battery_isolation(ticks),
                    idle_delta=delta, mask=bits, quiet=r, screen_epoch=epoch)
        phase = summarize_phase(scene, ticks)
        if not 39.5 <= phase["duration_s"] <= 40.5:
            raise RuntimeError("Sampling window overrun")
        report = dict(meta=info, phases=[phase])
        (folder / "report.json").write_text(json.dumps(report, indent=2) + "\n")
        print(tag, hex(bits), phase["est_total_mw"], "exits/s", r["idle_exits_per_s"], "idle Δ", delta, flush=True)

    try:
        for pair in (("a1", "b1"), ("b2", "a2")):
            try:
                query("batt suspend 120", r"guard timer armed for 120s")
                time.sleep(12)
                for tag in pair:
                    window(tag, mask if tag.startswith("b") else 0)
            finally:
                query("batt resume", r"INPUT_SUSPEND OFF.*send_rc=0")
    finally:
        query("pm quiet off", r"quiet mask=0x0, counters reset")
        if parse_sys_snap(query("sys snap", r"smmu_err="))["chg_susp"] or quiet(allow_inactive=True)["mask"]:
            raise RuntimeError("Check batt resume and pm quiet off")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("image", type=Path)
    ap.add_argument("scene", choices=("lit", "dark"))
    ap.add_argument("--mask", required=True, type=lambda x: int(x, 0), help="Verified non-touch mask")
    args = ap.parse_args()
    meta = load_image_meta(args.image)
    if not args.image.is_file() or not meta or meta.get("build_id") in (None, "", "unknown"):
        ap.error("missing RAM image or build identity")
    if args.mask <= 0 or args.mask & ~0x17fd:
        ap.error("expected a nonzero mask without touch or reserved bits")
    root = ROOT / "out" / time.strftime("quiet-power-%Y%m%d-%H%M%S")
    root.mkdir()
    print(root, args.scene, hex(args.mask), flush=True)
    with PadUI(lease_owner="bench_quiet_power", lease_wait=25) as pad:
        measure(pad, meta, args.scene, args.mask, root)
    for i in (1, 2):
        subprocess.run([sys.executable, ROOT / "scripts/daily_workload.py", "diff", root / f"a{i}", root / f"b{i}",
                        "--strict", "--out", root / f"diff{i}.md"], check=True)


if __name__ == "__main__":
    main()
