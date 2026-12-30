# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The base ADT is untouched. Both current and legacy ADTs protect both PAS ranges for CDSP."""
import struct
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from npu_payload import reserve, route
from pack_bootimg import clone_or_copy


class CdspMemoryTest(unittest.TestCase):
    def test_outside_kept(self):
        payload = tomllib.loads((ROOT / "board/opd2515/board.toml").read_text())["payload"]
        self.assertNotIn("opd-npu=1", payload["kernel_args"])
        self.assertNotIn("opd-ane=1", payload["kernel_args"])
        self.assertGreater(payload["adt"]["owned_memory_outside_ranges"], 0)
        kept = [tuple(int(v, 0) for v in item.split(":"))
                for item in payload["adt"]["owned_memory_outside_reserved"]]
        extra = [(0x9D700000, 0x01900000), (0x9F000000, 0x80000)]
        combined = (0x9D000000, 0x02080000)
        self.assertEqual(kept.count(combined), 1)
        legacy = [r for r in kept if r != combined] + [(0x9D000000, 0x700000)]
        for base, size in extra:
            self.assertFalse(any(a < base + size and a + b > base for a, b in legacy))

        def prop(ranges):
            return struct.pack("<32sI", b"darwinboot-memory-outside-kept", len(ranges) * 16) + b"".join(
                struct.pack("<QQ", *r) for r in ranges)

        current = prop(kept) + b"tail"
        split = kept.copy()
        i = split.index(combined)
        split[i:i + 1] = [(0x9D000000, 0x700000), *extra]
        self.assertEqual(reserve(current), prop(split) + b"tail")
        with self.assertRaises(ValueError):
            reserve(prop(kept + extra))
        original = prop(legacy)
        opted = reserve(original + b"tail")
        self.assertEqual(opted, prop(legacy + extra) + b"tail")
        for unsafe in [original[:-1], original * 2, opted, prop([(0x9D6FF000, 0x2000)])]:
            with self.assertRaises(ValueError):
                reserve(unsafe)

    def test_private_payload_cannot_replace_source(self):
        with tempfile.TemporaryDirectory() as tmp:
            original = Path(tmp) / "original"
            original.write_bytes(b"original payload")
            with self.assertRaises(ValueError):
                clone_or_copy(original, original)
            self.assertEqual(original.read_bytes(), b"original payload")

    def test_output_aliases(self):
        import pack_bootimg
        from unittest import mock
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "base"
            src.write_bytes(b"original")
            alias = Path(tmp) / "alias"
            alias.hardlink_to(src)
            patched = Path(tmp) / "patched"
            # Once the private copy exists, the filesystem may expose two
            # spellings of it (e.g. case-insensitive APFS). No write may start.
            with self.assertRaisesRegex(ValueError, "ramdisk"):
                pack_bootimg.pack_and_verify(Path(tmp) / "stub", src, alias, 0, 0, 0, 0, "")
            for output in (src, alias, patched):
                argv = ["pack", "--payload", str(src), "--output", str(output),
                        "--patched-payload", str(patched), "--npu",
                        "--unixnu-efi", "stub", "--darwinboot-efi", "stub"]
                with self.subTest(output=output), mock.patch.object(sys, "argv", argv), self.assertRaises(SystemExit):
                    pack_bootimg.main()
                self.assertEqual(src.read_bytes(), b"original")
                self.assertFalse(patched.exists())

    def test_boot_args(self):
        config = '[[entry]]\npath="Payloads/kernel.macho"\nargs = "opd-dog=1 agx-nmv2=/"\n'
        args = tomllib.loads(route(config))["entry"][0]["args"].split()
        self.assertCountEqual(args, ["opd-dog=1", "agx-nmv2=/", "opd-npu=1"])
        with_ane = tomllib.loads(route(config, ane=True))["entry"][0]["args"].split()
        self.assertCountEqual(with_ane, args + ["opd-ane=1"])
        # A control image must not inherit the experimental provider.
        reused = route(config, ane=True)
        self.assertEqual(tomllib.loads(route(reused))["entry"][0]["args"].split(), args)
        # NPU alone fits; ANE would cross the 1020-byte safe limit.
        long_config = config.replace("opd-dog=1 agx-nmv2=/", "a" * 1005)
        route(long_config)
        with self.assertRaises(ValueError):
            route(long_config, ane=True)
        for bad in [config * 2, config.replace("opd-dog=1", "a" * 1016)]:
            with self.assertRaises(ValueError):
                route(bad)


if __name__ == "__main__":
    unittest.main()
