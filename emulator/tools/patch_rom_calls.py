#!/usr/bin/env python3
"""Patch stock bootloader ROM calls for the M1 emulator spike.

The real mask ROM is not dumped yet.  Until it is, the emulator supplies a
synthetic ROM at 0x10000000.  A Cortex-M `BL` cannot reach that address from
the bootloader (0x82xxxxxx is more than 16 MiB away), so this tool inserts
small SRAM trampolines and rewrites direct ROM calls to point at them.

Outputs:
  - patched flash image (bootloader calls redirected)
  - trampolines.bin (load at 0x0086C000 before boot)
  - rom_calls.json (call-site map for documentation/debugging)

This is a bring-up aid, not part of the final emulator.  When a real mask ROM
dump is available, use it directly and skip this step.
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
from pathlib import Path

try:
    from capstone import CS_ARCH_ARM, CS_MODE_MCLASS, CS_MODE_THUMB, CS_OP_IMM, Cs
    from keystone import KS_ARCH_ARM, KS_MODE_THUMB, Ks
except ImportError as exc:  # pragma: no cover
    sys.exit(f"missing dependency: {exc}; pip install capstone keystone-engine")

BOOT_FILE_OFFSET = 0x60
BOOT_BASE = 0x81FBC0
BOOT_LENGTH = 0xC8EC
ROM_END = 0x5C000
HIGH_ROM_BASE = 0x10000000
TRAMP_BASE = 0x86C000
TRAMP_SIZE = 8


def make_trampoline(target: int) -> bytes:
    # ldr.w pc, [pc, #0] ; .word target
    # The target must have bit 0 set: LDR-to-PC uses BX semantics, and the
    # Cortex-M core must stay in Thumb state.
    return b"\xdf\xf8\x00\xf0" + struct.pack("<I", target | 1)


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("dump", type=Path, help="2 MiB stock dump")
    p.add_argument("out", type=Path, help="patched flash image")
    p.add_argument("--trampolines", type=Path, help="write trampoline blob here")
    p.add_argument("--map", type=Path, help="write JSON call map here")
    args = p.parse_args(argv)

    data = bytearray(args.dump.read_bytes())
    code = bytes(data[BOOT_FILE_OFFSET : BOOT_FILE_OFFSET + BOOT_LENGTH])

    md = Cs(CS_ARCH_ARM, CS_MODE_THUMB | CS_MODE_MCLASS)
    md.detail = True
    md.skipdata = True
    ks = Ks(KS_ARCH_ARM, KS_MODE_THUMB)

    tramps: dict[int, int] = {}
    patches: list[dict] = []
    skipped: list[dict] = []

    for ins in md.disasm(code, BOOT_BASE):
        if ins.mnemonic not in ("bl", "b.w", "blx"):
            continue
        if not ins.operands or ins.operands[0].type != CS_OP_IMM:
            continue
        target = ins.operands[0].imm & 0xFFFFFFFF
        is_low = 0 <= target < ROM_END
        is_high = 0xFFFF0000 <= target <= 0xFFFFFFFF
        if not (is_low or is_high):
            continue

        if ins.size != 4:
            skipped.append(
                {
                    "addr": f"0x{ins.address:08X}",
                    "insn": f"{ins.mnemonic} {ins.op_str}",
                    "reason": "not a 32-bit branch",
                }
            )
            continue

        if target not in tramps:
            index = len(tramps)
            tramps[target] = TRAMP_BASE + index * TRAMP_SIZE
        tramp = tramps[target]

        try:
            enc, _ = ks.asm(f"{ins.mnemonic} 0x{tramp:x}", ins.address)
        except Exception as exc:  # pragma: no cover
            skipped.append(
                {
                    "addr": f"0x{ins.address:08X}",
                    "insn": f"{ins.mnemonic} {ins.op_str}",
                    "reason": f"keystone: {exc}",
                }
            )
            continue
        if len(enc) != 4:
            skipped.append(
                {
                    "addr": f"0x{ins.address:08X}",
                    "insn": f"{ins.mnemonic} {ins.op_str}",
                    "reason": f"encoded to {len(enc)} bytes",
                }
            )
            continue

        off = BOOT_FILE_OFFSET + (ins.address - BOOT_BASE)
        data[off : off + 4] = bytes(enc)
        patches.append(
            {
                "addr": f"0x{ins.address:08X}",
                "insn": f"{ins.mnemonic} {ins.op_str}",
                "target": f"0x{target:08X}",
                "trampoline": f"0x{tramp:08X}",
                "stub": f"0x{HIGH_ROM_BASE + target:08X}" if is_low else f"0x{target:08X}",
            }
        )

    args.out.write_bytes(data)

    tramp_blob = bytearray()
    by_target = {t: TRAMP_BASE + i * TRAMP_SIZE for i, t in enumerate(tramps)}
    for target, tramp in by_target.items():
        stub = HIGH_ROM_BASE + target if target < ROM_END else target
        tramp_blob += make_trampoline(stub)

    if args.trampolines:
        args.trampolines.write_bytes(tramp_blob)

    report = {
        "dump": str(args.dump),
        "output": str(args.out),
        "boot_base": f"0x{BOOT_BASE:08X}",
        "trampoline_base": f"0x{TRAMP_BASE:08X}",
        "trampoline_count": len(tramps),
        "patch_count": len(patches),
        "skipped": skipped,
        "targets": [
            {
                "target": f"0x{target:08X}",
                "trampoline": f"0x{tramp:08X}",
                "stub": f"0x{(HIGH_ROM_BASE + target) if target < ROM_END else target:08X}",
            }
            for target, tramp in by_target.items()
        ],
        "patches": patches,
    }
    if args.map:
        args.map.write_text(json.dumps(report, indent=2) + "\n")

    print(f"patched {len(patches)} call sites, {len(tramps)} trampolines")
    if skipped:
        print(f"skipped {len(skipped)} call sites (see --map)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
