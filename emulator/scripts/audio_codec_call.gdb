/*
 * audio_codec_call.gdb -- call audio_codec_init() manually on a booted
 * stock firmware.
 *
 * Why: the codec init sequence normally runs when a PCM stream is
 * opened.  This script forces it from GDB so the register path can be
 * observed without a media file.
 *
 * It uses a safe stack and a "bx lr" trampoline at 0x00400200 (the
 * unused bank-004 RAM), so it does not need an ELF symbol file.
 *
 * Usage:
 *   sed -e 's/:12345/:PORT/' emulator/scripts/audio_codec_call.gdb > /tmp/c.gdb
 *   arm-none-eabi-gdb -q -batch -x /tmp/c.gdb
 *
 * QEMU must be stopped (gdbstub accepts "monitor stop").
 */

set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote :12345
monitor stop

printf "PC before call = %08x SP=%08x\n", $pc, $sp

set {unsigned short}0x00400200 = 0x4770   /* bx lr */
hbreak *0x00400200

hbreak *0xd7b588
commands 2
  printf "FIELD pc=%08x base=%08x mask=%08x val=%08x\n", $pc, $r0, $r1, $r2
  continue
end

set $sp = 0x0087f000
set $lr = 0x00400201
set $pc = 0xd7d5f4
printf "calling audio_codec_init pc=%08x sp=%08x lr=%08x\n", $pc, $sp, $lr
continue
printf "RETURNED pc=%08x\n", $pc

detach
quit
