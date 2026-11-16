# Catch the first message that the stock firmware delivers to ViewTask.
#
# ViewTask's state-machine dispatch calls FUN_00d290c8 with the received
# buffer in r0; byte +2 is the message type.  The stock relay
# trans_send_to_view (FUN_00d42228) queues a real view message during the
# boot/UI handshake, so this is the end-to-end proof that the local task
# and its context-2 mailbox handle work.
set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote :12345

hbreak *0x00D290C8
printf "M2VIEW waiting for a ViewTask message...\n"
continue
printf "M2VIEW MESSAGE pc=%p type=%d len=%d\n", $pc, *(unsigned char*)($r0+2), *(unsigned char*)($r0+1)
printf "M2VIEW bytes %02x %02x %02x %02x\n", *(unsigned char*)($r0+0), *(unsigned char*)($r0+1), *(unsigned char*)($r0+2), *(unsigned char*)($r0+3)
detach
quit