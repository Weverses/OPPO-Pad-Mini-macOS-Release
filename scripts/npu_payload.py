# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Opt into CDSP on the packer's private RAM payload, never on a stock ADT or an ESP."""
import struct
import subprocess
import tempfile
import tomllib
from pathlib import Path

from patch_bootimg_args import patch_toml_args

# AlorP no-map ranges: modem:cdsp (PAS 18) and modem:cdsp_dtb (PAS 37).
REGIONS = ((0x9D700000, 0x01900000), (0x9F000000, 0x80000))


def reserve(adt: bytes) -> bytes:
    # UniXNU devicetree.py: a 32-byte name, little-endian size and whole <QQ> pairs.
    key = b"darwinboot-memory-outside-kept".ljust(32, b"\0")
    if adt.count(key) != 1:
        raise ValueError("Expected a single /chosen/darwinboot-memory-outside-kept")
    at = adt.index(key) + len(key)
    start = at + 4
    size = int.from_bytes(adt[at:start], "little")
    end = start + size
    if at % 4 or not size or size % 16 or end > len(adt):
        raise ValueError("Malformed outside-kept table")
    # Upstream reserves CVP, CDSP and its DTB together. Accept only that
    # complete map; a partial or duplicate reservation is still an error.
    ranges = list(struct.iter_unpack("<QQ", adt[start:end]))
    combined = (0x9D000000, 0x02080000)
    for base, length in ranges:
        if (base, length) == combined and ranges.count(combined) == 1:
            continue
        if any(base < a + n and base + length > a for a, n in REGIONS):
            raise ValueError("CDSP reservation overlaps an existing range")
    # The driver checks exact pairs, so split the combined range without
    # changing its coverage. Legacy ADTs only have the CVP prefix.
    if combined in ranges:
        i = ranges.index(combined)
        ranges[i:i + 1] = [(combined[0], REGIONS[0][0] - combined[0]), *REGIONS]
    else:
        ranges.extend(REGIONS)
    table = b"".join(struct.pack("<QQ", *r) for r in ranges)
    return adt[:at] + struct.pack("<I", len(table)) + table + adt[end:]


def route(config: str, *, ane: bool = False) -> str:
    entries = [e for e in tomllib.loads(config).get("entry", []) if "args" in e]
    if len(entries) != 1 or entries[0].get("path") != "Payloads/kernel.macho":
        raise ValueError("Expected a single RAM kernel entry")
    options = ["opd-npu=1"]
    if ane:
        options.append("opd-ane=1")
    updated = patch_toml_args(config, options, ["opd-ane"])
    args = next(e["args"] for e in tomllib.loads(updated)["entry"] if "args" in e)
    if len(args.encode()) > 1019:
        raise ValueError("NPU boot arguments exceed 1019 bytes")
    return updated


def inject(payload: Path, *, ane: bool = False) -> None:
    with tempfile.TemporaryDirectory(prefix="opd-npu-") as tmp:
        for name in ("Payloads/kernel.macho.adt", "unixnu.toml"):
            dest = "::/EFI/UniXNU/" + name
            read = ["mcopy", "-i", payload, dest, "-"]
            raw = subprocess.check_output(read)
            data = reserve(raw) if name.endswith(".adt") else route(raw.decode(), ane=ane).encode()
            path = Path(tmp) / Path(name).name
            path.write_bytes(data)
            subprocess.run(["mcopy", "-o", "-i", payload, path, dest], check=True)
            if subprocess.check_output(read) != data:
                raise RuntimeError(f"NPU readback mismatch: {name}")
    print("CDSP: PAS 18/37 reserved, opd-npu=1" + (", opd-ane=1" if ane else ""))
