# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The ops below target only an OPD2515 RAM payload, not a dual-slot ESP."""
from pathlib import Path
import sys
import tempfile
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from pack_bootimg import check_gpu_selectors, clone_or_copy
from prepare_esp_upgrade import parse_xnu_args
import turnipmetal as tm

ENTRY = '[[entry]]\npath = "Payloads/kernel.macho"\n'
BASE = 'gpu-addon=1 gpu-bundle-system=1'


class TurnipMetalTests(unittest.TestCase):
    def test_board_default_stays_opt_in(self):
        board = tomllib.loads((ROOT / "board/opd2515/board.toml").read_text())
        args = " ".join(board["payload"]["kernel_args"])
        self.assertNotIn("agx-tm", args)
        cfg = tm.route(ENTRY + f'args = "{args}"')
        self.assertEqual(tomllib.loads(cfg)["entry"][0]["args"], args + " agx-tm=1")
        self.assertEqual(tm.route(cfg), cfg)

    def test_all_clients_get_one_plugin(self):
        cfg = ENTRY + f'args = "{BASE} agx-nmone=1 agx-nmfb=1 agx-tm=0"'
        self.assertEqual(tm.route(cfg), ENTRY + f'args = "{BASE} agx-tm=1"')

    def test_packer_rejects_mixed_selectors_within_one_entry(self):
        check_gpu_selectors(ENTRY + 'args = "agx-tm=1"\n' + ENTRY + 'args = "agx-nmv2=/"')
        with self.assertRaisesRegex(ValueError, "Mixed GPU selectors"):
            check_gpu_selectors(ENTRY + 'args = "agx-nmv2=/ agx-tm=1"')

    def test_turnipmetal_requires_status(self):
        check_gpu_selectors(ENTRY + 'args = "agx-getstatus=0"')
        check_gpu_selectors(tm.route(ENTRY + f'args = "{BASE} agx-getstatus=1"'))
        for status in ("0", "0x0", "1 agx-getstatus=0", "0 agx-getstatus=1"):
            for check, selector in ((tm.route, ""), (check_gpu_selectors, " agx-tm=1")):
                with self.subTest(status=status, check=check), self.assertRaisesRegex(ValueError, "agx-getstatus"):
                    check(ENTRY + f'args = "{BASE} agx-getstatus={status}{selector}"')

    def test_refuse_native_selector(self):
        for extra in ("agx-nmv2=/", "agx-tm=1 agx-nmv2=Finder"):
            with self.subTest(extra=extra), self.assertRaisesRegex(ValueError, "agx-nmv2"):
                tm.route(ENTRY + f'args = "{BASE} {extra}"')

    def test_refuse_esp_reset_or_invisible_plugin(self):
        with self.assertRaises(ValueError):
            tm.route((ROOT / "board/opd2515/configs/unixnu.toml.template").read_text())
        for args in ["gpu-addon=1", "gpu-bundle-system=1", BASE + " data-reset=1",
                     BASE + " gpu-bundle-system=0"]:
            with self.subTest(args=args), self.assertRaises(ValueError):
                tm.route(ENTRY + f'args = "{args}"')

    def test_esp_upgrade_refuses_turnipmetal_ram_route(self):
        with self.assertRaisesRegex(ValueError, "RAM"):
            parse_xnu_args('[[entry]]\ntype = "xnu"\nargs = "agx-tm=1"')

    def test_payload_copy_cannot_alias_input(self):
        with tempfile.TemporaryDirectory() as td:
            payload = Path(td) / "payload"
            payload.write_bytes(b"original")
            with self.assertRaisesRegex(ValueError, "payload"):
                clone_or_copy(payload, payload)
            self.assertEqual(payload.read_bytes(), b"original")

    def test_darwinboot_limit_in_bytes(self):
        room = 1019 - len(BASE + '  agx-tm=1')
        check_gpu_selectors(ENTRY + 'args = "' + 'x' * 1019 + '"')
        with self.assertRaisesRegex(ValueError, "1019"):
            check_gpu_selectors(ENTRY + 'args = "' + 'x' * 1018 + 'é"')
        tm.route(ENTRY + f'args = "{BASE} ' + 'x' * room + '"')
        with self.assertRaises(ValueError):
            tm.route(ENTRY + f'args = "{BASE} ' + 'x' * (room - 1) + 'é"')
