# Run the context-2 tasks on CPU0 while CPU1 is parked.
#
# In this firmware only ViewTask is created as a remote (type=1) task:
# it is the only TCB whose SP/context is zero after boot.  The other
# tasks (Main/Transmit/Pre/Mgr/Media) are local (type=0).
#
# ViewTask is therefore created through the normal LOCAL path so it gets
# a real CPU0 stack/context and is scheduled by CPU0's RTOS.  Because its
# loop reads its inbox through [TCB+8] (80d81e/80da06) and
# trans_send_to_view (0xd42228) delivers through [TCB+8] (80d8da), the
# context-2 mailbox handle must still be built: a code cave keyed on the
# task selector (desc[+0x54] == 3) runs the REMOTE body of FUN_00d6ca7c
# right after the local context is created.
#
#   local path:  ... bl cfa9d4 -> b.w cave
#   cave:        selector == 3 ?  (str ctx -> TCB[+4]; b remote body)
#                                :  (original local stores; b tail)
#
# The mailbox API is then nudged to work on CPU0 (CPU id 0): the receive
# primitives reject the wrong core id and the notify loops would spin
# forever because the parked CPU1 never drains their rings.
#
# All patches below are derived from the stock firmware; see M2-RESULTS.md
# and docs/bank-00400000.md.
set pagination off
set confirm off
set architecture arm
set remotetimeout 10
target remote :12345

# ---------------------------------------------------------------------------
# Hybrid code cave at 0x00400100 (the unused context-2 bank RAM).
#   ldr  r3, [r4, #0x54]   ; task selector
#   cmp  r3, #3
#   bne  1f
#   str  r0, [r4, #4]      ; local context
#   b.w  0xd6cb04          ; -> remote mailbox body
# 1:
#   str  r7, [r4, #16]     ; original local store (r7 == 0)
#   str  r0, [r4, #4]
#   b.w  0xd6cada          ; -> common tail
# ---------------------------------------------------------------------------
set {unsigned short}0x00400100 = 0x6D63
set {unsigned short}0x00400102 = 0x2B03
set {unsigned short}0x00400104 = 0xD102
set {unsigned short}0x00400106 = 0x6060
set {unsigned short}0x00400108 = 0xF16C
set {unsigned short}0x0040010A = 0x9CFC
set {unsigned short}0x0040010C = 0x6127
set {unsigned short}0x0040010E = 0x6060
set {unsigned short}0x00400110 = 0xF16C
set {unsigned short}0x00400112 = 0x9CE3

# FUN_00d6ca7c local branch: after cfa9d4() produced the CPU0 context,
# jump to the cave instead of the two inline stores.
set {unsigned short}0x00D6CAD6 = 0xF693
set {unsigned short}0x00D6CAD8 = 0x9B13

# FUN_00d6ca7c remote body tail: keep the entry in TCB[+0x0C] (copy it
# back from TCB[+0x10]) and store the mailbox handle into TCB[+8]
# (instead of strd r6,r0,[r4,#4]).
#   ldr r3, [r4, #16]
set {unsigned short}0x00D6CB2E = 0x6923
#   str r3, [r4, #12]
set {unsigned short}0x00D6CB30 = 0x6123
#   str r0, [r4, #8]
set {unsigned short}0x00D6CB32 = 0x60A0

# FUN_00cfa5ec: the "mailbox created" notify 80d828(2, handle) cannot be
# serviced while CPU1 is parked, and the ack wait would spin for 1s.
# Skip the notify and take the success return directly.
set {unsigned short}0x00CFA680 = 0xBF00
set {unsigned short}0x00CFA682 = 0xBF00
set {unsigned short}0x00CFA684 = 0xBF00
set {unsigned short}0x00CFA686 = 0xBF00
#   b.n 0xcfa5fc (return handle)
#   target = pc + 4 + imm11*2  ->  0xcfa6a4 - 0xa8 = 0xcfa5fc
set {unsigned short}0x00CFA6A0 = 0xE7AC

# trans_send_to_view: deliver when the target task is LOCAL (type 0)
# instead of only when it is remote (type 1).
#   cmp r3, #0
set {unsigned short}0x00D42280 = 0x2B00

hbreak *0x00CFB2D0
continue

# ---------------------------------------------------------------------------
# ViewTask descriptor patch (on the stack, right before FUN_00d6ca7c).
# ---------------------------------------------------------------------------
printf "VIEWTASK create sp=%p type=%d pri=%d sel=%d entry=%p\n", $sp, *(unsigned char*)($sp), *(unsigned char*)($sp+0x20), *(unsigned char*)($sp+0x54), *(unsigned int*)($sp+0x10)

# type 1 -> 0 (local task)
set {unsigned char}($sp + 0x00) = 0
# entry in the local layout
set {unsigned int}($sp + 0x0C) = *(unsigned int*)($sp + 0x10)
# priority (MainTask uses 1; 0 is low and does not starve it)
set {unsigned char}($sp + 0x20) = 0
printf "VIEWTASK patched type=%d pri=%d sel=%d entry=%p\n", *(unsigned char*)($sp), *(unsigned char*)($sp+0x20), *(unsigned char*)($sp+0x54), *(unsigned int*)($sp+0x0C)

# ---------------------------------------------------------------------------
# RAM patches (mailbox helpers, valid only after the early copy).
# ---------------------------------------------------------------------------
# 80da06: drop the "cpu id == 0" reject
set {unsigned short}0x0080DA12 = 0xBF00
# 80d956: drop the consumer-id reject
set {unsigned short}0x0080D968 = 0xBF00
# 80d828: no retry on a full notify ring
set {unsigned short}0x0080D840 = 0xBF00
# 80d84c: no retry on a full notify ring
set {unsigned short}0x0080D864 = 0xBF00

# ---------------------------------------------------------------------------
# Page-message queue delivery on CPU0.
#
# The page queue object (0x832050, reached via TCB[+8]+0x0c) was created for
# context 2 and has xCoreID=1 at +0x28.  In this profile ViewTask consumes it
# on CPU0, where (*0x4000000C)&1 == 0, so page_msg_post -> FUN_0080d91c
# returns -1 before enqueueing anything.
#
# FUN_0080d91c:
#   80d924  bl  0x804edc        ; core-id helper
#   80d928  cbz r0, fail        ; drop this test
# FUN_0080d870 (enqueue):
#   80d87c  ldrb.w r6,[r4,#0x28] ; queue->xCoreID
#   80d880  cmp r6,r0
#   80d882  bne fail
#   80d8b4  cbnz r6, remote_notify
# Force xCoreID to 0 so the compare passes and the LOCAL semaphore/notify
# path is used instead of the parked CPU1 path.
set {unsigned short}0x0080D928 = 0xBF00
set {unsigned short}0x0080D87C = 0x2600
set {unsigned short}0x0080D87E = 0xBF00

# After enqueue FUN_0080d870 calls FUN_0080d84c(1, queue+0x1c), an IPC
# message to the context-2 global queue 0x81ab18.  Its consumer
# (FUN_0080d7d8) never runs while CPU1 is parked, so the page pump's receive
# event is never signalled.  FUN_0080d84c(1,event) is just
# FUN_00cfa89e(event) with a queue hop; call it directly:
#   80d8a8  movs r0,#1   -> mov r0,r1
#   80d8aa  bl 0x80d84c  -> bl 0xcfa89e
set {unsigned short}0x0080D8A8 = 0x4608
set {unsigned short}0x0080D8AA = 0xF0EC
set {unsigned short}0x0080D8AC = 0xF7F8

detach
quit
