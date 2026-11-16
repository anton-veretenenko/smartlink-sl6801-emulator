#!/usr/bin/env python3
"""Inspect and validate a Smartlink SL6801 SPI NOR dump.

The tool is intentionally dependency-free. It parses the HLKJ boot header,
the partition table and the FIRM header, verifies CRC-16/CCITT-FALSE and
prints a machine-readable description that can later be consumed by the
emulator loader.

Usage:
    python3 emulator/tools/inspect_dump.py smartlink_flash/dump.bin
    python3 emulator/tools/inspect_dump.py smartlink_flash/dump.bin --json
    python3 emulator/tools/inspect_dump.py smartlink_flash/dump.bin --extract /tmp/sl6801
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
from pathlib import Path
from typing import Any

FLASH_SIZE = 0x200000
PTABLE_OFFSET = 0xD000
PTABLE_HEADER_SIZE = 0x10
PTABLE_ENTRY_SIZE = 0x10
PTABLE_MAX_ENTRIES = 8
BOOT_HEADER_SIZE = 0x60
BOOT_HEADER_CRC_OFFSET = 0x5C
FIRM_HEADER_SIZE = 0x30


def crc16_ccitt_false(data: bytes) -> int:
    """CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF, no reflection."""
    crc = 0xFFFF
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def u32(data: bytes, offset: int) -> int:
    return struct.unpack_from("<I", data, offset)[0]


def u16(data: bytes, offset: int) -> int:
    return struct.unpack_from("<H", data, offset)[0]


def name4(raw: bytes) -> str:
    return raw.split(b"\x00", 1)[0].decode("ascii", errors="replace")


class Dump:
    def __init__(self, path: Path) -> None:
        self.path = path
        self.data = path.read_bytes()
        self.errors: list[str] = []
        self.warnings: list[str] = []

    # ------------------------------------------------------------------
    # Boot header
    # ------------------------------------------------------------------
    def parse_boot_header(self) -> dict[str, Any]:
        d = self.data
        if len(d) < BOOT_HEADER_SIZE:
            self.errors.append("dump is shorter than the boot header")
            return {}

        magic = d[:4].decode("ascii", errors="replace")
        header_crc_stored = u16(d, BOOT_HEADER_CRC_OFFSET)
        header_crc_calc = crc16_ccitt_false(d[:BOOT_HEADER_CRC_OFFSET])

        boot = {
            "magic": magic,
            "base": u32(d, 0x04),
            "entry": u32(d, 0x08),
            "offset": u32(d, 0x0C),
            "length": u32(d, 0x10),
            "payload_crc_stored": u32(d, 0x14),
            "field_0x18": u32(d, 0x18),
            "field_0x1C": u32(d, 0x1C),
            "field_0x20": u32(d, 0x20),
            "field_0x2C": u32(d, 0x2C),
            "header_crc_stored": header_crc_stored,
            "header_crc_calc": header_crc_calc,
            "header_crc_ok": header_crc_stored == header_crc_calc,
        }

        if magic != "HLKJ":
            self.errors.append(f"bad boot magic: {magic!r} (expected 'HLKJ')")
        if not boot["header_crc_ok"]:
            self.errors.append(
                "boot header CRC mismatch: "
                f"stored 0x{header_crc_stored:04X}, "
                f"calc 0x{header_crc_calc:04X}"
            )

        start = boot["offset"]
        end = start + boot["length"]
        if end > len(d):
            self.errors.append(
                f"bootloader payload out of range: 0x{start:X}..0x{end:X}"
            )
            boot["payload_crc_ok"] = False
        else:
            payload_crc = crc16_ccitt_false(d[start:end])
            boot["payload_crc_calc"] = payload_crc
            boot["payload_crc_ok"] = payload_crc == boot["payload_crc_stored"]
            if not boot["payload_crc_ok"]:
                self.errors.append(
                    "bootloader CRC mismatch: "
                    f"stored 0x{boot['payload_crc_stored']:04X}, "
                    f"calc 0x{payload_crc:04X}"
                )

        if boot["entry"] & 1 == 0:
            self.warnings.append("boot entry does not have the Thumb bit set")
        if boot["base"] & 3:
            self.warnings.append("boot base is not 4-byte aligned")

        return boot

    # ------------------------------------------------------------------
    # Partition table
    # ------------------------------------------------------------------
    def parse_partitions(self) -> list[dict[str, Any]]:
        d = self.data
        if len(d) < PTABLE_OFFSET + 8:
            self.errors.append("dump is too short for the partition table")
            return []

        count = u32(d, PTABLE_OFFSET)
        version = u32(d, PTABLE_OFFSET + 4)
        if count > PTABLE_MAX_ENTRIES:
            self.errors.append(f"unreasonable partition count: {count}")
            count = PTABLE_MAX_ENTRIES

        parts: list[dict[str, Any]] = []
        for i in range(count):
            off = PTABLE_OFFSET + PTABLE_HEADER_SIZE + i * PTABLE_ENTRY_SIZE
            if off + PTABLE_ENTRY_SIZE > len(d):
                self.errors.append(f"partition entry {i} is out of range")
                break
            raw_name = d[off : off + 4]
            part = {
                "index": i,
                "name": name4(raw_name),
                "offset": u32(d, off + 4),
                "size": u32(d, off + 8),
                "crc_stored": u32(d, off + 12),
            }
            start = part["offset"]
            end = start + part["size"]
            if end > len(d):
                self.errors.append(
                    f"partition {part['name']} out of range: 0x{start:X}..0x{end:X}"
                )
                part["crc_ok"] = False
            elif part["size"] == 0:
                part["crc_ok"] = True
                part["crc_calc"] = 0
                part["crc_present"] = False
            else:
                part["crc_calc"] = crc16_ccitt_false(d[start:end])
                part["crc_present"] = part["crc_stored"] != 0
                part["crc_ok"] = (
                    not part["crc_present"]
                    or part["crc_calc"] == part["crc_stored"]
                )
                if not part["crc_ok"]:
                    self.errors.append(
                        f"partition {part['name']} CRC mismatch: "
                        f"stored 0x{part['crc_stored']:04X}, "
                        f"calc 0x{part['crc_calc']:04X}"
                    )
            part["xip_base"] = 0xC00000 + start
            parts.append(part)

        return parts

    # ------------------------------------------------------------------
    # FIRM header
    # ------------------------------------------------------------------
    def parse_firm(self, partitions: list[dict[str, Any]]) -> dict[str, Any] | None:
        firm = next((p for p in partitions if p["name"] == "FIRM"), None)
        if firm is None:
            self.warnings.append("no FIRM partition found")
            return None

        off = firm["offset"]
        if off + FIRM_HEADER_SIZE > len(self.data):
            self.errors.append("FIRM header is out of range")
            return None

        d = self.data
        header = {
            "offset": off,
            "xip_base": 0xC00000 + off,
            "header_size": u32(d, off + 0x00),
            "crc32": u32(d, off + 0x04),
            "load_to_ram": u32(d, off + 0x10),
            "run_from_ram": u32(d, off + 0x14),
            "load_length": u32(d, off + 0x18),
            "load_crc_stored": u32(d, off + 0x1C),
        }

        load_start = off + header["header_size"]
        load_end = load_start + header["load_length"]
        if load_end > len(d):
            self.errors.append("FIRM load block is out of range")
            header["load_crc_ok"] = False
        else:
            load_crc = crc16_ccitt_false(d[load_start:load_end])
            header["load_crc_calc"] = load_crc
            header["load_crc_ok"] = load_crc == header["load_crc_stored"]
            if not header["load_crc_ok"]:
                self.errors.append(
                    "FIRM load CRC mismatch: "
                    f"stored 0x{header['load_crc_stored']:04X}, "
                    f"calc 0x{load_crc:04X}"
                )

        if header["run_from_ram"] & 1 == 0:
            self.warnings.append("FIRM runFromRam does not have the Thumb bit set")
        if header["load_to_ram"] & 3:
            self.warnings.append("FIRM loadToRam is not 4-byte aligned")

        return header

    # ------------------------------------------------------------------
    # Output
    # ------------------------------------------------------------------
    def as_dict(self) -> dict[str, Any]:
        boot = self.parse_boot_header()
        partitions = self.parse_partitions()
        firm = self.parse_firm(partitions)
        return {
            "file": str(self.path),
            "size": len(self.data),
            "size_ok": len(self.data) == FLASH_SIZE,
            "boot": boot,
            "partitions": partitions,
            "firm": firm,
            "errors": self.errors,
            "warnings": self.warnings,
        }

    def extract(self, out_dir: Path, report: dict[str, Any] | None = None) -> list[Path]:
        out_dir.mkdir(parents=True, exist_ok=True)
        written: list[Path] = []
        report = report or self.as_dict()

        boot = report.get("boot") or {}
        if boot and boot.get("length"):
            start = boot["offset"]
            end = start + boot["length"]
            path = out_dir / "bootloader.bin"
            path.write_bytes(self.data[start:end])
            written.append(path)

        for part in report["partitions"]:
            if part["size"] == 0:
                continue
            start = part["offset"]
            end = start + part["size"]
            path = out_dir / f"{part['name'].lower()}.bin"
            path.write_bytes(self.data[start:end])
            written.append(path)
        return written


def human(report: dict[str, Any]) -> str:
    lines: list[str] = []
    add = lines.append
    add(f"file: {report['file']}")
    add(f"size: {report['size']} bytes ({report['size']/1024/1024:.2f} MiB)")
    if not report["size_ok"]:
        add(f"WARNING: expected {FLASH_SIZE} bytes for 2 MiB flash")
    add("")

    boot = report.get("boot") or {}
    if boot:
        add("HLKJ boot header")
        add(f"  magic         : {boot['magic']}")
        add(f"  load base     : 0x{boot['base']:08X}")
        add(f"  entry         : 0x{boot['entry']:08X}")
        add(f"  payload       : flash 0x{boot['offset']:06X}.."
            f"0x{boot['offset'] + boot['length']:06X} "
            f"({boot['length']} bytes)")
        add(f"  payload CRC16 : stored 0x{boot['payload_crc_stored']:04X}, "
            f"calc 0x{boot.get('payload_crc_calc', 0):04X} "
            f"[{'OK' if boot.get('payload_crc_ok') else 'FAIL'}]")
        add(f"  header CRC16  : stored 0x{boot['header_crc_stored']:04X}, "
            f"calc 0x{boot['header_crc_calc']:04X} "
            f"[{'OK' if boot['header_crc_ok'] else 'FAIL'}]")
        add("")

    parts = report.get("partitions") or []
    if parts:
        add("Partitions")
        add("  idx  name   offset     size       xip          crc")
        for p in parts:
            if not p["size"]:
                crc = "-"
            elif not p.get("crc_present", True):
                crc = "n/a"
            else:
                crc = (
                    f"0x{p['crc_stored']:04X} "
                    f"[{'OK' if p.get('crc_ok') else 'FAIL'}]"
                )
            add(
                f"  {p['index']:>3}  {p['name']:<4}  "
                f"0x{p['offset']:06X}  0x{p['size']:06X}  "
                f"0x{p['xip_base']:08X}  {crc}"
            )
        add("")

    firm = report.get("firm")
    if firm:
        add("FIRM header")
        add(f"  file offset   : 0x{firm['offset']:06X}")
        add(f"  XIP base      : 0x{firm['xip_base']:08X}")
        add(f"  loadToRam     : 0x{firm['load_to_ram']:08X}")
        add(f"  runFromRam    : 0x{firm['run_from_ram']:08X}")
        add(f"  loadLength    : 0x{firm['load_length']:06X}")
        add(f"  loadCrc       : stored 0x{firm['load_crc_stored']:04X}, "
            f"calc 0x{firm.get('load_crc_calc', 0):04X} "
            f"[{'OK' if firm.get('load_crc_ok') else 'FAIL'}]")
        add("")

    if report["warnings"]:
        add("Warnings")
        for warning in report["warnings"]:
            add(f"  - {warning}")
        add("")
    if report["errors"]:
        add("Errors")
        for error in report["errors"]:
            add(f"  - {error}")
    else:
        add("Result: OK")

    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dump", type=Path, help="2 MiB SPI NOR dump")
    parser.add_argument("--json", action="store_true", help="print JSON")
    parser.add_argument(
        "--extract",
        type=Path,
        metavar="DIR",
        help="extract bootloader/FIRM/TONE/PSMP into DIR",
    )
    args = parser.parse_args(argv)

    if not args.dump.is_file():
        parser.error(f"no such file: {args.dump}")

    dump = Dump(args.dump)
    report = dump.as_dict()

    if args.extract:
        written = dump.extract(args.extract, report)
        report["extracted"] = [str(p) for p in written]

    if args.json:
        print(json.dumps(report, indent=2, ensure_ascii=False))
    else:
        print(human(report))

    return 0 if not report["errors"] else 1


if __name__ == "__main__":
    sys.exit(main())
