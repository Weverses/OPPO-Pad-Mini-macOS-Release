# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host checks for the optional NativeMetal driver: the route of a boot, and the two runtime files it is added to."""
import re
import struct
import subprocess
import sys
import tempfile
import tomllib
import unittest
import zlib
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import nativemetal as nm
import prepare_runtime_inputs as pri

ENTRY = '[[entry]]\npath = "Payloads/kernel.macho"\n'
TEMPLATE = (ROOT / "board/opd2515/configs/unixnu.toml.template").read_text(encoding="utf-8")
HASH = "76364b6fe14f180c20e172b4115fa3135996bbbc"


def addon(files):
    """An NGPUADD2 file as UniXNU's scripts/make-gpu-addon.py describes it, written here independently of nativemetal.py."""
    pad = lambda b: b + b"\0" * (-len(b) % 8)
    body = b""
    for name, mode, data in files:
        raw, packed = name.encode() + b"\0", zlib.compress(data, 1)
        body += struct.pack("<IIQQ", len(raw), mode, len(data), len(packed)) + pad(raw) + pad(packed)
    return b"NGPUADD2" + struct.pack("<IIQ", len(files), 0, 24 + len(body)) + body


def trust(modules):
    """A trust bundle: number of modules, their offsets, version-2 modules with entries of 24 bytes."""
    raw = [struct.pack("<I16sI", 2, bytes([i + 1]) * 16, len(hs)) + b"".join(bytes.fromhex(h) + b"\2\0\0\0" for h in sorted(hs))
           for i, hs in enumerate(modules)]
    head = 4 + 4 * len(raw)
    offsets = [head + sum(map(len, raw[:i])) for i in range(len(raw))]
    return struct.pack(f"<{len(raw) + 1}I", len(raw), *offsets) + b"".join(raw)


BASE = [("GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal", 0o755, b"turnip" * 99),
        ("GPUBundles/NativeAdrenoMetal.primelist", 0o644, b"WindowServer\n"), ("sbin/BlueTool", 0o755, b"bt")]


