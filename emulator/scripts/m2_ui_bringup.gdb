set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote :12345
printf "M2UI ATTACH pc=%p\n", $pc
# Bring-up workaround while context 2 is absent:
#  - give the mailbox code a master/slave buffer;
#  - skip the software task monitor that declares ViewTask dead.
# The guest is already running; writing XIP RAM and SRAM works live.
set {unsigned int}0x0081AB14 = 0x0082DF00
set {unsigned int}0x0081AB18 = 0x0082DF00
set {unsigned short}0x00CFAEBE = 0xBF00
set {unsigned short}0x00CFAEC0 = 0xBF00
printf "M2UI PATCHED mailbox+monitor\n"
detach
quit
