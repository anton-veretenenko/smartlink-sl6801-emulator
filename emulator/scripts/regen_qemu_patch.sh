#!/usr/bin/env bash
# Regenerate qemu/0001-smartlink-sl6801.patch from a clean QEMU tree and the
# modified tree, and refresh the in-repo copy of the machine source.
#
# Defaults assume the build_qemu_m1.sh layout:
#   CLEAN=$EMU/qemu/work/qemu-8.2.2-clean   (pristine tarball tree)
#   TREE =$EMU/qemu/work/qemu-8.2.2         (patched/build tree)
# Override with the CLEAN / TREE environment variables.
set -eu
set -o pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
EMU="$ROOT/emulator"
CLEAN="${CLEAN:-$EMU/qemu/work/qemu-8.2.2-clean}"
TREE="${TREE:-$EMU/qemu/work/qemu-8.2.2}"
OUT="$EMU/qemu/0001-smartlink-sl6801.patch"

if [ ! -d "$CLEAN" ] || [ ! -d "$TREE" ]; then
    echo "need a clean and a modified QEMU tree (CLEAN=$CLEAN TREE=$TREE)" >&2
    exit 2
fi

FILES=(
    configs/devices/arm-softmmu/default.mak
    hw/arm/Kconfig
    hw/arm/meson.build
    accel/tcg/icount-common.c
    system/vl.c
    system/physmem.c
    include/hw/arm/armv7m.h
    hw/arm/armv7m.c
    target/arm/cpu.c
    target/arm/cpu.h
    target/arm/tcg/m_helper.c
)

{
    for f in "${FILES[@]}"; do
        diff -u "$CLEAN/$f" "$TREE/$f" \
            | sed -E "s#^--- .*#--- a/$f#; s#^\+\+\+ .*#+++ b/$f#" || true
    done
    for new in smartlink_sl6801.c smartlink_audio.c smartlink_sd.c; do
        diff -u /dev/null "$TREE/hw/arm/$new" \
            | sed -E "s#^\+\+\+ .*#+++ b/hw/arm/$new#" || true
    done
} > "$OUT"

for new in smartlink_sl6801.c smartlink_audio.c smartlink_sd.c; do
    cp "$TREE/hw/arm/$new" "$EMU/qemu/$new"
done
echo "wrote $OUT ($(wc -l < "$OUT") lines)"
