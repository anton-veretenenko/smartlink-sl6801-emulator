# Capture the stock LCD frame from the dedicated 128x160 RGB565 window.
#
# The emulated ST7735S (0x40095000) replays the DCS command stream into the
# guest framebuffer at 0x50000000.  This script attaches to a running guest
# and dumps that window so the host can render it.  The runner substitutes
# __FB_OUT__ with a concrete path.
set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote :12345

printf "M2FB PC=%p\n", $pc
dump binary memory __FB_OUT__ 0x50000000 0x5000A000
printf "M2FB dumped 0x50000000..0x5000A000 to __FB_OUT__\n"
detach
quit
