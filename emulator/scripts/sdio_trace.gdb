# sdio_trace.gdb -- log SD commands issued by the bootloader update path.
#
# Usage:
#   qemu-system-arm -M "smartlink-sl6801,...,boot-decision=6,hang-detect=off" \
#       -S -gdb tcp:127.0.0.1:12345 ...
#   arm-none-eabi-gdb -q -batch -x emulator/scripts/sdio_trace.gdb
#
# 0x40a2 is the mask-ROM sd_start_cmd(dev, cmd_struct): r1[0] = ARG,
# r1[4] = command word (index | flags).  It is called both by the ROM
# full-init and by the bootloader's own dispatcher (return address
# 0x8230b9 in the boot-decision=6 path).
#
# For register-level tracing without GDB use SL6801_SD_TRACE=1; the
# device then prints every non-polled MMIO access and each command.

set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote :12345
monitor system_reset

hbreak *0x40a2
commands 1
silent
printf "SD start dev=%p arg=0x%08x cmdword=0x%08x\n", \
  $r0, *(unsigned int *)$r1, *(unsigned int *)($r1 + 4)
continue
end

continue
