.syntax unified
.cpu cortex-m4
.thumb

.section .vectors,"a",%progbits
.word 0x0083BE90          @ initial SP (bootloader vector table)
.word reset_handler + 1   @ reset
.rept 14
.word hang + 1
.endr

.section .hang,"ax",%progbits
.thumb_func
hang:
    b hang

.section .stub_printf,"ax",%progbits
.thumb_func
rom_printf:
    movs r0, #0
    bx lr

.section .stub_delay,"ax",%progbits
.thumb_func
rom_delay:
    bx lr

@ ROM printf calls 0x264 for every character (r1 = char, r0 = UART base).
@ Redirect it to the QEMU console at 0x4000F000.
.section .stub_putc_log,"ax",%progbits
.thumb_func
rom_putc_log:
    movw r2, #0xF000
    movt r2, #0x4000
    strb r1, [r2]
    bx lr

@ ROM 0x83B4 is a flash-copy helper: r1 is a flash offset, not a RAM
@ address.  Copy from XIP (0x00C00000 + offset) to r0.
.section .stub_flash_memcpy,"ax",%progbits
.thumb_func
rom_flash_memcpy:
    mov r12, r0
    movw r3, #0x0000
    movt r3, #0x00C0
    cmp r1, r3
    bhs 1f
    add r1, r3
1:
    cbz r2, 2f
    ldrb r3, [r1], #1
    strb r3, [r0], #1
    subs r2, r2, #1
    bne 1b
2:
    mov r0, r12
    bx lr

.section .reset,"ax",%progbits
.thumb_func
reset_handler:
    @ copy bootloader: 0x00C00060 -> 0x0081FBC0, 0xC8EC bytes
    movw r0, #0x0060
    movt r0, #0x00C0
    movw r1, #0xFBC0
    movt r1, #0x0081
    movw r2, #0xC8EC
    movt r2, #0x0000
copy_boot:
    ldrb r3, [r0], #1
    strb r3, [r1], #1
    subs r2, r2, #1
    bne copy_boot

    @ The mask ROM copies 0x6B4 bytes of RTOS/boot globals from
    @ ROM 0x0005B800 to RAM 0x00800000 before starting the loader.
    @ Without this, 0x00800478 (PMU event queue depth) stays zero and
    @ tx_queue_create(..., 0, ...) fails.
    movw r0, #0xB800
    movt r0, #0x0005
    movw r1, #0x0000
    movt r1, #0x0080
    movw r2, #0x06B4
    movt r2, #0x0000
copy_rom_globals:
    ldrb r3, [r0], #1
    strb r3, [r1], #1
    subs r2, r2, #1
    bne copy_rom_globals

    @ Mask ROM also zeroes 0x00800800..0x00804AB0.
    movw r1, #0x0800
    movt r1, #0x0080
    movw r3, #0x4AB0
    movt r3, #0x0080
    movs r2, #0
zero_ram:
    str r2, [r1], #4
    cmp r1, r3
    blo zero_ram

    @ populate the FIRM header at 0x0082CA2C from XIP 0x00C0E000
    movw r0, #0xE000
    movt r0, #0x00C0
    movw r1, #0xCA2C
    movt r1, #0x0082
    movs r2, #0x30
copy_firm_header:
    ldrb r3, [r0], #1
    strb r3, [r1], #1
    subs r2, r2, #1
    bne copy_firm_header

    @ boot context: FIRM offset and default 0x100-byte source block
    movw r1, #0xC940
    movt r1, #0x0082
    movw r3, #0xE000
    movt r3, #0x0000
    str r3, [r1]

    movw r1, #0xC8F0
    movt r1, #0x0082
    movw r3, #0x3000
    movt r3, #0x0000
    str r3, [r1]

    movw r0, #0xBE90
    movt r0, #0x0083
    msr msp, r0
    movw r0, #0x0001
    movt r0, #0x0082      @ 0x00820001
    bx r0

.section .stub_memcpy,"ax",%progbits
.thumb_func
rom_memcpy:
    mov r12, r0
1:
    cbz r2, 2f
    ldrb r3, [r1], #1
    strb r3, [r0], #1
    subs r2, r2, #1
    bne 1b
2:
    mov r0, r12
    bx lr

.section .stub_memset,"ax",%progbits
.thumb_func
rom_memset:
    mov r3, r0
1:
    cbz r2, 2f
    strb r1, [r0], #1
    subs r2, r2, #1
    bne 1b
2:
    mov r0, r3
    bx lr

.section .stub_memcpy_alias,"ax",%progbits
.thumb_func
rom_memcpy_alias:
    b.w rom_memcpy

.section .stub_malloc,"ax",%progbits
.thumb_func
rom_malloc:
    movw r1, #0xCFFC
    movt r1, #0x0086
    ldr r2, [r1]
    cmp r2, #0
    bne 1f
    movw r2, #0xD000
    movt r2, #0x0086
1:
    add r3, r2, r0
    adds r3, #7
    bics r3, #7
    str r3, [r1]
    mov r0, r2
    bx lr

.section .stub_free,"ax",%progbits
.thumb_func
rom_free:
    bx lr

.section .stub_heap_free,"ax",%progbits
.thumb_func
rom_heap_free:
    movw r0, #0x0000
    movt r0, #0x0001
    bx lr
