#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run either the private plugin or the system device on OPD2515. Never boot or install."""
import argparse
import csv
import os
from pathlib import Path
import re
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "out/turnipmetal"


def health(log):
    result = subprocess.run([sys.executable, ROOT / "scripts/usb_console.py", "--wait", "4",
        "--step", r"exec:gpu status::\[gpu\] rptr=::5",
        "--step", r"exec:sys snap::\[sys\] snap:.*smmu_err=\d+\b::5", "--strict-exit", "--log", log],
        capture_output=True, timeout=25)
    # The console replays older snapshots when opened; take the last reply to each command.
    lines = result.stdout.decode(errors="replace").splitlines()
    gpu = next((s for s in reversed(lines) if "[gpu] up=" in s), "")
    snap = next((s for s in reversed(lines) if "[sys] snap:" in s), "")
    print(gpu, snap, sep="\n", flush=True)
    if (result.returncode or "up=1 chip=0x44030a20" not in gpu or "lost=0 back=0 " not in gpu
            or not re.search(r"smmu_err=0\b", snap)):
        sys.exit(f"Check the USB console before another trial: {log}")
    return gpu + "\n" + snap + "\n"


def save_samples(output, path):
    samples = {}
    for line in output.splitlines():
        name, sep, numbers = line.partition(" samples_us: ")
        if sep:
            samples[name] = numbers.split()
    expected = ["affine-262144", "bgra-256x256", "bgra-1680x2520"]
    if ("PASS TurnipMetal OPD2515" not in output.splitlines() or list(samples) != expected
            or any(len(s) != 31 for s in samples.values())):
        sys.exit("Incomplete TurnipMetal run; see trial.log")
    with path.open("w") as out:
        csv_out = csv.writer(out, lineterminator="\n")
        csv_out.writerow(["round", *(name + "_us" for name in expected)])
        for i, row in enumerate(zip(*samples.values()), 1):
            csv_out.writerow([i, *row])


def trial(ssh, logs, system_device):
    check = ("set -e; sysctl -n kern.opd2515.build_info | grep 'model=OPD2515 '; "
             "ioreg -r -c AGXAccelerator -l | grep 'Qualcomm Adreno 829'; sw_vers")
    if system_device:
        check += ("; ioreg -r -c AGXAccelerator -l | grep '\"MetalPluginName\" = \"TurnipMetal\"'; "
                  "b=/System/Library/Extensions/TurnipMetal.bundle; "
                  "codesign --verify --strict \"$b\"; "
                  "codesign --verify --strict \"$b/Contents/Resources/libAdrenoCompiler.dylib\"")
    system = subprocess.check_output([*ssh, check], timeout=12, text=True)
    (logs / "system.txt").write_text(system)
    before = health(logs / "before.log")
    # Only this private temporary directory and its own files are used on the tablet.
    switches = []
    for name in ("TM_SYNC", "TM_MEMORYLESS", "TM_SCOPED"):
        if name in os.environ:
            if os.environ[name] not in ("0", "1"):
                sys.exit(f"{name} must be 0 or 1")
            switches.append(f"{name}={os.environ[name]} ")
    if os.environ.get("TU_DEBUG"):      # Turnip's own: sysmem and gmem force one way of rendering
        if os.environ["TU_DEBUG"] not in ("sysmem", "gmem"):
            sys.exit("TU_DEBUG must be sysmem or gmem")
        switches.append(f"TU_DEBUG={os.environ['TU_DEBUG']} ")
    cmd = """set -e
dir=$(mktemp -d /private/tmp/tm-a829.XXXXXXXX)
cd "$dir"
trap 'rm -f tm-baseline tm-system affine.metallib triangle.metallib pattern.metallib corners.metallib weights.metallib sampleRows.metallib; if test -d TurnipMetal.bundle; then rm -R TurnipMetal.bundle; fi; rmdir "$dir"' EXIT
tar -xf -
""" + "".join(switches) + ("./tm-system" if system_device else "./tm-baseline")
    try:
        with (logs / "kit.tar").open("rb") as archive:
            p = subprocess.run([*ssh, cmd], stdin=archive, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, timeout=50)
        (logs / "trial.log").write_bytes(p.stdout)
        output = p.stdout.decode(errors="replace")
        print(output, flush=True)
    finally:
        after = health(logs / "after.log")
        (logs / "health.txt").write_text(before + after)
    if p.returncode:
        sys.exit(p.returncode)
    save_samples(output, logs / "samples.csv")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--system", action="store_true", help="require the registered TurnipMetal device and system compiler")
    args = parser.parse_args()
    sys.path.insert(0, str(ROOT / "scripts"))
    from device_lease import DeviceLease
    control = os.environ.get("OPD_SSH_CONTROL")
    if not control or not Path(control).is_socket():
        sys.exit("Set OPD_SSH_CONTROL to the active OPD2515 SSH ControlPath.")
    ssh = ["ssh", "-S", control, "-o", "ControlMaster=no", "-o", "BatchMode=yes", "-o", "ConnectTimeout=5", "tablet"]
    files = ("tm-system",) if args.system else ("tm-baseline", "TurnipMetal.bundle")
    for file in files:
        subprocess.run(["codesign", "--verify", "--strict", OUT / file], check=True)
    if not args.system:
        subprocess.run(["codesign", "--verify", "--strict",
                        OUT / "TurnipMetal.bundle/Contents/Resources/libAdrenoCompiler.dylib"], check=True)
    logs = OUT / "runs" / time.strftime("%Y%m%d-%H%M%S")
    logs.mkdir(parents=True)
    print(logs, flush=True)
    subprocess.run(["tar", "--no-xattrs", "-cf", logs / "kit.tar", *files], cwd=OUT,
                   env={**os.environ, "COPYFILE_DISABLE": "1"}, check=True)
    with DeviceLease(mode="exclusive-ui", owner="turnipmetal-a829", wait_sec=30, ttl_sec=150, sticky_sec=0):
        trial(ssh, logs, args.system)
