#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run a local MotionMark 1.3.1 checkout at Safari's detected 60 fps on OPD2515.

Quit Safari first. LaunchServices passes a WebKit argument to this process only.
The page reports its own frame-rate target before any test can start.
"""
import argparse
import io
import json
import math
import os
from pathlib import Path
import queue
import re
import subprocess
import sys
import tarfile
import threading
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from pad_ui import PadUI
from daily_workload_lib import parse_ddr_status, parse_gpu_status, parse_sys_snap

SCENES = {"Multiply", "Canvas Arcs", "Leaves", "Paths", "Canvas Lines", "Images", "Design", "Suits"}
PREFERENCE = "WebKitExperimentalPreferPageRenderingUpdatesNear60FPSEnabled"


def pack(source):
    if (source / "version").read_text().strip() != "1.3.1" or not (source / "index.html").is_file():
        raise ValueError("Pass the MotionMark 1.3.1 directory containing index.html")
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode="w") as tar:
        for path in sorted(source.rglob("*")):
            rel = path.relative_to(source)
            if not path.is_file() or path.is_symlink() or any(x.startswith(".") for x in rel.parts):
                continue
            tar.add(path, arcname=str("MotionMark" / rel), recursive=False)
        for name in ("motionmark.rb", "motionmark.html"):
            tar.add(HERE / name, arcname=name)
    return data.getvalue()


def snapshot(pad, output, label):
    text = "\n".join(pad.serial_exec(cmd, rx, timeout=10) for cmd, rx in [
        ("gpu status", r"\[gpu\] rptr="), ("sys snap", r"smmu_err=\d+"), ("gpu agx", r"\[agx\] END")])
    (output / (label + ".log")).write_text(text)
    if "up=1 chip=0x44030a20" not in text or "lost=0 back=0" not in text or not re.search(r"smmu_err=0\b", text):
        raise RuntimeError(f"Inspect GPU status in {label}.log")
    return text


def record_report(output):
    initial = (output / "start.log").read_text()
    gpu, sysinfo = parse_gpu_status(initial), parse_sys_snap(initial)
    ddr = parse_ddr_status((output / "ddr-status").read_text())
    pre = dict(gpu_dcvs=gpu["dcvs"], gpu_ifpc=gpu["ifpc"], freq_gov=sysinfo["gov"],
               ddr_auto=ddr["auto"], ddr_kbps=ddr["cur_kbps"], bl_pct=sysinfo["bl_pct"],
               chg_susp=sysinfo["chg_susp"], with_serial=True, sample_on_spike=False)
    result = json.loads((output / "motion.json").read_text())
    phases = []
    for name, rows in result["samples"].items():
        # main.js subtracts the ramp start time: negative samples are warmup.
        active = [t for t, _, _ in rows if t >= 0]
        phases.append(dict(name=name, samples=len(active), duration_s=(active[-1] - active[0]) / 1000))
    meta = dict(tag=output.name, scenario="MotionMark 1.3.1", preconditions=pre,
                build_info=(output / "start.txt").read_text().splitlines()[0])
    (output / "report.json").write_text(json.dumps(dict(meta=meta, phases=phases), indent=2) + "\n")


def run(pad, ssh, payload, output):
    def remote(cmd, data=None):
        return subprocess.check_output([*ssh, cmd], input=data, timeout=25).decode().strip()

    def state(label):
        text = remote("""set -e
sysctl -n kern.opd2515.build_info | grep 'model=OPD2515 '
ioreg -r -c AGXAccelerator -l | grep '"MetalPluginName" = "TurnipMetal"'
codesign -dvvv /System/Library/Extensions/TurnipMetal.bundle 2>&1 | grep '^CDHash='
ps -A -o pid=,comm= | grep -E '/(WindowServer|Finder|Dock|Safari|com.apple.WebKit.GPU|MTLCompilerService)$'
for d in "$HOME/Library/Logs/DiagnosticReports" /Library/Logs/DiagnosticReports; do
  if test -d "$d"; then find "$d" -maxdepth 1 -name '*.ips' -print 2>/dev/null | sed 's|.*/||' | sort; fi
