# Force the guest into a one-instruction infinite loop to exercise the
# QEMU hang detector.  Run against a booted machine started with
#   -qmp ... -S -gdb tcp::PORT
# Replace :12345 with the actual GDB port.
#
# Expected QEMU log line (hang-ms=1000 in this example):
#   HANG pc=0x0087f000 after 1000ms
set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote :12345
# Thumb "b ." at an unused SRAM address.
set {unsigned short}0x0087F000 = 0xE7FE
set $pc = 0x0087F000
printf "HANG inject: b . at %p\n", $pc
detach
quit
