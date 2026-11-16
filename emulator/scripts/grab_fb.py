#!/usr/bin/env python3
"""Grab the SL6801 framebuffer from a running QEMU monitor socket.

The emulator maps a dedicated 128x160 RGB565 framebuffer at 0x50000000.
QEMU's HMP `pmemsave` command can dump it without any display backend.

Usage:
    grab_fb.py <monitor-socket> <out.ppm> [--scale N] [--qemu-cwd DIR]

Note: QEMU's HMP parser rejects absolute paths in pmemsave, so the dump is
written to a relative filename in QEMU's working directory (--qemu-cwd).
"""

import argparse
import os
import socket
import struct
import sys
import time

FB_ADDR = 0x50000000
FB_W = 128
FB_H = 160
FB_SIZE = FB_W * FB_H * 2
RAW_NAME = "sl6801-fb.bin"


def hmp_command(sock_path: str, command: str) -> None:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(5)
    s.connect(sock_path)
    time.sleep(0.1)
    try:
        s.recv(4096)
    except OSError:
        pass
    s.sendall(command.encode() + b"\n")
    time.sleep(0.6)
    try:
        s.recv(65536)
    except OSError:
        pass
    s.close()


def rgb565_to_ppm(raw: bytes, out: str, scale: int) -> None:
    if len(raw) < FB_SIZE:
        raise SystemExit(f"short framebuffer: {len(raw)} < {FB_SIZE}")

    with open(out, "wb") as f:
        f.write(f"P6\n{FB_W * scale} {FB_H * scale}\n255\n".encode())
        for y in range(FB_H):
            row = bytearray()
            for x in range(FB_W):
                v = struct.unpack_from("<H", raw, (y * FB_W + x) * 2)[0]
                r = ((v >> 11) & 0x1F) * 255 // 31
                g = ((v >> 5) & 0x3F) * 255 // 63
                b = (v & 0x1F) * 255 // 31
                row += bytes((r, g, b)) * scale
            for _ in range(scale):
                f.write(row)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("monitor", help="QEMU HMP unix socket, e.g. /tmp/sl6801-mon")
    ap.add_argument("output", help="output PPM file")
    ap.add_argument("--scale", type=int, default=2)
    ap.add_argument("--qemu-cwd", default=os.getcwd(),
                    help="QEMU process working directory (default: current)")
    args = ap.parse_args()

    raw_path = os.path.join(args.qemu_cwd, RAW_NAME)
    try:
        os.unlink(raw_path)
    except OSError:
        pass

    hmp_command(args.monitor,
                f"pmemsave 0x{FB_ADDR:X} {FB_SIZE} {RAW_NAME}")

    if not os.path.exists(raw_path):
        raise SystemExit(
            f"QEMU did not create {raw_path}; check --qemu-cwd and the monitor")

    with open(raw_path, "rb") as f:
        raw = f.read()
    try:
        os.unlink(raw_path)
    except OSError:
        pass

    rgb565_to_ppm(raw, args.output, max(1, args.scale))
    print(f"wrote {args.output} ({FB_W}x{FB_H} RGB565 -> PPM)")


if __name__ == "__main__":
    main()
