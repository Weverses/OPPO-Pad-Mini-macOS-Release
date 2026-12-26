# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Add the local TurnipMetal driver and compiler to a private OPD2515 RAM payload."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import tomllib

from patch_bootimg_args import patch_toml_args
from prepare_runtime_inputs import DEFAULT_UNIXNU, _codesign_cdhash, validate_gpu_addon, validate_trust_bundle

BUNDLE = Path(__file__).resolve().parents[1] / "out/turnipmetal/TurnipMetal.bundle"
EFI = "::/EFI/UniXNU/"
KERNEL = "Payloads/kernel.macho"
GPU = KERNEL + ".gpuaddon"
TRUST = KERNEL + ".trustcache"
CONFIG = "unixnu.toml"


def route(config: str) -> str:
    kernels = [e for e in tomllib.loads(config).get("entry", []) if "args" in e]
    if len(kernels) != 1 or kernels[0].get("path") != KERNEL:
        raise ValueError("Expected one RAM kernel entry pointing to Payloads/kernel.macho")
    tokens = kernels[0]["args"].split()
    if any(t.partition("=")[0] == "agx-nmv2" for t in tokens):
        raise ValueError("TurnipMetal cannot be combined with agx-nmv2")
    for key in ("gpu-addon", "gpu-bundle-system"):
        if [t for t in tokens if t.partition("=")[0] == key] != [key + "=1"]:
            raise ValueError(f"TurnipMetal requires {key}=1")
    if any(t.partition("=")[0] == "data-reset" for t in tokens):
        raise ValueError("Refusing a Data reset in a GPU trial")
    updated = patch_toml_args(config, ["agx-tm=1"], ["agx-nmone", "agx-nmfb"])
    args = next(e["args"] for e in tomllib.loads(updated)["entry"] if "args" in e)
    if len(args.encode()) >= 1020:
        raise ValueError("TurnipMetal boot args exceed 1019 bytes")
    return updated


def inject(payload: Path) -> None:
    scripts = DEFAULT_UNIXNU / "scripts"
    with tempfile.TemporaryDirectory(prefix="opd-turnipmetal-") as tmp:
        work = Path(tmp).resolve()
        for name in (CONFIG, GPU, TRUST, KERNEL):
            subprocess.run(["mcopy", "-i", payload, EFI + name, work / Path(name).name], check=True)
        config = work / CONFIG
        config.write_text(route(config.read_text()))
        if b"agx-tm\0" not in (work / Path(KERNEL).name).read_bytes():
            raise ValueError("Rebuild the OPD2515 kernel with TurnipMetal support before packing")

        gpu = work / Path(GPU).name
        trust = work / Path(TRUST).name
        base = validate_gpu_addon(gpu)
        # kern_exec.c checks the stock plugin before mounting the directory.
        if not base["has_native_adreno_metal"] or "GPUBundles/NativeAdrenoMetal.primelist" not in base["entries"]:
            raise ValueError("Missing base GPU plugin or primelist")
        if any(e.startswith(("GPUBundles/TurnipMetal.bundle/", "GPUBundles/NMAdrenoMetal.bundle/"))
               for e in base["entries"]):
            raise ValueError("Expected a clean base payload, not an already patched addon")
        before = validate_trust_bundle(trust)

        stage = work / "stage"
        bundle = stage / BUNDLE.name
        shutil.copytree(BUNDLE, bundle)
        driver = bundle / "Contents/MacOS/TurnipMetal"
        compiler = bundle / "Contents/Resources/libAdrenoCompiler.dylib"
        if (compiler.parent / "compiler.identity").stat().st_size != 32:
            raise ValueError("Invalid TurnipMetal compiler identity")
        for binary in (driver, compiler):
            subprocess.run(["lipo", "-verify_arch", "arm64e", binary], check=True)
        for code in (bundle, compiler):
            subprocess.run(["codesign", "--verify", "--strict", code], check=True)
        hashes = [_codesign_cdhash(code) for code in (bundle, compiler)]
        subprocess.run([sys.executable, scripts / "addon-add-dir.py", gpu, work / "gpu",
                        "GPUBundles", stage], check=True)
        subprocess.run([sys.executable, scripts / "trust-append-module.py", trust, work / "trust",
                        *hashes], check=True)
        addon = validate_gpu_addon(work / "gpu")
        extra = {"GPUBundles/" + str(p.relative_to(stage)) for p in bundle.rglob("*") if p.is_file()}
        if set(addon["entries"]) != set(base["entries"]) | extra:
            raise ValueError("Unexpected TurnipMetal addon contents")
        after = validate_trust_bundle(work / "trust")
        if after["entries_per_module"] != before["entries_per_module"] + [2]:
            raise ValueError("Expected one extra trust module for driver and compiler")

        for name, src in ((GPU, work / "gpu"), (TRUST, work / "trust"), (CONFIG, config)):
            subprocess.run(["mcopy", "-o", "-i", payload, src, EFI + name], check=True)
            if subprocess.check_output(["mcopy", "-i", payload, EFI + name, "-"]) != src.read_bytes():
                raise RuntimeError(f"TurnipMetal readback mismatch: {name}")
        print(f"TurnipMetal A829: driver={hashes[0]} compiler={hashes[1]} (all clients)")
