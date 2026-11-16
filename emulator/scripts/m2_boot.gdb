set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote :12345
monitor system_reset
printf "M2 RESET pc=%p sp=%p\n", $pc, $sp
printf "real ROM vector table:\n"
x/4wx 0x00000000
printf "real ROM printf entry:\n"
x/4hx 0x000002B0
hbreak *0x00820470
continue
printf "M2 BOOTLOADER pc=%p sp=%p\n", $pc, $sp
printf "M2 CTX flash_offset=%p firm_header_len=%p\n", *(unsigned int *)0x0082C940, *(unsigned int *)0x0082CA2C
x/4wx 0x0082CA2C
delete
hbreak *0x00804C40
continue
printf "M2 FIRM pc=%p sp=%p ctx=%p\n", $pc, $sp, *(unsigned int *)0x0082C940
printf "FIRM reset code:\n"
x/8hx 0x00804C40
delete
hbreak *0x00805200
continue
printf "M2 MAIN pc=%p sp=%p ctx=%p\n", $pc, $sp, *(unsigned int *)0x0082C940
delete
hbreak *0x00CFA760
continue
printf "M2 HEAP malloc size=%p\n", $r0
hbreak *0x00CFA764
continue
printf "M2 HEAP result=%p\n", $r0
detach
quit