done""")
        (output / (label + ".txt")).write_text(text + "\n")
        return {line for line in text.splitlines() if line.endswith(".ips")}

    if remote("pgrep -x Safari || true"):
        sys.exit("Quit Safari before the run so the process-only preference can take effect.")
    before = state("start")
    snapshot(pad, output, "start")
    for cmd, rx in [("dpu fps", "fps="), ("ddr status", r"\[ddr\]"), ("fb stats", r"\[fb\] direct:")]:
        (output / cmd.replace(" ", "-")).write_text(pad.serial_exec(cmd, rx))
    temp = remote('mktemp -d /private/tmp/turnip-mm.XXXXXXXX')
    if not re.fullmatch(r"/private/tmp/turnip-mm\.[a-zA-Z0-9]{8}", temp):
        raise RuntimeError("Invalid temporary directory")
    try:
        remote(f'cd {temp} && tar -xf -', payload)
        with (output / "server.log").open("w") as err:
            web = subprocess.Popen([*ssh, f'cd {temp} && exec /usr/bin/ruby motionmark.rb'],
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err, text=True)
            incoming = queue.Queue()

            def reader():
                for line in web.stdout:
                    incoming.put(line)
                incoming.put(None)

            threading.Thread(target=reader, daemon=True).start()
            try:
                port = int(incoming.get(timeout=20))
                remote(f"open -a Safari http://localhost:{port}/MotionMark/index.html --args -{PREFERENCE} YES")
                collect(pad, incoming, output)
            finally:
                web.stdin.close()
                try:
                    web.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    web.terminate()
                    web.wait(timeout=5)
    finally:
        remote(f'rm -R {temp}')
        snapshot(pad, output, "finish")
        pad.shot(output / "screen.png", scale=3)
        print("New diagnostics:", sorted(state("finish") - before), flush=True)
    record_report(output)


def collect(pad, incoming, output):
    end = time.monotonic() + 480
    began = 0
    with (output / "events.jsonl").open("w") as stream:
        while time.monotonic() < end:
            try:
                line = incoming.get(timeout=75)
            except queue.Empty:
                raise RuntimeError("No MotionMark progress for 75 seconds") from None
            if not line:
                raise RuntimeError("Local server exited; see server.log")
            event, data = json.loads(line)
            stream.write(line)
            stream.flush()
            if event == "begin":
                began += 1
                print(time.strftime("%T"), began, data, flush=True)
                if began in (2, 7):
                    snapshot(pad, output, f"test{began}")
            elif event == "viewport":
                (output / "viewport.json").write_text(json.dumps(data))
                print({k: v for k, v in data.items() if k != "frames"}, flush=True)
                if data["hz"] != 60 or data["visible"] != "visible" or len(data["frames"]) != 300:
                    raise RuntimeError("No visible 60 fps detection; no benchmark started")
            elif event == "motion":
                (output / "motion.json").write_text(json.dumps(data, indent=2) + "\n")
                if (data["version"] != "1.3.1" or data["hz"] != 60 or began != 8
                        or set(data["sub"]) != SCENES or set(data["samples"]) != SCENES
                        or not all(math.isfinite(x) and x > 0 for x in [data["score"], *data["sub"].values()])):
                    raise RuntimeError("Not a complete 60 fps MotionMark 1.3.1 run")
                print(f"MotionMark 1.3.1: {data['score']:.2f} @ 60 fps", flush=True)
                return
    raise RuntimeError("MotionMark timed out")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="Local MotionMark folder, not the enclosing repository")
    args = parser.parse_args()
    control = os.environ.get("OPD_SSH_CONTROL")
    if not control or not Path(control).is_socket():
        sys.exit("Set OPD_SSH_CONTROL to the active tablet SSH ControlPath")
    payload = pack(args.source)
    output = ROOT / "out/turnipmetal/motionmark" / time.strftime("%Y%m%d-%H%M%S")
    output.mkdir(parents=True)
    print(output, flush=True)
    ssh = ["ssh", "-S", control, "-o", "ControlMaster=no", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", "tablet"]
    with PadUI(lease_owner="turnipmetal-motionmark", lease_wait=60) as pad:
        run(pad, ssh, payload, output)
