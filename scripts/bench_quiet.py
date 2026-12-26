#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""One RAM boot, one added switch per window. No touch, PSCI or charging changes."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import time

from daily_workload_lib import parse_kv_numbers, parse_pm_idle, parse_sys_snap
from pad_connect import compare_build_identity, load_image_meta, parse_build_info
from pad_ui import PadUI

ROOT = Path(__file__).resolve().parents[1]
# CPU parking requires an already parked GPU. Exercise the console late in the sweep.
STEPS = (("base", 0), ("wifi", 1), ("bt", 8), ("audio", 4), ("frpc", 32),
         ("dpaud", 1024), ("pen", 256), ("btn", 512), ("gpu", 64),
         ("cpu", 128), ("usb", 16), ("wstick", 4096))
WINDOW_S = 15


def parse_quiet(text: str, *, allow_inactive: bool = False) -> dict:
    groups = {}
    sources = {}
    for name, body in re.findall(r"\[pm\][ \t]+(\w+)[ \t]+([^\r\n]+)", text):
        if name in ("perf6", "prime2", "all8"):
            m = re.fullmatch(r"together idle (\d+)% long enough (\d+)% longest (\d+\.\d+)ms gaps (\d+)/s\s*", body)
            if not m:
                raise ValueError(f"Invalid cluster counters: {body}")
            if not 0 <= int(m[2]) <= int(m[1]) <= 100:
                raise ValueError(f"Impossible co-idle duration: {body}")
            groups[name] = dict(idle_pct=int(m[1]), long_pct=int(m[2]),
                                longest_ms=float(m[3]), gaps_per_s=int(m[4]))
        elif body.startswith("on="):
            fields = parse_kv_numbers(body)
            if name == "usbcon":
                required = {"on", "armed", "waits", "irq", "stray", "clock"}
            elif name == "wstick":
                required = {"on", "deferred", "kicks", "retries"}
            else:
                required = {"on", "armed", "loops", "irq", "kick", "clock", "lost"}
            if not required <= fields.keys():
                raise ValueError(f"Incomplete counters: {name} {body}")
            sources[name] = fields
    header = re.search(r"\[pm\]\s+quiet mask=(0x[\da-fA-F]+) window=(\d+)ms idle_exits=(\d+)/s", text)
    if not {"usbcon", "wstick"} <= sources.keys():
        raise ValueError("Incomplete pm quiet reply")
    if allow_inactive and re.search(r"\[pm\]\s+quiet mask=0x0 idle gaps inactive\b", text):
        return dict(mask=0, sources=sources)
    if not header or len(groups) != 3:
        raise ValueError("Incomplete pm quiet reply")
    return dict(mask=int(header[1], 16), window_ms=int(header[2]), idle_exits_per_s=int(header[3]),
                groups=groups, sources=sources)


def sweep(pad: PadUI, meta: dict, folder: Path) -> None:
    def query(cmd: str, pattern: str) -> str:
        text = pad.serial_exec(cmd, pattern, timeout=8)
        with (folder / "serial.log").open("a") as log:
            print(f"> {cmd}\n{text.strip()}", file=log)
        return text

    def read_quiet(*, allow_inactive: bool = False) -> dict:
        return parse_quiet(query("pm quiet", r"\[pm\]\s+wstick .*retries=\d+"), allow_inactive=allow_inactive)

    def health() -> dict:
        snap = parse_sys_snap(query("sys snap", r"smmu_err=\d+"))
        if not {"smmu_err", "press", "cstate", "bl_pct", "gov", "gpu_dcvs", "gpu_ifpc", "chg_susp"} <= snap.keys():
            raise ValueError("Incomplete sys snap reply")
        if snap["smmu_err"] or snap["press"] or snap["cstate"] != 1 or not snap["bl_pct"]:
            raise RuntimeError(f"Need an awake C4 desktop without SMMU or thermal errors: {snap}")
        return snap

    live = parse_build_info(query("sys id", r"\[opd-id\].*boot="))
    match = compare_build_identity(live, meta, expect_boot="ramdisk")
    if not match["match"]:
        raise RuntimeError("; ".join(match["reasons"]))
    if read_quiet(allow_inactive=True)["mask"] != 0:
        raise RuntimeError("Start with pm quiet off")
    before = health()
    mask = 0
    print("added    mask    exits/s  perf6≥9.144ms  prime2≥9.144ms   ΔC4")
    try:
        for name, bit in STEPS:
            mask |= bit
            if bit:
                query(f"pm quiet {mask:#x}", rf"quiet mask={mask:#x}, counters reset")
            time.sleep(4)  # exclude IRQ setup, the 2 s audio grace period and governor settling
            start = parse_pm_idle(query("pm idle status", r"ui_skip=.*err="))
            query("pm quiet reset", rf"quiet mask={mask:#x}, counters reset")
            time.sleep(WINDOW_S)  # no host polling in the idle window
            row = read_quiet()
            end = parse_pm_idle(query("pm idle status", r"ui_skip=.*err="))
            after = health()
            if abs(row["window_ms"] - WINDOW_S * 1000) > 1000:
                raise RuntimeError(f"{name}: unexpected sampling window; see serial.log")
            if (row["mask"] != mask or start.get("mode") != 1 or end.get("mode") != 1
                    or end["fail"] != start["fail"] or end["c4"] < start["c4"]):
                raise RuntimeError(f"{name}: unexpected mask or idle failure; see serial.log")
            if any(before[k] != after[k] for k in ("bl_pct", "gov", "gpu_dcvs", "gpu_ifpc", "chg_susp")):
                raise RuntimeError(f"{name}: preconditions changed; see serial.log")
            row.update(added=name, build_id=live["build_id"], snap=after,
                       idle_delta={k: end[k] - start[k] for k in ("wfi", "c4", "cl5", "ss3")})
            with (folder / "windows.jsonl").open("a") as out:
                print(json.dumps(row), file=out)
            groups = row["groups"]
            print(f"{name:7} {mask:#06x} {row['idle_exits_per_s']:8} "
                  f"{groups['perf6']['long_pct']:12}% {groups['prime2']['long_pct']:14}% "
                  f"{row['idle_delta']['c4']:7}", flush=True)
            for source, stats in row["sources"].items():
                if not stats["on"]:
                    continue
                missing_irq = source in ("pen", "btn", "usbcon") and stats["armed"] != 1
                if missing_irq or stats.get("armed") == 2 or stats.get("lost", 0):
                    raise RuntimeError(f"{source}: IRQ fallback or lost event; see serial.log")
    finally:
        query("pm quiet off", r"quiet mask=0x0, counters reset")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("image", type=Path, help="RAM image with its .meta.json sidecar")
    image = ap.parse_args().image
    if not image.is_file():
        ap.error(f"image not found: {image}")
    meta = load_image_meta(image)
    if not meta or meta.get("build_id") in (None, "", "unknown"):
        ap.error("missing image build identity")
    folder = ROOT / "out" / time.strftime("quiet-%Y%m%d-%H%M%S")
    folder.mkdir(parents=True)
    print(folder, flush=True)
    with PadUI(lease_owner="bench_quiet") as pad:
        sweep(pad, meta, folder)


if __name__ == "__main__":
    main()
