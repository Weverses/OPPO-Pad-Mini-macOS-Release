#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Measure WindowServer submission cadence in one OPD2515 'gpu lat' dump.

With --events, use the display ring's confirmed latches instead of bursts.
A burst is a cluster of large submissions, not a frame ID. The span includes
queueing and interrupt latency; the gap can contain unrelated GPU work.
"""
import argparse
import re
from bisect import bisect_right
from pathlib import Path
from statistics import median


def read_submissions(text, pid, min_words=32000):
    totals = re.findall(r"\[gpu\] lat total=(\d+)", text)
    rows = [line.split() for line in text.splitlines() if line.startswith("[lat] ")]
    if totals != [str(len(rows))] or text.count("[gpu] lat end") != 1:
        raise ValueError("expected one complete capture; shorten the window if the ring wrapped")
    irqs = {}
    for line in text.splitlines():
        if line.startswith("[wake] "):
            _, fence, irq, *_ = line.split()
            if fence in irqs:
                raise ValueError(f"duplicate wake fence {fence}")
            irqs[fence] = int(irq)
    # Opd2515GpuProbe.cpp: pid fence method words flags retries pages accesses entry_ns ...
    return sorted((int(r[9]), irqs.get(r[2])) for r in rows
                  if int(r[1]) == pid and int(r[4]) >= min_words)


def measure(jobs, release_us, gap_ms):
    start = release_us * 1000
    bursts = []
    for entry, irq in jobs:
        if not start <= entry < start + 705_000_000:
            continue
        if not bursts or entry - bursts[-1][-1][0] >= gap_ms * 1_000_000:
            bursts.append([])
        bursts[-1].append((entry, irq))
    if len(bursts) < 2:
        raise ValueError("too few bursts; check WindowServer PID and HID release timestamp")
    if any(not b[-1][1] or b[-1][1] < b[-1][0] for b in bursts):
        raise ValueError("missing or invalid final IRQ; cannot measure the inter-burst gap")
    periods = [b[0][0] - a[0][0] for a, b in zip(bursts, bursts[1:])]
    spans = [b[-1][1] - b[0][0] for b in bursts]
    gaps = [b[0][0] - a[-1][1] for a, b in zip(bursts, bursts[1:])]
    return (f"bursts={len(bursts)} pairs={sum(len(b) == 2 for b in bursts)} "
            f"period_p50_ms={median(periods)/1e6:.3f} span_p50_ms={median(spans)/1e6:.3f} "
            f"gap_p50_ms={median(gaps)/1e6:.3f}")


def read_swaps(text):
    """Read consecutive fb events pages, with or without the [F] prefix."""
    if "[fb-events] ERROR" in text:
        raise ValueError("expired framebuffer event page")
    expected = None
    latches = []
    requests = {}
    page_rows = 0
    paged = "[fb-events] END" in text
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("[fb-events] END"):
            count = re.search(r"count=(\d+)", line)
            if not count or int(count[1]) != page_rows:
                raise ValueError("incomplete framebuffer event page")
            page_rows = 0
            continue
        if line.startswith("[F]"):
            line = line[3:].strip()
        elif not line or not line[0].isdigit():
            continue
        page_rows += 1
        seq, us, stage, back, _, _ = map(int, line.split())
        if expected is not None and seq != expected:
            raise ValueError(f"missing or out-of-order swap event: expected {expected}, got {seq}")
        expected = (seq + 1) & 0xffffffff
        # The validation record can precede the previous swap's latch.
        # Correlate by the driver's distance, never by event adjacency.
        key = (seq - back) & 0xffffffff
        if stage == 1 and back == 0:
            requests[seq] = [us, None]
        elif stage == 4 and back >= 0 and key in requests:
            requests[key][1] = us
        elif stage == 5:
            if latches and us <= latches[-1][0]:
                raise ValueError("non-monotonic latch timestamps")
            validation, flip = requests.pop(key, (None, None)) if back >= 0 else (None, None)
            latches.append((us, validation, flip))
    if paged and page_rows:
        raise ValueError("unterminated framebuffer event page")
    return latches


def read_latches(text):
    return [row[0] for row in read_swaps(text)]


def long_intervals(swaps, jobs, start, end, hz):
    """Partition long latch intervals; unmatched intervals still count in coverage."""
    entries = [job[0] for job in jobs]
    matched = total = 0
    parts = [0] * 5
    for (prev, old, _), (now, current, flip) in zip(swaps, swaps[1:]):
        if not start <= prev < now <= end or (now - prev) * hz <= 1_500_000:
            continue
        total += 1
        if old is None or current is None or flip is None or not old < current <= flip <= now:
            continue
        left = bisect_right(entries, old * 1000)
        right = bisect_right(entries, current * 1000)
        if left >= right:
            continue
        first, last = entries[left], entries[right - 1]
        irq = jobs[right - 1][1]
        if irq is None or not last <= irq <= flip * 1000:
            continue
        # Clip overlapped work to this interval. No GPU time is attributed
        # twice when a submission precedes the previous latch.
        lo = prev * 1000
        edges = [lo, max(lo, first), max(lo, last), max(lo, irq), max(lo, flip * 1000), now * 1000]
        for i, (a, b) in enumerate(zip(edges, edges[1:])):
            parts[i] += b - a
        matched += 1
    summary = f"long={total} matched={matched}"
    if matched:
        names = ("pre_submit", "between_submits", "last_to_irq", "irq_to_flip", "flip_to_latch")
        summary += " mean_ms " + " ".join(
            f"{key}={ns / matched / 1e6:.3f}" for key, ns in zip(names, parts))
    return summary


def active_window(latches, start, end, hz):
    # Keep only whole intervals. No credit for time before the first latch
    # or after the last one; neither boundary is an observed frame.
    points = [us for us in latches if start <= us <= end]
    if len(points) < 2:
        raise ValueError("fewer than two latches in the requested window")
    periods = [b - a for a, b in zip(points, points[1:])]
    single = sum(round(us * hz / 1e6) == 1 for us in periods)
    return (f"intervals={len(periods)} one_cycle={single} "
            f"latches_per_s={len(periods)*1e6/sum(periods):.1f} "
            f"p50_ms={median(periods)/1000:.2f} max_ms={max(periods)/1000:.2f}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dump", type=Path)
    parser.add_argument("--pid", type=int, help="WindowServer PID for a gpu lat dump")
    parser.add_argument("--events", action="store_true", help="read contiguous fb events pages")
    parser.add_argument("--gpu", type=Path, help="pair fb events with a simultaneous gpu lat dump")
    parser.add_argument("--hz", type=int, default=144, choices=(60, 90, 120, 144))
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--release-us", type=int, help="ts_us from HID multi done (435 ms drag)")
    action.add_argument("--tap-us", type=int, help="ts_us from tap done (Stage Manager)")
    args = parser.parse_args()
    try:
        if args.gpu and (not args.events or args.pid is None):
            parser.error("--gpu requires --events and --pid")
        if args.events:
            swaps = read_swaps(args.dump.read_text())
            latches = [row[0] for row in swaps]
            jobs = read_submissions(args.gpu.read_text(), args.pid, 10000) if args.gpu else None
            if args.tap_us is not None:
                t = args.tap_us
                windows = [("switch", t, t + 425_000)]
            else:
                t = args.release_us
                windows = [("drag", t - 435_000, t), ("inertia", t, t + 705_000)]
            for phase, start, end in windows:
                print(phase, active_window(latches, start, end, args.hz))
                if jobs is not None:
                    print(phase, long_intervals(swaps, jobs, start, end, args.hz))
            return
        if args.pid is None or args.release_us is None:
            parser.error("gpu lat requires --pid and --release-us")
        jobs = read_submissions(args.dump.read_text(), args.pid)
        for threshold in (4, 6, 8):
            print(f"threshold_ms={threshold}", measure(jobs, args.release_us, threshold))
    except (ValueError, IndexError, OSError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
