# sdio_hang.gdb -- inspect the SD path when boot-decision=6 stops.
#
# Usage:
#   qemu-system-arm -M "smartlink-sl6801,...,boot-decision=6,hang-detect=off" \
#       -S -gdb tcp:127.0.0.1:12345 ...
#   arm-none-eabi-gdb -q -batch -x emulator/scripts/sdio_hang.gdb
#
# Historical breakpoints:
#   0x3d62  ctrl reset self-clear wait (used to hang before the model
#           cleared CTRL[2:0]); now only a useful regression probe.
#   0x4604  FIFO-empty wait in ROM sd_fifo_read_word (used to hang when
#           STATUS[2] was inverted).
#   0x828560  bootloader panic loop: reached when 0:\update.up exists but
#           its header is invalid.  This is NOT an SD failure.

set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote :12345
monitor system_reset

hbreak *0x3d62
commands 1
silent
printf "REGRESSION ctrl reset wait pc=%p CTRL=0x%08x\n", \
  $pc, *(unsigned int *)0x40003000
detach
quit
end

hbreak *0x4604
commands 2
silent
printf "REGRESSION fifo-empty wait pc=%p STATUS=0x%08x\n", \
  $pc, *(unsigned int *)0x40003048
detach
quit
end

hbreak *0x828560
commands 3
silent
printf "bootloader panic pc=%p (bad update.up header, not SD)\n", $pc
printf "SD RINTSTS=0x%08x STATUS=0x%08x IDSTS=0x%08x CMD=0x%08x ARG=0x%08x\n", \
  *(unsigned int *)0x40003034, *(unsigned int *)0x40003048, \
  *(unsigned int *)0x4000308c, *(unsigned int *)0x40003004, \
  *(unsigned int *)0x40003008
detach
quit
end

continue