class NativeMetalTests(unittest.TestCase):
    def test_route_replaces_stale_selectors(self):
        # Opd2515AgxAccelerator.cpp: agx_nm_route + agx_nmv2; "/" matches all processes.
        cfg = ENTRY + 'args = "gpuprobe=1 agx-nmone=1 agx-nmv2=Finder autologin=1"\n'
        self.assertEqual(nm.route(cfg), ENTRY + 'args = "gpuprobe=1 autologin=1 agx-nmone=0 agx-nmv2=/"\n')

    def test_board_arguments_fit_and_keep_their_order(self):
        board = tomllib.loads((ROOT / "board/opd2515/board.toml").read_text(encoding="utf-8"))
        args = " ".join(board["payload"]["kernel_args"])
        self.assertNotIn("agx-nm", args)  # the default driver stays the default
        cfg = nm.route(ENTRY + f'args = "{args}"\n')
        self.assertEqual(tomllib.loads(cfg)["entry"][0]["args"], args + " agx-nmone=0 agx-nmv2=/")

    def test_packer_offers_desktop_defaults_only_for_its_pinned_bundle(self):
        # Inspect the actual config published to the RAM payload, not the selector constants.
        files = {nm.CONFIG: (ENTRY + 'args = "gpuprobe=1"\n').encode(), nm.GPU: b"", nm.TRUST: b""}

        def copy(cmd, **kwargs):
            src, dst = cmd[-2:]
            if str(src).startswith("::"):
                Path(dst).write_bytes(files[str(src).removeprefix("::/EFI/UniXNU/")])
            else:
                files[dst.removeprefix("::/EFI/UniXNU/")] = Path(src).read_bytes()

        with mock.patch.object(nm.subprocess, "run", side_effect=copy), \
                mock.patch.object(nm.subprocess, "check_output", side_effect=lambda cmd: files[cmd[-2].removeprefix("::/EFI/UniXNU/")]), \
                mock.patch.object(nm, "build_bundle"), mock.patch.object(nm, "_codesign_cdhash", return_value=HASH), \
                mock.patch.object(nm, "put_beside"):
            nm.inject(Path("payload"), checkout=Path("local"))
            self.assertNotIn(b"agx-surfsync", files[nm.CONFIG])
            self.assertNotIn(b"agx-motion", files[nm.CONFIG])
            nm.inject(Path("payload"))
            self.assertIn(b"agx-surfsync=1", files[nm.CONFIG])
            self.assertIn(b"agx-motion=1", files[nm.CONFIG])

    def test_pinned_ram_desktop_defaults_preserve_individual_overrides(self):
        for key, other in (("agx-motion", "agx-surfsync"), ("agx-surfsync", "agx-motion")):
            for value in (0, 1):
                cfg = ENTRY + f'args = "gpuprobe=1 {key}={value}"\n'
                routed = nm.route(cfg, pinned_driver=True)
                words = tomllib.loads(routed)["entry"][0]["args"].split()
                self.assertEqual([w for w in words if w.startswith(key + "=")], [f"{key}={value}"])
                self.assertEqual(words.count(other + "=1"), 1)
                self.assertEqual(nm.route(routed, pinned_driver=True), routed)
                self.assertNotIn(other, nm.route(cfg, pinned_driver=False))

    def test_pinned_ram_budget_includes_desktop_defaults(self):
        room = 1019 - len(" agx-nmone=0 agx-nmv2=/ agx-surfsync=1 agx-motion=1")
        cfg = ENTRY + 'args = "' + "x" * room + '"'
        args = tomllib.loads(nm.route(cfg, pinned_driver=True))["entry"][0]["args"]
        self.assertEqual(len(args.encode()), 1019)
        with self.assertRaisesRegex(ValueError, "too long"):
            nm.route(cfg.replace("xx", "xé", 1), pinned_driver=True)

    def test_ram_only(self):
        with self.assertRaises(ValueError):
            nm.route(TEMPLATE)
        with self.assertRaises(ValueError):
            nm.route('[boot]\n')

    def test_l18_byte_limit_includes_selectors(self):
        suffix = " agx-nmone=0 agx-nmv2=/"
        room = 1019 - len(suffix)
        self.assertIn(suffix, nm.route(ENTRY + 'args = "' + 'x' * room + '"'))
        with self.assertRaises(ValueError):
            nm.route(ENTRY + 'args = "' + 'x' * (room - 1) + 'é"')
        with self.assertRaises(ValueError):
            nm.select(TEMPLATE.replace("@KERNEL_ARGS@", "x" * (room + 1)), True)

    def test_reject_non_pack_modes(self):
        for mode in ("--build-only", "--audit-only"):
            result = subprocess.run(["bash", "scripts/build_and_audit.sh", mode,
                                     "--gpu-backend", "nativemetal"], cwd=ROOT,
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 2)
            self.assertIn("requires packing", result.stderr)

    def test_local_bundle_requires_explicit_native_test_image(self):
        for args in (["--gpu-backend", "nativemetal"], ["--output", "trial.img"]):
            run = subprocess.run(["bash", "scripts/build_and_audit.sh", "--audit-only", "--nativemetal-bundle",
                                  "NMAdrenoMetal.bundle", *args], cwd=ROOT, capture_output=True, text=True)
            self.assertEqual(run.returncode, 2)
            self.assertIn("requires --gpu-backend nativemetal and an explicit --output", run.stderr)

    def test_local_bundle_receipt(self):
        with tempfile.TemporaryDirectory() as td, mock.patch.object(nm, "_codesign_cdhash", return_value=HASH), \
                mock.patch.object(nm.subprocess, "run") as verify:
            bundle = Path(td) / "NMAdrenoMetal.bundle"
            bundle.mkdir()
            receipt = Path(td) / "plugin-build.txt"
            revision = "ab" * 20
            receipt.write_text(f"source={revision}\ncdhash={HASH}\n")
            self.assertEqual(nm.verify_build(bundle, receipt), (revision, HASH))
            verify.assert_called_once_with(["codesign", "--verify", "--strict", str(bundle)], check=True)
            receipt.write_text(f"source=HEAD\ncdhash={HASH}\n")
            with self.assertRaisesRegex(RuntimeError, "source"):
                nm.verify_build(bundle, receipt)
            receipt.write_text(f"source={revision}\ncdhash={'0' * 40}\n")
            with self.assertRaisesRegex(RuntimeError, "CDHash"):
                nm.verify_build(bundle, receipt)

    def test_select_switches_one_entry_and_returns(self):
        for eol in ("\n", "\r\n"):
            cfg = TEMPLATE.replace("@KERNEL_ARGS@", "gpuprobe=1 autologin=1").replace("\n", eol)
            on = nm.select(cfg, True)
            args = {e["id"]: e.get("args") for e in tomllib.loads(on)["entry"]}
            self.assertEqual(args["macos-next"], "gpuprobe=1 autologin=1 agx-nmone=0 agx-nmv2=/")
            self.assertEqual(args["macos-stable"], "gpuprobe=1 autologin=1")
            self.assertEqual(nm.select(on, True), on)
            self.assertEqual(nm.select(on, False), cfg)
        with self.assertRaises(ValueError):
            nm.select(TEMPLATE, True, "macos-stable")
        with self.assertRaises(ValueError):
            nm.select(TEMPLATE, True, "tools")

    def test_added_beside_the_default_driver_and_removed_again(self):
        with tempfile.TemporaryDirectory() as td:
            gpu, tc, bundle = Path(td) / "gpu", Path(td) / "trust", Path(td) / "NMAdrenoMetal.bundle"
            old_gpu, old_trust = addon(BASE), trust([["11" * 20, "22" * 20], ["33" * 20]])
            gpu.write_bytes(old_gpu)
            tc.write_bytes(old_trust)
            for version, cdhash in ((b"one", HASH), (b"two" * 50, "ab" * 20)):  # the second one takes the place of the first
                (bundle / "Contents/MacOS").mkdir(parents=True, exist_ok=True)
                (bundle / "Contents/Info.plist").write_bytes(b"<plist/>")
                (bundle / "Contents/MacOS/NMAdrenoMetal").write_bytes(version)
                nm.put_beside(gpu, tc, bundle, cdhash)
                meta, tmeta = pri.validate_gpu_addon(gpu), pri.validate_trust_bundle(tc)
                self.assertTrue(meta["has_native_adreno_metal"])
                self.assertEqual(meta["entries"], [f[0] for f in BASE] + ["GPUBundles/NMAdrenoMetal.bundle/Contents/Info.plist",
                                                                          "GPUBundles/NMAdrenoMetal.bundle/Contents/MacOS/NMAdrenoMetal"])
                self.assertEqual(gpu.read_bytes()[24:len(old_gpu)], old_gpu[24:])  # every other member as it was
                self.assertIn(version, zlib.decompress(gpu.read_bytes()[gpu.read_bytes().rindex(b"\x78\xda"):]))
                self.assertEqual(tmeta["entries_per_module"], [2, 1, 1])
                self.assertEqual(nm.trusted_hash(tc.read_bytes()), cdhash)
                self.assertEqual(tc.read_bytes()[-24:], bytes.fromhex(cdhash) + b"\2\0\0\0")
            self.assertEqual(nm.addon_without(gpu.read_bytes()), old_gpu)
            self.assertEqual(nm.trust_without(tc.read_bytes()), old_trust)
            self.assertEqual(sorted(p.name for p in Path(td).iterdir()), ["NMAdrenoMetal.bundle", "gpu", "trust"])

    def test_no_way_back_no_driver(self):
        with tempfile.TemporaryDirectory() as td:
            gpu, tc = Path(td) / "gpu", Path(td) / "trust"
            tc.write_bytes(trust([["11" * 20]]))
            for missing in (0, 1):
                gpu.write_bytes(addon(BASE[:missing] + BASE[missing + 1:]))
                before = gpu.read_bytes()
                with self.assertRaisesRegex(ValueError, "way back"):
                    nm.put_beside(gpu, tc, Path(td), HASH)
                self.assertEqual(gpu.read_bytes(), before)
                self.assertIsNone(nm.trusted_hash(tc.read_bytes()))

    def test_unpublished_source_stops_before_any_download(self):
        with mock.patch.object(nm, "REVISION", "NOT-PUBLISHED-YET"), mock.patch.object(nm.subprocess, "run") as run, \
                self.assertRaisesRegex(SystemExit, "not public yet"):
            nm.build_bundle()
        run.assert_not_called()
        self.assertRegex(nm.REVISION, r"^([0-9a-f]{40}|NOT-PUBLISHED-YET)$")  # never a branch or a short id

    def test_local_checkout_cannot_reuse_pinned_cache(self):
        with tempfile.TemporaryDirectory() as td, mock.patch.object(nm, "WORK", Path(td)), \
                mock.patch.object(nm.subprocess, "check_output", return_value=nm.REVISION), \
                mock.patch.object(nm, "verified_bundle") as verify:
            pinned = nm.WORK / f"build-{nm.REVISION[:12]}"
            local = nm.WORK / f"local-{nm.REVISION[:12]}"
            pinned.mkdir()
            local.mkdir()
            nm.build_bundle(Path(td))
            verify.assert_called_once_with(local, nm.REVISION)

    def test_a829_build_and_cache(self):
        self.assertEqual(nm.SOURCE, "https://github.com/Weverses/NativeMetal-A829.git")
        with tempfile.TemporaryDirectory() as td, mock.patch.object(nm, "WORK", Path(td)), \
                mock.patch.object(nm, "_codesign_cdhash", return_value=HASH), \
                mock.patch.object(nm.subprocess, "run") as run:
            builds = []

            def command(cmd, **kwargs):
                if Path(cmd[0]).name == "build-bundle-a829":
                    self.assertNotEqual(Path(cmd[0]), nm.WORK / "src/tools/build-bundle-a829")
                    out = Path(cmd[1])
                    self.assertFalse(out.exists())  # the A829 builder creates its own output directory
                    (out / "NMAdrenoMetal.bundle").mkdir(parents=True)
                    (out / "build.txt").write_text(f"source={nm.REVISION}\ncdhash={HASH}\n")
                    builds.append(out)
                return subprocess.CompletedProcess(cmd, 0)

            run.side_effect = command
            bundle = nm.build_bundle()
            self.assertTrue(bundle.is_dir())
            self.assertEqual(len(builds), 1)
            run.reset_mock()
            self.assertEqual(nm.build_bundle(), bundle)
            run.assert_called_once_with(["codesign", "--verify", "--strict", str(bundle)], check=True)
            receipt = bundle.parent / "build.txt"
            receipt.write_text(f"source={'0' * 40}\ncdhash={HASH}\n")
            with self.assertRaisesRegex(RuntimeError, "source"):
                nm.build_bundle()
            receipt.write_text(f"source={nm.REVISION}\ncdhash={'0' * 40}\n")
            with self.assertRaisesRegex(RuntimeError, "CDHash"):
                nm.build_bundle()
            self.assertEqual(len(builds), 1)

    def test_documents_name_the_pinned_source(self):
        source = nm.SOURCE.removesuffix(".git")
        for name in ("docs/BUILD_FROM_SOURCE.md", "NOTICE"):
            text = (ROOT / name).read_text(encoding="utf-8")
            self.assertTrue(source in text, f"{name} does not name {source}")
            for commit in re.findall(re.escape(source) + r"/(?:tree|blob|commit)/([0-9A-Za-z-]+)", text):
                self.assertEqual(commit, nm.REVISION, name)


if __name__ == "__main__":
    unittest.main()
