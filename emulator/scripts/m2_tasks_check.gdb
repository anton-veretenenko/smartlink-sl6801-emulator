# Attach to a running smartlink-sl6801 guest and dump the state that proves
# ViewTask is a live local CPU0 task with a context-2 mailbox handle.
#
# Usage: the runner substitutes the GDB port and connects to an already
# running QEMU (started without -S).  Addresses:
#   0x0081D4BC  slot 1 of the task table 0x0081D464 (stride 0x58)
#   0x0081CEBC  registered-task mask
#   0x0081CEC0  fed-task mask
#   0x0081BB38  ViewTask UI state (2 = running, 1 = active, 0 = init)
set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote :12345

printf "M2TASK PC=%p LR=%p\n", $pc, $lr
set $e = 0x0081D4BC
printf "M2TASK SLOT1 type=%d ctx=%08x handle=%08x entry=%08x name=%08x prio=%02x stack=%08x sel=%02x\n", *(unsigned char*)$e, *(unsigned int*)($e+4), *(unsigned int*)($e+8), *(unsigned int*)($e+0x0C), *(unsigned int*)($e+0x1C), *(unsigned char*)($e+0x20), *(unsigned int*)($e+0x24), *(unsigned char*)($e+0x54)
printf "M2TASK ALIVE reg=%08x fed=%08x\n", *(unsigned int*)0x0081CEBC, *(unsigned int*)0x0081CEC0
set $h = *(unsigned int*)($e+8)
if $h != 0
    printf "M2TASK HANDLE=%08x entry=%08x queue=%08x\n", $h, *(unsigned int*)($h+0), *(unsigned int*)($h+0x10)
end
printf "M2TASK STATE ui=%d\n", *(unsigned char*)0x0081BB38
detach
quit
