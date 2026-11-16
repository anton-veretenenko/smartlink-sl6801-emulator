set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote :12345
monitor system_reset
hbreak *0x00820000
continue
printf "MILESTONE bootloader pc=%p sp=%p\n", $pc, $sp
printf "FIRM header populated by synthetic ROM:\n"
x/8wx 0x0082CA2C
x/1wx 0x0082C940
delete 1
hbreak *0x00804C40
continue
printf "MILESTONE firm-reset pc=%p sp=%p\n", $pc, $sp
delete 2
hbreak *0x00805200
continue
printf "MILESTONE main-init pc=%p sp=%p\n", $pc, $sp
printf "FIRM reset code at 0x00804C40:\n"
x/8hx 0x00804C40
detach
quit
