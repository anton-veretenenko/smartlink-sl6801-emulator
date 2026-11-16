#!/usr/bin/env python3
"""Sanity-check a dumped SL6801/SL6806 mask ROM.

This is a heuristic check, not a cryptographic proof.  It looks for the
things that a real mask ROM must have:

  - expected size;
  - a plausible Cortex-M vector table at 0x0;
  - a reset vector inside the ROM with the Thumb bit set;
  - real code at the ROM API addresses documented in sl6801_sys.h;
  - the malloc/free wrappers at 0xC70/0xC74 pointing at 0x9D50/0x9E3C;
  - no huge all-zero / all-0xFF regions.

Usage:
    python3 emulator/tools/check_rom.py smartlink_flash/rom.bin
    python3 emulator/tools/check_rom.py rom.bin --dump smartlink_flash/dump.bin
"""

from __future__ import annotations

import argparse
import collections
import hashlib
import math
import struct
import sys
from pathlib import Path

try:
    from capstone import CS_ARCH_ARM, CS_MODE_MCLASS, CS_MODE_THUMB, CS_OP_IMM, Cs
except ImportError as exc:  # pragma: no cover
    sys.exit(f"missing dependency: {exc}; pip install capstone")

DEFAULT_SIZE = 0x5C000

# Public ROM API addresses from smartlink_flash/payload/sl6801_sys.h
ROM_API_6801 = {
    0x02B0: "printf",
    0x0A32: "strcpy",
    0x0A46: "strncpy",
    0x0A6C: "strchr",
    0x0A88: "strrchr",
    0x0AA2: "strlen",
    0x0AB2: "strcmp",
    0x0ACC: "strncmp",
    0x0AEA: "strcat",
    0x0B00: "strncat",
    0x0B2A: "memcpy",
    0x0BAA: "memset",
    0x0C1E: "memmove",
    0x0C54: "memcmp",
    0x0C70: "malloc_wrapper",
    0x0C74: "free_wrapper",
    0x09D50: "malloc",
    0x09E3C: "free",
    0x09E88: "heap_free",
    0x04C9C8: "rom_main_candidate",
}


def entropy(data: bytes) -> float:
    counts = collections.Counter(data)
    n = len(data)
    return -sum((c / n) * math.log2(c / n) for c in counts.values())


def first_insn(data: bytes, addr: int) -> str:
    md = Cs(CS_ARCH_ARM, CS_MODE_THUMB | CS_MODE_MCLASS)
    for ins in md.disasm(data[addr : addr + 8], addr):
        return f"{ins.mnemonic} {ins.op_str}".strip()
    return "<undecodable>"


def decode_branch_target(data: bytes, addr: int) -> int | None:
    md = Cs(CS_ARCH_ARM, CS_MODE_THUMB | CS_MODE_MCLASS)
    md.detail = True
    for ins in md.disasm(data[addr : addr + 4], addr):
        if ins.operands and ins.operands[0].type == CS_OP_IMM:
            return ins.operands[0].imm
    return None


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("rom", type=Path)
    p.add_argument("--size", type=lambda s: int(s, 0), default=DEFAULT_SIZE)
    p.add_argument("--dump", type=Path, help="optional flash dump for comparison")
    args = p.parse_args(argv)

    if not args.rom.is_file():
        p.error(f"no such file: {args.rom}")
    data = args.rom.read_bytes()

    print(f"file: {args.rom}")
    print(f"size: {len(data)} (0x{len(data):X})")
    print(f"sha256: {hashlib.sha256(data).hexdigest()}")

    ok = True
    if len(data) != args.size:
        print(f"WARN: expected 0x{args.size:X} bytes")
        ok = False

    # Vector table.
    if len(data) < 8:
        print("FAIL: too short for a vector table")
        return 1
    sp, reset = struct.unpack_from("<II", data, 0)
    print(f"initial SP: 0x{sp:08X}")
    print(f"reset PC:   0x{reset:08X}")
    if not (0 < reset < len(data)):
        print("FAIL: reset vector is outside the ROM")
        ok = False
    elif not (reset & 1):
        print("FAIL: reset vector has no Thumb bit")
        ok = False
    if not (0x00800000 <= sp < 0x00900000):
        print("WARN: initial SP is not in the expected SRAM window")

    zero = data.count(0) / len(data)
    ff = data.count(0xFF) / len(data)
    print(f"zero ratio: {zero:.3f}")
    print(f"0xFF ratio: {ff:.3f}")
    print(f"entropy:    {entropy(data):.3f} bits/byte")
    if zero > 0.5 or ff > 0.5:
        print("FAIL: dump looks empty")
        ok = False

    # Big empty pages are suspicious, but a few are normal.
    empty_pages = 0
    for page in range(0, len(data), 0x1000):
        chunk = data[page : page + 0x1000]
        if chunk.count(0) == len(chunk) or chunk.count(0xFF) == len(chunk):
            empty_pages += 1
    print(f"empty 4K pages: {empty_pages}")
    if empty_pages * 0x1000 > len(data) // 2:
        print("FAIL: more than half of the ROM is empty")
        ok = False

    # Known API fingerprint.
    print("\nROM API fingerprint:")
    for addr, name in sorted(ROM_API_6801.items()):
        if addr + 4 > len(data):
            print(f"  0x{addr:05X} {name:<16} OUT OF RANGE")
            ok = False
            continue
        chunk = data[addr : addr + 16]
        code = first_insn(data, addr)
        print(f"  0x{addr:05X} {name:<16} {code}")
        if chunk.count(0) == len(chunk) or chunk.count(0xFF) == len(chunk):
            print(f"    FAIL: {name} is empty")
            ok = False

    # The public malloc/free wrappers should branch to the internal routines.
    malloc_target = decode_branch_target(data, 0x0C70)
    free_target = decode_branch_target(data, 0x0C74)
    print(f"\nmalloc wrapper -> 0x{malloc_target:05X}" if malloc_target else "\nmalloc wrapper: no branch")
    print(f"free wrapper   -> 0x{free_target:05X}" if free_target else "free wrapper: no branch")
    if malloc_target != 0x09D50:
        print("WARN: malloc wrapper target is not 0x9D50")
    if free_target != 0x09E3C:
        print("WARN: free wrapper target is not 0x9E3C")

    # Optional comparison with the flash dump.
    if args.dump:
        flash = args.dump.read_bytes()
        same = flash[: len(data)] == data
        print(f"\nflash prefix identical: {same}")
        if same:
            print("FAIL: rom.bin is just the flash alias, not mask ROM")
            ok = False
        else:
            print(f"flash starts with: {flash[:8].hex(' ')}")
            print(f"rom starts with:   {data[:8].hex(' ')}")

    print("\nRESULT:", "OK (looks like a real ROM)" if ok else "SUSPICIOUS")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
