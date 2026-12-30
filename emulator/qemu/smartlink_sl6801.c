/*
 * Smartlink SL6801 board emulation (M2 bring-up).
 *
 * Address space:
 *   0x00000000 - 0x0005bfff  mask ROM (real dump) or synthetic ROM overlay
 *   0x00000000 - 0x001fffff  flash alias (low priority under the ROM)
 *   0x00800000 - 0x0087ffff  SRAM
 *   0x00c00000 - 0x00dfffff  XIP flash window
 *   0x10000000 - 0x1005bfff  synthetic ROM stub (M1 fallback)
 *   0x30000000 - 0x5fffffff  unimplemented peripheral space
 *   0xe0001000 - 0xe0001fff  DWT (CYCCNT/CTRL)
 *   0xff000000 - 0xffffffff  ROM alias stubs (return immediately)
 *
 * Modes:
 *   rom=<rom.bin>       use the real mask ROM overlay at 0x0; CPU resets
 *                       from the real vector table.  This is the M2 path.
 *   rom-stub=<stub.bin> use the M1 synthetic ROM at 0x10000000 plus the
 *                       SRAM trampolines for the patched bootloader.
 *
 * The real ROM is only 0x5C000 bytes; the flash alias remains visible above
 * it, so the bootloader can call ROM at 0x2B0 and read FIRM at 0xE430 at the
 * same time.  That matches the observed split between ROM calls and flash
 * data reads.
 *
 * Copyright (c) 2026
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 or
 * (at your option) any later version.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "chardev/char-fe.h"
#include "qemu/error-report.h"
#include "qemu/host-utils.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qapi/qmp/dispatch.h"
#include "qapi/qmp/qdict.h"
#include "qapi/qmp/qlist.h"
#include "qapi/qmp/qnum.h"
#include "qapi/qmp/qstring.h"
#include "qemu/thread.h"
#include "hw/boards.h"
#include "hw/arm/boot.h"
#include "hw/arm/armv7m.h"
#include "hw/core/cpu.h"
#include "hw/irq.h"
#include "hw/loader.h"
#include "hw/misc/unimp.h"
#include "hw/qdev-clock.h"
#include "hw/qdev-properties.h"
#include "exec/address-spaces.h"
#include "exec/cpu-common.h"
#include "exec/memattrs.h"
#include "exec/gdbstub.h"
#include "sysemu/sysemu.h"
#include "sysemu/runstate.h"
#include "sysemu/reset.h"
#include "ui/console.h"
#include "qom/object.h"
#include "target/arm/cpu.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include "qemu/atomic.h"

#define TYPE_SMARTLINK_SL6801_MACHINE MACHINE_TYPE_NAME("smartlink-sl6801")
OBJECT_DECLARE_SIMPLE_TYPE(SL6801MachineState, SMARTLINK_SL6801_MACHINE)

/* Implemented by the sl6801-audio device (hw/arm/smartlink_audio.c). */
bool sl6801_audio_dma_channel_routed(unsigned ch);

/* Bluetooth RF/baseband/IRQ26 model helpers (defined below). */
static void sl6801_bt_rf_clock_check(SL6801MachineState *s);

#define SL6801_ROM_BASE        0x00000000
#define SL6801_ROM_SIZE        0x0005C000
#define SL6801_SRAM_BASE       0x00800000
#define SL6801_SRAM_SIZE       0x00080000
#define SL6801_XIP_BASE        0x00C00000
#define SL6801_XIP_SIZE        0x00200000
#define SL6801_BANK004_BASE    0x00400000
#define SL6801_BANK004_SIZE    0x00100000
#define SL6801_ROM_STUB_BASE   0x10000000
#define SL6801_ROM_STUB_SIZE   0x0005C000
#define SL6801_HIGHROM_BASE    0xFF000000
#define SL6801_HIGHROM_SIZE    0x01000000
#define SL6801_PERIPH_BASE     0x30000000
#define SL6801_PERIPH_SIZE     0x30000000
#define SL6801_DWT_BASE        0xE0001000
#define SL6801_DWT_SIZE        0x00001000
#define SL6801_CPU1_BOOT_BASE  0x20000000
#define SL6801_CPU1_BOOT_SIZE  0x00001000
#define SL6801_CPU1_STACK_TOP  0x0087FF00

/*
 * CPU1 wait stub.  The FIRM loads the context-2 scheduler segment into
 * SRAM only after CPU0 has booted a while, so CPU1 starts here and waits
 * for a release word in the scratch SRAM before entering the real
 * context-2 wrapper at 0xCF8A60.
 */
static const uint8_t sl6801_cpu1_stub[] = {
    0x4d, 0xf6, 0xe0, 0x20,   /* movw r0, #0xdae0  (0x0080dae0) */
    0xc0, 0xf2, 0x80, 0x00,   /* movt r0, #0x0080 */
    0x01, 0x68,               /* ldr  r1, [r0] */
    0x00, 0x29,               /* cmp  r1, #0 */
    0xfc, 0xd0,               /* beq  .-8 */
    0x4d, 0xf6, 0xe1, 0x22,   /* movw r2, #0xdae1 */
    0xc0, 0xf2, 0x80, 0x02,   /* movt r2, #0x0080 */
    0x10, 0x47,               /* bx   r2 */
};

#define SL6801_SYSCLK_HZ       24000000ULL
#define SL6801_REFCLK_HZ       1000000ULL
#define SL6801_NUM_IRQ         64
#define SL6801_MAX_API         32
#define NSEC_PER_SEC           1000000000ULL

/* Key ADC (/dev/kadc_ch0..9). */
#define SL6801_KADC_CHANNELS   10
#define SL6801_KADC_IDLE       0x0FFF
/*
 * SD card-detect is wired as entry 14 of the channel-1 key ladder
 * (threshold 0x0F50, keycode 0x38).  Any value between the previous
 * threshold (0x0D00) and 0x0F50 produces the sd_detect key event; keep a
 * little margin below the threshold.
 */
#define SL6801_KADC_SD_DETECT 0x0F00

/* Clock gate ids from the port's sl6801_regs.h / stock clock trace. */
#define SL6801_GATE_DMA       0x21u
#define SL6801_GATE_AUDIO     0x25u
#define SL6801_GATE_PWM       0x44u
#define SL6801_GATE_KADC      0x54u
#define SL6801_GATE_LCDC      0x5Cu
#define SL6801_CLK_GATE_MAX   95u
#define SL6801_CLK_GATE_ACK_OFF 0x60u
#define SL6801_CLK_GATE_REQ_OFF 0x70u

/* CST816D sensor coordinate range; the driver accepts x == 128 (0x80). */
#define SL6801_TOUCH_X_MAX     128
#define SL6801_TOUCH_Y_MAX     159

/* Periodic guest-PC sampler for the hang detector. */
#define SL6801_HANG_PERIOD_MS  100
#define SL6801_HANG_DEFAULT_MS 5000

typedef enum SL6801HangAction {
    SL6801_HANG_ACTION_NONE,
    SL6801_HANG_ACTION_PAUSE,
    SL6801_HANG_ACTION_EXIT,
} SL6801HangAction;

/*
 * SRAM ownership / conflict instrumentation.
 *
 * Declared regions are checked on every SRAM write while at least one
 * region exists.  In that case a single full-SRAM IO overlay (priority 1,
 * below the boot-context overlay at priority 2) is mapped; when the last
 * region is removed the overlay is unmapped and SRAM returns to the plain
 * RAM fast path.  Policies:
 *   watch/allow - count writes and keep per-region last-writer state;
 *   guard       - additionally record a conflict and log it.
 * Rings are fixed-size so long runs have bounded memory use.
 */
#define SL6801_SRAM_REGION_MAX       32
#define SL6801_SRAM_EVENT_MAX        256
#define SL6801_SRAM_CONFLICT_LOG_MAX 32
#define SL6801_SRAM_REGION_NAME_LEN  48

typedef enum SL6801SramPolicy {
    SL6801_SRAM_POLICY_WATCH = 0,
    SL6801_SRAM_POLICY_GUARD,
} SL6801SramPolicy;

typedef struct SL6801SramRegion {
    bool in_use;
    struct SL6801MachineState *s;
    MemoryRegion *mr;
    char name[SL6801_SRAM_REGION_NAME_LEN];
    uint32_t addr;
    uint32_t size;
    SL6801SramPolicy policy;
    uint64_t writes;
    uint64_t conflicts;
    uint32_t last_addr;
    uint32_t last_size;
    uint64_t last_value;
    uint32_t last_pc;
    uint64_t last_seq;
} SL6801SramRegion;

typedef struct SL6801SramEvent {
    uint64_t seq;
    uint32_t addr;
    uint32_t size;
    uint64_t value;
    uint32_t pc;
    char region[SL6801_SRAM_REGION_NAME_LEN];
    SL6801SramPolicy policy;
} SL6801SramEvent;

/* Bluetooth HLE bridge (external virtual headset over TCP). */
#define SL6801_BT_HLE_CMD_PC      0x0081799Au  /* hci_send_cmd entry */
#define SL6801_BT_HLE_ACL_PC      0x00D80F18u  /* hci_acl_send entry */
#define SL6801_BT_HLE_TRIGGER_PC  0x00CFED24u  /* ViewTask loop helper */
#define SL6801_BT_HLE_SEND_EVENT  0x00D92820u  /* btc_send_to_bt_host */
#define SL6801_BT_HLE_CRIT_NEST   0x00800474u  /* FreeRTOS uxCriticalNesting */
#define SL6801_BT_HLE_SCRATCH     0x004E0000u
#define SL6801_BT_HLE_STACK_TOP   0x004E7000u
#define SL6801_BT_HLE_SENTINEL    0x004E7F00u
#define SL6801_BT_HLE_MAX_FRAME   4096
#define SL6801_BT_HLE_POLL_MS     20
/* Tells a port firmware whose BT stack runs on CPU1 that the QEMU bt-hle
 * bridge is active and must be reached through the CPU0 seam proxy. */
#define SL6801_BT_HLE_MARKER_ADDR 0x00878FF0u
#define SL6801_BT_HLE_MARKER_MAGIC 0x484C4531u
#define SL6801_BT_HLE_MARKER_NOT   0xB7B3BACEu

typedef struct SL6801BtCpuState {
    uint32_t regs[16];
    uint32_t xpsr;
    uint32_t exception;
    uint32_t primask;
    uint32_t basepri;
    uint32_t faultmask;
    uint32_t crit_nesting;
} SL6801BtCpuState;

typedef struct SL6801BtFrame {
    uint16_t len;
    uint8_t data[];
} SL6801BtFrame;

/* PMU IRQ used by the stock firmware for /dev/pmu events (NVIC IRQ 3). */
#define SL6801_PMU_IRQ         3

/*
 * Emulated headphone-jack line.  The stock firmware obtains the earphone
 * state from the /dev/exti driver (audio0's pcm_open path); that driver is
 * not part of the CPU0 image, so the emulator exposes the line as a
 * readable CPLD status bit.  Bit 8 of CPLD +0x98 is unused by the stock
 * firmware and does not collide with the operation-done bits (25/29).
 */
#define SL6801_CPLD_JACK_PRESENT  (1u << 8)

/*
 * Bluetooth on-die RF/baseband hardware windows (see
 * docs/bt/irq26-baseband-emulation.md):
 *   0x40010000 / 0x40011000  RF registers (stock RF driver D7E21C..D80248)
 *   0x40020000..0x4002FFFF  baseband control/status/IRQ/timer registers
 *   0x40030000..0x40037FFF  baseband channel/state RAM (also shared audio
 *                           wave aperture at 0x40033000)
 * IRQ26 is the baseband interrupt (vector slot 16+26).
 */
#define SL6801_RF0_BASE        0x40010000u
#define SL6801_RF1_BASE        0x40011000u
#define SL6801_RF_SIZE         0x1000u
#define SL6801_BB_BASE         0x40020000u
#define SL6801_BB_SIZE         0x10000u
#define SL6801_BBR_BASE        0x40030000u
#define SL6801_BBR_SIZE        0x8000u
#define SL6801_BT_IRQ          26u
/* 0x40020020 latches a free-running 16 MHz counter (bits 4..19 are the
 * 16-bit microsecond timestamp used by the stock/ROM baseband scheduler). */
#define SL6801_BB_TIMER_HZ     16000000ULL

/*
 * PWM controller block.  The stock firmware's /dev/pwm_ch3 backend
 * (open handler 0xD67488, HAL 0xC482B8/0xC483BC) programs six channels
 * with a 0x20 stride.  Channel 3 is the display backlight and lives at
 * 0x40084080:
 *
 *   +0x00  control/config: bit4 = channel enable (HAL 0xC483FC)
 *   +0x04  duty/period:    bits 15:0 = duty, bits 31:16 = period
 *   +0x10  start/control:  bit0 = PWM output enable (HAL 0xC4843C)
 *
 * The brightness path FUN_00D4235C(level) builds
 * {channel=3, period=48000, duty=level*480} and the driver writes
 * (period << 16) | duty into +0x04.
 */
#define SL6801_PWM_BASE          0x40084000
#define SL6801_PWM_SIZE          0x1000
#define SL6801_PWM_CH3_BASE      0x80
#define SL6801_PWM_CH3_CTRL      0x00
#define SL6801_PWM_CH3_DUTY      0x04
#define SL6801_PWM_CH3_START     0x10
#define SL6801_PWM_BL_PERIOD     48000
#define SL6801_PWM_BL_DUTY_STEP  480
#define SL6801_BACKLIGHT_DEFAULT 100

/* M1 fallback: ROM entry points used by the patched stock bootloader. */
static const struct {
    uint32_t addr;
    uint32_t offset;
    uint32_t size;
} sl6801_rom_apis[] = {
    { 0x000002B0, 0x000002B0, 0x10 }, /* printf */
    { 0x000003AC, 0x000003AC, 0x10 }, /* delay/no-op */
    { 0x00000FC0, 0x00000FC0, 0x40 },
    { 0x00002564, 0x00002564, 0x40 },
    { 0x000007AC, 0x000007AC, 0x10 },
    { 0x00008568, 0x00008568, 0x10 },
    { 0x00003118, 0x00003118, 0x10 },
    { 0x00003904, 0x00003904, 0x10 },
    { 0x00002A7C, 0x00002A7C, 0x10 },
    { 0x00002D58, 0x00002D58, 0x10 },
    { 0x0004C014, 0x0004C014, 0x10 },
    { 0x0000B2A, 0x0000B2A, 0x20 }, /* memcpy */
    { 0x0000BAA, 0x0000BAA, 0x20 }, /* memset */
    { 0x000083B4, 0x000083B4, 0x10 }, /* memcpy alias */
    { 0x00009BFC, 0x00009BFC, 0x10 },
    { 0x00009D28, 0x00009D28, 0x10 },
    { 0x00009D50, 0x00009D50, 0x30 }, /* malloc */
    { 0x00009E3C, 0x00009E3C, 0x10 }, /* free */
    { 0x00009E88, 0x00009E88, 0x10 }, /* heap_free */
    { 0x0000B514, 0x0000B514, 0x10 },
    { 0x0000B534, 0x0000B534, 0x10 },
    { 0x0000B5E8, 0x0000B5E8, 0x10 }, /* delay/no-op */
};

struct SL6801MachineState;

typedef struct SL6801UsbEp {
    uint16_t txmaxp;
    uint16_t rxmaxp;
    uint16_t txcsr;
    uint16_t rxcsr;
    uint8_t tx_fifo[512];
    uint32_t tx_len;
    uint32_t tx_pos;
    uint8_t rx_fifo[512];
    uint32_t rx_len;
    uint32_t rx_pos;
} SL6801UsbEp;

typedef struct SL6801TimerCh {
    struct SL6801MachineState *s;
    int ch;
} SL6801TimerCh;

struct SL6801MachineState {
    MachineState parent;

    ARMv7MState armv7m;
    ARMv7MState armv7m2;
    MemoryRegion sysmem2;
    MemoryRegion cpu1_boot;
    MemoryRegion ctx2_regs;
    MemoryRegion ctx2_regs1;
    MemoryRegion io_ctx2;
    uint32_t ctx2_ready;
    QEMUTimer *cpu1_release_timer;
    bool cpu1_released;
    MemoryRegion sram;
    MemoryRegion xip;
    MemoryRegion xip_alias;
    MemoryRegion flash_high;
    MemoryRegion rom;
    MemoryRegion rom_stub;
    MemoryRegion highrom;
    MemoryRegion dwt;
    MemoryRegion io_clk;
    uint32_t clk_reg[0x1000 / 4];
    MemoryRegion io_timer;
    MemoryRegion io_timer4;
    QEMUTimer *tmr[4];
    uint32_t tmr_reg[4][8];
    SL6801TimerCh tmr_ch[4];
    qemu_irq tmr_irq[4];
    MemoryRegion io_spi;
    MemoryRegion io_gpio;
    uint32_t gpio_reg[0x1000 / 4];
    uint32_t gpio_out[4];
    /* External drive on the port input pads: mask=1 overrides the float pull. */
    uint32_t gpio_in_mask[4];
    uint32_t gpio_in_value[4];
    bool gpio_model;
    bool gpio_trace;
    MemoryRegion io_lcd;
    MemoryRegion io_dma;
    MemoryRegion console;
    MemoryRegion io_cpld;
    MemoryRegion io_rcc;
    uint32_t rcc_dma_status;
    qemu_irq dma_summary_irq;
    /* Bluetooth RF/baseband registers, channel RAM and IRQ26 model. */
    MemoryRegion io_rf0;
    MemoryRegion io_rf1;
    MemoryRegion io_bb;
    MemoryRegion io_bbr;
    uint8_t rf0_reg[SL6801_RF_SIZE];
    uint8_t rf1_reg[SL6801_RF_SIZE];
    uint8_t bb_reg[SL6801_BB_SIZE];
    uint8_t bbr_ram[SL6801_BBR_SIZE];
    uint32_t bb_irq_flags;      /* 0x40020010 pending flags (read) */
    uint32_t bb_irq_ack;        /* 0x40020018 last W1C ack/mode write */
    uint32_t bb_timer_latch;
    bool bb_timer_latch_valid;
    QEMUTimer *bb_compare_timer;
    QEMUTimer *bt_ready_timer;
    qemu_irq bt_irq;
    qemu_irq bt_irq2;
    bool rf_clock_ready;
    bool bt_baseband_inited;
    MemoryRegion io_adc;
    MemoryRegion io_kadc;
    uint32_t kadc_reg[0x40];
    uint32_t kadc_raw[SL6801_KADC_CHANNELS];
    bool kadc_raw_valid[SL6801_KADC_CHANNELS];
    /* True when the raw value came from a QOM property, not a board wire. */
    bool kadc_raw_user[SL6801_KADC_CHANNELS];
    MemoryRegion io_usb;
    MemoryRegion io_usb4;
    /* USB device controller at 0x40040000 (MUSB peripheral + host channel). */
    uint8_t usb4_reg[0x1000];
    SL6801UsbEp usb_ep[4];
    uint8_t usb4_index;
    uint8_t usb4_faddr;
    uint8_t usb4_power;
    uint8_t usb4_intrusb;
    uint8_t usb4_intrusbe;
    uint8_t usb4_testmode;
    uint16_t usb4_intrtx;
    uint16_t usb4_intrrx;
    uint16_t usb4_intrtxe;
    uint16_t usb4_intrrxe;
    uint16_t usb4_frame;
    uint8_t usb4_dma_mem[0x30];      /* 0x204..0x233 */
    uint32_t usb4_dma_addr[3];
    uint32_t usb4_dma_remaining[3];
    bool usb4_dma_active[3];
    bool usb4_dma_tx[3];
    int usb4_dma_ep[3];
    uint8_t usb4_dma_status;
    bool usb_ep0_status_out_pending;
    qemu_irq usb4_irq[3];
    QEMUTimer *usb4_host_timer;
    QEMUTimer *usb4_sof_timer;
    bool usb_host;
    char *usb_host_chardev;
    CharBackend usb_chr;
    bool usb_chr_ready;
    bool usb_chr_open;
    GString *usb_rx;
    /* Emulated host controller / BOT channel state. */
    bool usb_host_attached;
    bool usb_host_had_detach;
    bool usb_host_enumerated;
    int usb_host_state;
    uint64_t usb_host_next_ms;
    int usb_enum_step;
    int usb_ctl_phase;
    uint8_t usb_ctl_setup[8];
    uint8_t usb_ctl_buf[512];
    int usb_ctl_len;
    int usb_ctl_max;
    uint64_t usb_ctl_start_ms;
    bool usb_ctl_expect_in;
    bool usb_ctl_done;
    bool usb_ctl_ok;
    uint8_t usb_dev_desc[18];
    int usb_dev_desc_len;
    uint8_t usb_cfg_desc[64];
    int usb_cfg_desc_len;
    uint16_t usb_vid;
    uint16_t usb_pid;
    uint8_t usb_ep_in;
    uint8_t usb_ep_out;
    uint16_t usb_ep_maxp;
    char usb_product[64];
    bool usb_cmd_busy;
    uint32_t usb_cmd_tag;
    uint8_t usb_cmd_cdb[16];
    int usb_cmd_cdb_len;
    uint32_t usb_cmd_data_len;
    bool usb_cmd_in;
    uint8_t *usb_cmd_out;
    uint32_t usb_cmd_out_len;
    uint8_t *usb_cmd_inbuf;
    uint32_t usb_cmd_inbuf_cap;
    uint32_t usb_cmd_inbuf_len;
    int usb_bot_phase;
    uint32_t usb_bot_pos;
    uint8_t usb_bot_cbw[31];
    uint8_t usb_bot_csw[13];
    int usb_bot_csw_len;
    uint64_t usb_bot_start_ms;
    uint64_t usb_bot_ready_ms;
    uint64_t usb_bulk_start_ns;
    uint32_t usb_bulk_packets;
    MemoryRegion io_lcd2;
    MemoryRegion io_i2c;
    MemoryRegion io_core;
    MemoryRegion io_core1;
    MemoryRegion mailbox;
    MemoryRegion putc_alias;
    MemoryRegion boot_ctx;
    MemoryRegion memcpy_alias;
    MemoryRegion high_rom_memset;
    MemoryRegion high_rom_memcpy;
    MemoryRegion high_rom_lock;
    MemoryRegion high_rom_unlock;
    MemoryRegion high_rom2_nop;
    MemoryRegion bank004_ram;
    MemoryRegion api[SL6801_MAX_API];
    Clock *sysclk;
    Clock *refclk; /* SysTick external reference (STCLK) */
    uint32_t refclk_hz;

    QemuConsole *lcd_con;
    DisplaySurface *lcd_surface;
    MemoryRegion fb;

    /*
     * ST7735S DCS command stream.  The stock driver writes the command
     * byte to +0x24, latches the value in +0x30 and then commits it by
     * writing the data kind to +0x28 (0 = command parameter byte,
     * 1 = RGB565 pixel).  We replay CASET/RASET/RAMWR into the guest
     * framebuffer so the real panel content is visible to the UI bridge.
     */
    uint8_t dcs_cmd;
    uint8_t dcs_param[16];
    unsigned dcs_nparam;
    uint32_t dcs_value;
    uint16_t dcs_x0;
    uint16_t dcs_x1;
    uint16_t dcs_y0;
    uint16_t dcs_y1;
    uint16_t dcs_cx;
    uint16_t dcs_cy;
    bool dcs_ramwr;
    bool dcs_dirty;

    /*
     * Real panel RAM.  The controller RAM may be wider/taller than the
     * visible glass (ST7735S 132x162, GC9106 130x160); the visible window
     * starts at (panel_xoff, panel_yoff).  DCS writes use controller-RAM
     * coordinates, exactly like the stock driver's CASET/RASET window.
     * MADCTL's BGR bit and INVON are applied when the visible window is
     * copied to the guest framebuffer / display surface.
     */
    uint16_t *panel_ram;
    uint16_t panel_w;
    uint16_t panel_h;
    uint16_t panel_xoff;
    uint16_t panel_yoff;
    uint8_t dcs_madctl;
    bool dcs_inv;
    bool panel_native_bgr;
    bool dcs_sleep;
    bool dcs_display_on;
    bool panel_off_white;

    /*
     * Panel power/protocol state.  A real GC9106 stays dark until the
     * controller has been taken out of reset, the booster was enabled by
     * the 0x80 power command and DISPON arrived.  Keeping these states
     * separate lets the emulator reject an incomplete init sequence
     * instead of showing pixels the hardware would not display, and makes
     * the current state visible through QOM for debugging.
     */
    bool dcs_powered;
    uint8_t dcs_power;
    uint8_t dcs_colmod;
    uint8_t dcs_last_cmd;
    uint32_t dcs_cmd_count;
    bool panel_needs_power_cmd;
    bool panel_trace;
    bool panel_welcome;

    /*
     * Panel DMA channel (descriptor at 0x40001040).  The stock display
     * driver flushes LVGL bands by pushing a RAM buffer to the panel data
     * port 0x40095030.  Without this transfer the rendered frame never
     * reaches the panel (the byte path is only used by the init clear).
     * Register layout: +0x40 ctrl/start, +0x44 memory address,
     * +0x48 device address (0x40095030), +0x4c length.
     */
    MemoryRegion io_lcddma;
    uint32_t lcddma_ctrl;
    uint32_t lcddma_mem;
    uint32_t lcddma_dev;
    uint32_t lcddma_len;
    uint32_t lcddma_status;
    /*
     * The stock display path programs channel 1 (control/config and the
     * top count word) before it sends the first panel command.  Track that
     * order so the emulator can reject an init stream that arrives while
     * the LCD DMA route is still unconfigured; this is what the old port
     * did (dma_init() after gc9106_lcd_init()).
     */
    bool lcddma_configured;
    bool lcddma_started;
    bool panel_before_dma;
    uint32_t panel_dma_dropped;

    /*
     * Generic DMA controller (0x40001000, 8 channels).  Channel 1 is the
     * LCD path above; the other channels are used by the audio stack.  The
     * firmware programs either the stream form (descriptor table in RAM,
     * start via +0x20 bit1) or the low-level form (src/dst/len in
     * registers, start via +0x00 bit30).  Completion is reported in +0x24
     * (bit0 for stream form, bit1 for low-level; W1C) and raises level IRQ
     * 60+ch while either status bit remains set.
     */
    uint32_t dma_reg[8][16];
    /*
     * T90026 hardware DMA address limit for the non-LCD channels.
     *
     * Hardware A/B from the main-firmware bring-up:
     *   - all hardware-proven generic DMA sources stay below 0x00848000
     *     (stock ring 0x0083E078, port 0.51.6 blocks 0x00842128..0x00844130);
     *   - the 0.52 stage-1 build moved the two 4 KiB audio blocks above it
     *     (0x00849E90 / 0x0084E4C8) and the channel-2 transfer never sets
     *     done or raises IRQ 62; the stuck transfer also freezes the LCD
     *     channel, so the screen stops updating while SysTick keeps running.
     *
     * The LCD channel 1 has its own route (LCD_DMA_CFG bit19) and can read
     * the full SRAM window (draw band at 0x00876000), so only channels != 1
     * are checked.  A transfer whose memory range overlaps
     * [dma_sram_limit, SRAM_END) wedges the DMA controller: no copy, no
     * status bit, no IRQ, and LCD channel starts stop completing too.
     * dma_sram_limit == 0 disables the check (debug/compatibility escape).
     */
    uint32_t dma_sram_limit;
    bool dma_stalled;
    uint32_t dma_stall_ch;
    uint32_t dma_stall_addr;
    uint32_t dma_stall_len;
    /* 0x40092000 low-level audio DMA/engine stub (RAM-backed). */
    uint32_t io_dma_reg[0x400];
    QEMUTimer *dma_timer[8];
    SL6801TimerCh dma_ch[8];
    qemu_irq dma_irq[8];
    uint32_t dma_done_bit[8];
    /* Write cursor for routing codec PCM into the 0x40033000 wave RAM. */
    uint32_t audio_wave_pos;

    char *rom_path;
    char *rom_stub_path;
    char *flash_path;
    char *flash_nv_path;
    char *bank004_path;
    char *sd_image_path;
    int flash_nv_fd;
    /* SPI NOR write-enable latch: WREN (0x06) sets it, every erase/program
     * consumes it.  The ROM and stock flash driver require it. */
    bool flash_wel;
    uint8_t flash_sr1;   /* persistent status-1 config bits (BP etc.) */
    uint8_t flash_sr2;   /* status-2/config: bit1 = QE (quad enable) */
    char *trampolines_path;
    bool high_rom_hle;
    bool trace_mmio;

    /* SRAM ownership / write-conflict instrumentation. */
    QemuMutex sram_lock;
    uint8_t *sram_backing;
    SL6801SramRegion sram_regions[SL6801_SRAM_REGION_MAX];
    unsigned sram_region_count;
    bool sram_trace;
    bool sram_conflict_stop;
    bool sram_stop_pending;
    uint64_t sram_seq;
    uint64_t sram_instrumented_writes;
    uint64_t sram_conflicts_total;
    uint64_t sram_conflicts_dropped;
    unsigned sram_conflict_head;
    unsigned sram_conflict_count;
    SL6801SramEvent sram_conflict_ring[SL6801_SRAM_EVENT_MAX];
    unsigned sram_conflict_logged;
    bool sram_conflict_log_suppressed;
    uint64_t sram_writes_dropped;
    unsigned sram_write_head;
    unsigned sram_write_count;
    SL6801SramEvent sram_write_ring[SL6801_SRAM_EVENT_MAX];
    char *sram_regions_arg;

    QEMUTimer *hang_timer;
    QEMUTimer *touch_rekick_timer;
    QEMUTimer *wake_fallback_timer;
    bool hang_detect;
    uint32_t hang_ms;
    SL6801HangAction hang_action;
    uint32_t hang_last_pc;
    uint64_t hang_same_ticks;
    bool hang_reported;

    /* DWT */
    uint32_t cpld_status;
    /*
     * CPLD board-glue registers (0x40085000 + offset).  Most are simple
     * read/write words; +0x98 is a command/status register:
     *   ctrl bits 16 and 19 request the core-LDO / rail handshake,
     *   read bits 25 and 29 mirror those requests (and are only present
     *   when the corresponding control bit is set), bit 31 is busy while
     *   the requested operation is pending.  Low bits 4:0 / 12:8 are the
     *   voltage-select fields and are read back so RMW code preserves them.
     */
    uint32_t cpld_regs[0x200 / 4];
    uint32_t cpld98_ctrl;
    uint32_t cpld98_applied;
    uint32_t cpld98_pending;
    int cpld98_busy;
    /*
     * CPLD +0xD0 is the reset/power-down handshake used by the stock
     * screen-off path (FUN_00c39818):
     *   write 0x8 -> wait bit1 set  (reset asserted)
     *   write 0x4 -> wait bit1 clear (reset released)
     * Without a model the guest spins forever before it can enter sleep,
     * so the POWER key never reaches a wake handler.
     */
    uint32_t cpld_d0;
    uint32_t pmu_reg[0x100];
    uint32_t pmu_reg_addr;
    uint32_t boot_decision;
    uint32_t pmu_write_data;
    qemu_irq pmu_irq;
    QEMUTimer *pmu_irq_timer;
    QEMUTimer *sd_detect_timer;
    bool jack_present;

    /* CPLD/RTC alarm block (see FUN_00cfa0d2 / 0x80D524). */
    uint32_t rtc_status;   /* +0x2C: bit0 alarm0, bit1 second tick, bit2 alarm1 */
    uint32_t rtc_alarm0;   /* +0x10: seconds countdown */
    uint32_t rtc_alarm0_en;/* +0x18: bit0 enable */
    uint32_t rtc_alarm1;   /* +0x20: packed time */
    uint32_t rtc_alarm1_m; /* +0x24: mask/enable */
    uint32_t rtc_mask30;   /* +0x30: irq enable mask */
    uint32_t rtc_ack34;    /* +0x34: last acked event */
    QEMUTimer *rtc_timer;
    qemu_irq rtc_irq;

    uint32_t lcd_ctrl;
    uint32_t lcd_src;
    uint32_t lcd_dst;
    uint32_t lcd_len;

    uint8_t i2c_reg;
    uint8_t i2c_pos;

    /* CST816D touch panel state (injected through QOM properties). */
    uint32_t touch_x;
    uint32_t touch_y;
    bool touch_pressed;
    bool touch_moved;
    uint32_t touch_gesture;
    uint32_t touch_dev_addr;      /* /dev/tp driver state in SRAM */
    bool touch_dev_scanned;

    /*
     * PWM controller 0x40084000 (six 0x20-spaced channels).  Registers are
     * stored raw so the firmware can read back what it wrote; channel 3 is
     * decoded into the backlight state below.  backlight_on may also differ
     * from level for blanking (sleep) while the brightness setting is kept.
     */
    MemoryRegion io_pwm;
    uint32_t pwm_reg[SL6801_PWM_SIZE / 4];
    bool backlight_on;
    uint32_t backlight_level;      /* 0..100 */
    bool backlight_global_seen;
    /*
     * Latched when the firmware turns the panel backlight off (idle/sleep)
     * and cleared when it turns it back on.  A POWER press while sleeping
     * falls back to a machine reset if the PMU IRQ does not wake the guest.
     */
    bool sleeping;

    /* GUI/RTC override: a fixed epoch that keeps ticking in guest time. */
    bool rtc_override;
    uint32_t rtc_epoch;
    int64_t rtc_base_ns;

    uint32_t dwt_ctrl;
    uint32_t dwt_frozen;
    uint64_t dwt_base_ns;
    uint32_t dwt_base_cycles;

    /*
     * ViewTask local-task patch, formerly applied by
     * scripts/m2_tasks_local.gdb.  When viewtask-local is on, the static
     * XIP/bank004 patches are written on reset and an internal breakpoint
     * at 0x00CFB2D0 applies the runtime (RAM + stack descriptor) patches.
     */
    bool viewtask_local;
    bool viewtask_bp_armed;
    bool viewtask_patched;
    QEMUBH *viewtask_resume_bh;

    /* Bluetooth HLE bridge: host HCI/ACL <-> external virtual headset. */
    bool bt_hle;
    char *bt_hle_addr;
    int bt_sock;
    GMutex bt_lock;
    GQueue *bt_txq;
    uint8_t bt_rxbuf[8192];
    size_t bt_rxpos;
    size_t bt_rxlen;
    QEMUTimer *bt_poll_timer;
    QEMUBH *bt_resume_bh;
    bool bt_bp_cmd_armed;
    bool bt_bp_acl_armed;
    bool bt_bp_trigger_armed;
    bool bt_bp_sentinel_armed;
    bool bt_call_active;
    bool bt_step_active;
    int bt_resume_kind;
    SL6801BtCpuState bt_saved;
    int bt_trigger_wanted;
    bool bt_trace;
    /* BT HLE hook addresses; stock defaults, overridable for an own
     * bare-metal firmware (SL6801_BT_HLE_*_PC env vars). */
    uint32_t bt_cmd_pc;
    uint32_t bt_acl_pc;
    uint32_t bt_trigger_pc;
    uint32_t bt_rx_pc;
};

/* Fill a RAM-backed region with the Thumb "bx lr" instruction. */
static void fill_with_bx_lr(MemoryRegion *mr)
{
    uint16_t *p = (uint16_t *)memory_region_get_ram_ptr(mr);
    size_t words = memory_region_size(mr) / 2;

    for (size_t i = 0; i < words; i++) {
        p[i] = 0x4770;
    }
}

static uint32_t sl6801_dwt_cycles(SL6801MachineState *s)
{
    uint64_t now_ns;

    if (!(s->dwt_ctrl & 1)) {
        return s->dwt_frozen;
    }
    now_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (now_ns <= s->dwt_base_ns) {
        return s->dwt_base_cycles;
    }
    return s->dwt_base_cycles +
           (uint32_t)muldiv64(now_ns - s->dwt_base_ns, SL6801_SYSCLK_HZ,
                              NSEC_PER_SEC);
}

static uint64_t sl6801_dwt_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;

    switch (offset) {
    case 0x00: /* CTRL */
        return s->dwt_ctrl;
    case 0x04: /* CYCCNT */
        return sl6801_dwt_cycles(s);
    default:
        return 0;
    }
}

static void sl6801_dwt_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    SL6801MachineState *s = opaque;

    switch (offset) {
    case 0x00: { /* CTRL */
        bool was_enabled = s->dwt_ctrl & 1;
        bool now_enabled = value & 1;
        if (was_enabled && !now_enabled) {
            s->dwt_frozen = sl6801_dwt_cycles(s);
        } else if (!was_enabled && now_enabled) {
            s->dwt_base_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            s->dwt_base_cycles = s->dwt_frozen;
        }
        s->dwt_ctrl = value;
        break;
    }
    case 0x04: /* CYCCNT */
        if (s->dwt_ctrl & 1) {
            s->dwt_base_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            s->dwt_base_cycles = value;
        } else {
            s->dwt_frozen = value;
        }
        break;
    default:
        break;
    }
}

static uint32_t sl6801_guest_pc(void)
{
    if (!first_cpu) {
        return 0;
    }
    return ARM_CPU(first_cpu)->env.regs[15];
}


/* --------------------------------------------------------------------- *
 * SRAM ownership, write tracking and guard-region conflict reporting.
 * --------------------------------------------------------------------- */

static SL6801MachineState *sl6801_active_machine;

static uint32_t sl6801_sram_guest_pc(void)
{
    CPUState *cpu = current_cpu;

    if (cpu) {
        return ARM_CPU(cpu)->env.regs[15];
    }
    return sl6801_guest_pc();
}

static uint64_t sl6801_sram_load_le(const uint8_t *p, unsigned size)
{
    uint64_t v = 0;
    unsigned i;

    for (i = 0; i < size && i < 8; i++) {
        v |= (uint64_t)p[i] << (8 * i);
    }
    return v;
}

static void sl6801_sram_store_le(uint8_t *p, uint64_t v, unsigned size)
{
    unsigned i;

    for (i = 0; i < size && i < 8; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static const char *sl6801_sram_policy_name(SL6801SramPolicy policy)
{
    return policy == SL6801_SRAM_POLICY_GUARD ? "guard" : "watch";
}

static bool sl6801_sram_parse_policy(const char *value,
                                     SL6801SramPolicy *policy)
{
    if (!value || !strcasecmp(value, "watch") ||
        !strcasecmp(value, "allow") || !strcasecmp(value, "track")) {
        *policy = SL6801_SRAM_POLICY_WATCH;
        return true;
    }
    if (!strcasecmp(value, "guard") || !strcasecmp(value, "forbidden") ||
        !strcasecmp(value, "forbid")) {
        *policy = SL6801_SRAM_POLICY_GUARD;
        return true;
    }
    return false;
}

static void sl6801_sram_ring_push(SL6801SramEvent *ring, unsigned *head,
                                  unsigned *count,
                                  const SL6801SramEvent *event,
                                  uint64_t *dropped)
{
    if (*count < SL6801_SRAM_EVENT_MAX) {
        (*count)++;
    } else {
        (*dropped)++;
    }
    ring[*head] = *event;
    *head = (*head + 1) % SL6801_SRAM_EVENT_MAX;
}

static unsigned sl6801_sram_ring_index(unsigned head, unsigned count,
                                       unsigned pos)
{
    return (head + SL6801_SRAM_EVENT_MAX - count + pos) %
           SL6801_SRAM_EVENT_MAX;
}

static void sl6801_sram_log_conflict(SL6801MachineState *s,
                                     const SL6801SramEvent *event)
{
    if (s->sram_conflict_logged < SL6801_SRAM_CONFLICT_LOG_MAX) {
        s->sram_conflict_logged++;
        fprintf(stderr,
                "SL6801 SRAM CONFLICT region=%s policy=%s addr=0x%08x "
                "size=%u value=0x%08" PRIx64 " pc=0x%08x seq=%" PRIu64 "\n",
                event->region, sl6801_sram_policy_name(event->policy),
                event->addr, event->size, event->value, event->pc,
                event->seq);
        fflush(stderr);
    } else if (!s->sram_conflict_log_suppressed) {
        s->sram_conflict_log_suppressed = true;
        fprintf(stderr,
                "SL6801 SRAM CONFLICT log limit (%u) reached; further "
                "messages suppressed (structured records remain available "
                "in the bounded %u-entry ring)\n",
                SL6801_SRAM_CONFLICT_LOG_MAX, SL6801_SRAM_EVENT_MAX);
        fflush(stderr);
    }
}

static void sl6801_sram_note_write_locked(SL6801MachineState *s,
                                          uint32_t addr, unsigned size,
                                          uint64_t value, uint32_t pc,
                                          bool *stop_request)
{
    SL6801SramRegion *matches[SL6801_SRAM_REGION_MAX];
    unsigned nmatch = 0;
    uint64_t write_end = (uint64_t)addr + size;
    uint64_t seq;
    unsigned i;

    for (i = 0; i < SL6801_SRAM_REGION_MAX; i++) {
        SL6801SramRegion *r = &s->sram_regions[i];
        uint64_t region_end;

        if (!r->in_use) {
            continue;
        }
        region_end = (uint64_t)r->addr + r->size;
        if (addr < region_end && (uint64_t)r->addr < write_end) {
            matches[nmatch++] = r;
        }
    }
    if (nmatch == 0) {
        return;
    }

    seq = ++s->sram_seq;
    s->sram_instrumented_writes++;

    if (s->sram_trace) {
        SL6801SramEvent ev;

        memset(&ev, 0, sizeof(ev));
        ev.seq = seq;
        ev.addr = addr;
        ev.size = size;
        ev.value = value;
        ev.pc = pc;
        ev.policy = matches[0]->policy;
        g_strlcpy(ev.region, matches[0]->name, sizeof(ev.region));
        sl6801_sram_ring_push(s->sram_write_ring, &s->sram_write_head,
                              &s->sram_write_count, &ev,
                              &s->sram_writes_dropped);
    }

    for (i = 0; i < nmatch; i++) {
        SL6801SramRegion *r = matches[i];

        r->writes++;
        r->last_addr = addr;
        r->last_size = size;
        r->last_value = value;
        r->last_pc = pc;
        r->last_seq = seq;

        if (r->policy != SL6801_SRAM_POLICY_GUARD) {
            continue;
        }

        r->conflicts++;
        s->sram_conflicts_total++;

        {
            SL6801SramEvent cev;

            memset(&cev, 0, sizeof(cev));
            cev.seq = seq;
            cev.addr = addr;
            cev.size = size;
            cev.value = value;
            cev.pc = pc;
            cev.policy = SL6801_SRAM_POLICY_GUARD;
            g_strlcpy(cev.region, r->name, sizeof(cev.region));
            sl6801_sram_ring_push(s->sram_conflict_ring,
                                  &s->sram_conflict_head,
                                  &s->sram_conflict_count, &cev,
                                  &s->sram_conflicts_dropped);
            sl6801_sram_log_conflict(s, &cev);
        }

        if (s->sram_conflict_stop && !s->sram_stop_pending) {
            s->sram_stop_pending = true;
            *stop_request = true;
        }
    }
}

static uint64_t sl6801_sram_instr_read(void *opaque, hwaddr addr,
                                       unsigned size)
{
    SL6801SramRegion *region = opaque;
    SL6801MachineState *s = region->s;
    uint64_t offset = (uint64_t)(region->addr - SL6801_SRAM_BASE) + addr;

    if (offset + size > SL6801_SRAM_SIZE || !s->sram_backing) {
        return 0;
    }
    return sl6801_sram_load_le(s->sram_backing + offset, size);
}

static void sl6801_sram_instr_write(void *opaque, hwaddr addr,
                                    uint64_t value, unsigned size)
{
    SL6801SramRegion *region = opaque;
    SL6801MachineState *s = region->s;
    uint64_t offset = (uint64_t)(region->addr - SL6801_SRAM_BASE) + addr;
    uint32_t abs_addr;
    uint32_t pc;
    bool stop_request = false;

    if (offset + size > SL6801_SRAM_SIZE || !s->sram_backing) {
        return;
    }

    /* Always perform the real write: guard detection observes, it does not
     * suppress the access (strict mode can pause the VM afterwards). */
    sl6801_sram_store_le(s->sram_backing + offset, value, size);

    abs_addr = (uint32_t)(SL6801_SRAM_BASE + offset);
    pc = sl6801_sram_guest_pc();

    qemu_mutex_lock(&s->sram_lock);
    sl6801_sram_note_write_locked(s, abs_addr, size, value, pc,
                                  &stop_request);
    qemu_mutex_unlock(&s->sram_lock);

    if (stop_request) {
        qemu_system_vmstop_request_prepare();
        qemu_system_vmstop_request(RUN_STATE_PAUSED);
    }
}

static const MemoryRegionOps sl6801_sram_instr_ops = {
    .read = sl6801_sram_instr_read,
    .write = sl6801_sram_instr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .valid.unaligned = true,
    .impl.min_access_size = 1,
    .impl.max_access_size = 8,
    .impl.unaligned = true,
};

static void sl6801_sram_unmap_region_locked(SL6801SramRegion *r)
{
    if (!r->mr) {
        return;
    }
    memory_region_del_subregion(get_system_memory(), r->mr);
    object_unparent(OBJECT(r->mr));
    g_free(r->mr);
    r->mr = NULL;
}

static SL6801SramRegion *sl6801_sram_find_region_locked(
    SL6801MachineState *s, const char *name)
{
    unsigned i;

    for (i = 0; i < SL6801_SRAM_REGION_MAX; i++) {
        if (s->sram_regions[i].in_use &&
            !strcmp(s->sram_regions[i].name, name)) {
            return &s->sram_regions[i];
        }
    }
    return NULL;
}

static bool sl6801_sram_add_region_locked(SL6801MachineState *s,
                                          const char *name, uint32_t addr,
                                          uint32_t size,
                                          SL6801SramPolicy policy,
                                          Error **errp)
{
    SL6801SramRegion *r = NULL;
    unsigned i;

    if (!name || !name[0]) {
        error_setg(errp, "SRAM region name must not be empty");
        return false;
    }
    if (strlen(name) >= SL6801_SRAM_REGION_NAME_LEN) {
        error_setg(errp, "SRAM region name too long (max %u chars)",
                   SL6801_SRAM_REGION_NAME_LEN - 1);
        return false;
    }
    if (sl6801_sram_find_region_locked(s, name)) {
        error_setg(errp, "SRAM region '%s' already exists", name);
        return false;
    }
    if (size == 0) {
        error_setg(errp, "SRAM region '%s' size must be nonzero", name);
        return false;
    }
    if (addr < SL6801_SRAM_BASE ||
        (uint64_t)addr + size > SL6801_SRAM_BASE + SL6801_SRAM_SIZE) {
        error_setg(errp,
                   "SRAM region '%s' [0x%08x, 0x%08" PRIx64
                   ") is outside SRAM 0x%08x..0x%08x",
                   name, addr, (uint64_t)addr + size,
                   SL6801_SRAM_BASE,
                   SL6801_SRAM_BASE + SL6801_SRAM_SIZE - 1);
        return false;
    }
    for (i = 0; i < SL6801_SRAM_REGION_MAX; i++) {
        if (!s->sram_regions[i].in_use) {
            r = &s->sram_regions[i];
            break;
        }
    }
    if (!r) {
        error_setg(errp, "too many SRAM regions (max %u)",
                   SL6801_SRAM_REGION_MAX);
        return false;
    }

    memset(r, 0, sizeof(*r));
    r->in_use = true;
    r->s = s;
    g_strlcpy(r->name, name, sizeof(r->name));
    r->addr = addr;
    r->size = size;
    r->policy = policy;
    {
        MemoryRegion *mr = g_new0(MemoryRegion, 1);
        g_autofree char *mr_name =
            g_strdup_printf("sl6801.sram.region.%s", name);

        memory_region_init_io(mr, NULL, &sl6801_sram_instr_ops, r,
                              mr_name, size);
        r->mr = mr;
        /* Priority 1: above the base SRAM RAM region, below the
         * boot-context overlay at 0x82C940 (priority 2). */
        memory_region_add_subregion_overlap(get_system_memory(), addr, mr, 1);
    }
    s->sram_region_count++;
    return true;
}

static bool sl6801_sram_remove_region_locked(SL6801MachineState *s,
                                             const char *name)
{
    SL6801SramRegion *r = sl6801_sram_find_region_locked(s, name);

    if (!r) {
        return false;
    }
    sl6801_sram_unmap_region_locked(r);
    memset(r, 0, sizeof(*r));
    s->sram_region_count--;
    return true;
}

static void sl6801_sram_clear_conflicts_locked(SL6801MachineState *s)
{
    unsigned i;

    s->sram_conflicts_total = 0;
    s->sram_conflicts_dropped = 0;
    s->sram_conflict_head = 0;
    s->sram_conflict_count = 0;
    s->sram_conflict_logged = 0;
    s->sram_conflict_log_suppressed = false;
    s->sram_stop_pending = false;
    for (i = 0; i < SL6801_SRAM_REGION_MAX; i++) {
        if (s->sram_regions[i].in_use) {
            s->sram_regions[i].conflicts = 0;
        }
    }
}

static void sl6801_sram_clear_writes_locked(SL6801MachineState *s)
{
    unsigned i;

    s->sram_instrumented_writes = 0;
    s->sram_writes_dropped = 0;
    s->sram_write_head = 0;
    s->sram_write_count = 0;
    for (i = 0; i < SL6801_SRAM_REGION_MAX; i++) {
        SL6801SramRegion *r = &s->sram_regions[i];

        if (!r->in_use) {
            continue;
        }
        r->writes = 0;
        r->last_addr = 0;
        r->last_size = 0;
        r->last_value = 0;
        r->last_pc = 0;
        r->last_seq = 0;
    }
}

static void sl6801_sram_clear_regions_locked(SL6801MachineState *s)
{
    unsigned i;

    for (i = 0; i < SL6801_SRAM_REGION_MAX; i++) {
        if (s->sram_regions[i].in_use) {
            sl6801_sram_unmap_region_locked(&s->sram_regions[i]);
        }
    }
    memset(s->sram_regions, 0, sizeof(s->sram_regions));
    s->sram_region_count = 0;
}

static void sl6801_sram_clear_all_stats_locked(SL6801MachineState *s)
{
    sl6801_sram_clear_conflicts_locked(s);
    sl6801_sram_clear_writes_locked(s);
    s->sram_seq = 0;
}

static void sl6801_qdict_put_u64(QDict *dict, const char *key, uint64_t value)
{
    qdict_put_obj(dict, key, QOBJECT(qnum_from_uint(value)));
}

static QDict *sl6801_sram_event_to_qdict(const SL6801SramEvent *ev,
                                         bool include_policy)
{
    QDict *d = qdict_new();

    sl6801_qdict_put_u64(d, "seq", ev->seq);
    sl6801_qdict_put_u64(d, "addr", ev->addr);
    qdict_put_int(d, "size", ev->size);
    sl6801_qdict_put_u64(d, "value", ev->value);
    sl6801_qdict_put_u64(d, "pc", ev->pc);
    qdict_put_str(d, "region", ev->region);
    if (include_policy) {
        qdict_put_str(d, "policy", sl6801_sram_policy_name(ev->policy));
    }
    return d;
}

static QDict *sl6801_sram_region_to_qdict(const SL6801SramRegion *r)
{
    QDict *d = qdict_new();

    qdict_put_str(d, "name", r->name);
    sl6801_qdict_put_u64(d, "addr", r->addr);
    sl6801_qdict_put_u64(d, "size", r->size);
    qdict_put_str(d, "policy", sl6801_sram_policy_name(r->policy));
    sl6801_qdict_put_u64(d, "writes", r->writes);
    sl6801_qdict_put_u64(d, "conflicts", r->conflicts);
    sl6801_qdict_put_u64(d, "last_addr", r->last_addr);
    qdict_put_int(d, "last_size", r->last_size);
    sl6801_qdict_put_u64(d, "last_value", r->last_value);
    sl6801_qdict_put_u64(d, "last_pc", r->last_pc);
    sl6801_qdict_put_u64(d, "last_seq", r->last_seq);
    return d;
}

static void sl6801_sram_fill_status_locked(SL6801MachineState *s, QDict *d)
{
    qdict_put_bool(d, "overlay", s->sram_region_count > 0);
    qdict_put_int(d, "region_count", s->sram_region_count);
    qdict_put_bool(d, "trace", s->sram_trace);
    qdict_put_bool(d, "conflict_stop", s->sram_conflict_stop);
    qdict_put_bool(d, "stop_pending", s->sram_stop_pending);
    qdict_put_int(d, "ring_capacity", SL6801_SRAM_EVENT_MAX);
    qdict_put_int(d, "conflict_log_limit",
                  SL6801_SRAM_CONFLICT_LOG_MAX);
    sl6801_qdict_put_u64(d, "seq", s->sram_seq);
    sl6801_qdict_put_u64(d, "instrumented_writes",
                         s->sram_instrumented_writes);
    sl6801_qdict_put_u64(d, "conflicts_total", s->sram_conflicts_total);
    qdict_put_int(d, "conflicts_stored", s->sram_conflict_count);
    sl6801_qdict_put_u64(d, "conflicts_dropped",
                         s->sram_conflicts_dropped);
    qdict_put_int(d, "conflicts_logged", s->sram_conflict_logged);
    qdict_put_bool(d, "conflict_log_suppressed",
                   s->sram_conflict_log_suppressed);
    qdict_put_int(d, "writes_stored", s->sram_write_count);
    sl6801_qdict_put_u64(d, "writes_dropped", s->sram_writes_dropped);
}

static QDict *sl6801_sram_status_dict_locked(SL6801MachineState *s)
{
    QDict *st = qdict_new();

    sl6801_sram_fill_status_locked(s, st);
    return st;
}

static void qmp_sl6801_sram_region_add(QDict *qdict, QObject **ret_data,
                                       Error **errp)
{
    SL6801MachineState *s = sl6801_active_machine;
    const char *name = qdict_get_try_str(qdict, "name");
    const char *policy_str = qdict_get_try_str(qdict, "policy");
    SL6801SramPolicy policy = SL6801_SRAM_POLICY_WATCH;
    int64_t addr;
    int64_t size;
    QDict *rsp;

    if (!s) {
        error_setg(errp, "SL6801 machine is not initialized");
        return;
    }
    if (!name || !name[0]) {
        error_setg(errp, "missing required string argument 'name'");
        return;
    }
    if (!qdict_haskey(qdict, "addr") || !qdict_haskey(qdict, "size")) {
        error_setg(errp, "missing required integer arguments 'addr' and 'size'");
        return;
    }
    addr = qdict_get_int(qdict, "addr");
    size = qdict_get_int(qdict, "size");
    if (addr < 0 || addr > UINT32_MAX || size <= 0 || size > UINT32_MAX) {
        error_setg(errp, "invalid SRAM range addr/size");
        return;
    }
    if (policy_str && !sl6801_sram_parse_policy(policy_str, &policy)) {
        error_setg(errp, "invalid policy '%s' (expected watch/allow or guard)",
                   policy_str);
        return;
    }

    qemu_mutex_lock(&s->sram_lock);
    if (!sl6801_sram_add_region_locked(s, name, (uint32_t)addr,
                                       (uint32_t)size, policy, errp)) {
        qemu_mutex_unlock(&s->sram_lock);
        return;
    }
    rsp = qdict_new();
    qdict_put_obj(rsp, "region",
                  QOBJECT(sl6801_sram_region_to_qdict(
                      sl6801_sram_find_region_locked(s, name))));
    qdict_put_obj(rsp, "status",
                  QOBJECT(sl6801_sram_status_dict_locked(s)));
    qemu_mutex_unlock(&s->sram_lock);
    *ret_data = QOBJECT(rsp);
}

static void qmp_sl6801_sram_region_set(QDict *qdict, QObject **ret_data,
                                       Error **errp)
{
    SL6801MachineState *s = sl6801_active_machine;
    const char *name = qdict_get_try_str(qdict, "name");
    const char *policy_str = qdict_get_try_str(qdict, "policy");
    SL6801SramPolicy policy;
    SL6801SramRegion *r;
    QDict *rsp;

    if (!s) {
        error_setg(errp, "SL6801 machine is not initialized");
        return;
    }
    if (!name || !name[0] || !policy_str) {
        error_setg(errp, "missing required arguments 'name' and 'policy'");
        return;
    }
    if (!sl6801_sram_parse_policy(policy_str, &policy)) {
        error_setg(errp, "invalid policy '%s' (expected watch/allow or guard)",
                   policy_str);
        return;
    }

    qemu_mutex_lock(&s->sram_lock);
    r = sl6801_sram_find_region_locked(s, name);
    if (!r) {
        qemu_mutex_unlock(&s->sram_lock);
        error_setg(errp, "SRAM region '%s' not found", name);
        return;
    }
    r->policy = policy;
    rsp = qdict_new();
    qdict_put_obj(rsp, "region", QOBJECT(sl6801_sram_region_to_qdict(r)));
    qdict_put_obj(rsp, "status",
                  QOBJECT(sl6801_sram_status_dict_locked(s)));
    qemu_mutex_unlock(&s->sram_lock);
    *ret_data = QOBJECT(rsp);
}

static void qmp_sl6801_sram_region_remove(QDict *qdict, QObject **ret_data,
                                          Error **errp)
{
    SL6801MachineState *s = sl6801_active_machine;
    const char *name = qdict_get_try_str(qdict, "name");
    QDict *rsp;

    if (!s) {
        error_setg(errp, "SL6801 machine is not initialized");
        return;
    }
    if (!name || !name[0]) {
        error_setg(errp, "missing required string argument 'name'");
        return;
    }
    qemu_mutex_lock(&s->sram_lock);
    if (!sl6801_sram_remove_region_locked(s, name)) {
        qemu_mutex_unlock(&s->sram_lock);
        error_setg(errp, "SRAM region '%s' not found", name);
        return;
    }
    rsp = qdict_new();
    qdict_put_str(rsp, "removed", name);
    qdict_put_obj(rsp, "status",
                  QOBJECT(sl6801_sram_status_dict_locked(s)));
    qemu_mutex_unlock(&s->sram_lock);
    *ret_data = QOBJECT(rsp);
}

static void qmp_sl6801_sram_list(QDict *qdict, QObject **ret_data,
                                 Error **errp)
{
    SL6801MachineState *s = sl6801_active_machine;
    QList *regions;
    QDict *rsp;
    unsigned i;

    if (!s) {
        error_setg(errp, "SL6801 machine is not initialized");
        return;
    }
    qemu_mutex_lock(&s->sram_lock);
    regions = qlist_new();
    for (i = 0; i < SL6801_SRAM_REGION_MAX; i++) {
        if (s->sram_regions[i].in_use) {
            qlist_append_obj(regions,
                             QOBJECT(sl6801_sram_region_to_qdict(
                                 &s->sram_regions[i])));
        }
    }
    rsp = qdict_new();
    qdict_put_obj(rsp, "regions", QOBJECT(regions));
    qdict_put_obj(rsp, "status",
                  QOBJECT(sl6801_sram_status_dict_locked(s)));
    qemu_mutex_unlock(&s->sram_lock);
    *ret_data = QOBJECT(rsp);
}

static void qmp_sl6801_sram_conflicts(QDict *qdict, QObject **ret_data,
                                      Error **errp)
{
    SL6801MachineState *s = sl6801_active_machine;
    QList *conflicts;
    QDict *rsp;
    unsigned i;

    if (!s) {
        error_setg(errp, "SL6801 machine is not initialized");
        return;
    }
    qemu_mutex_lock(&s->sram_lock);
    conflicts = qlist_new();
    for (i = 0; i < s->sram_conflict_count; i++) {
        unsigned idx = sl6801_sram_ring_index(s->sram_conflict_head,
                                              s->sram_conflict_count, i);
        qlist_append_obj(conflicts,
                         QOBJECT(sl6801_sram_event_to_qdict(
                             &s->sram_conflict_ring[idx], true)));
    }
    rsp = qdict_new();
    qdict_put_obj(rsp, "conflicts", QOBJECT(conflicts));
    qdict_put_obj(rsp, "status",
                  QOBJECT(sl6801_sram_status_dict_locked(s)));
    qemu_mutex_unlock(&s->sram_lock);
    *ret_data = QOBJECT(rsp);
}

static void qmp_sl6801_sram_writes(QDict *qdict, QObject **ret_data,
                                   Error **errp)
{
    SL6801MachineState *s = sl6801_active_machine;
    const char *region_filter = qdict_get_try_str(qdict, "region");
    int64_t limit = qdict_get_try_int(qdict, "limit", 0);
    QList *writes;
    QDict *rsp;
    unsigned i;
    unsigned matching = 0;

    if (!s) {
        error_setg(errp, "SL6801 machine is not initialized");
        return;
    }
    qemu_mutex_lock(&s->sram_lock);
    for (i = 0; i < s->sram_write_count; i++) {
        unsigned idx = sl6801_sram_ring_index(s->sram_write_head,
                                              s->sram_write_count, i);
        if (!region_filter || !region_filter[0] ||
            !strcmp(s->sram_write_ring[idx].region, region_filter)) {
            matching++;
        }
    }
    if (limit > 0 && (uint64_t)matching > (uint64_t)limit) {
        matching = (unsigned)limit;
        /* Show the most recent 'limit' matching entries. */
        writes = qlist_new();
        {
            unsigned skip = 0;
            unsigned total_match = 0;
            unsigned shown = 0;

            for (i = 0; i < s->sram_write_count; i++) {
                unsigned idx = sl6801_sram_ring_index(s->sram_write_head,
                                                      s->sram_write_count, i);
                if (!region_filter || !region_filter[0] ||
                    !strcmp(s->sram_write_ring[idx].region, region_filter)) {
                    total_match++;
                }
            }
            skip = total_match > matching ? total_match - matching : 0;
            total_match = 0;
            for (i = 0; i < s->sram_write_count && shown < matching; i++) {
                unsigned idx = sl6801_sram_ring_index(s->sram_write_head,
                                                      s->sram_write_count, i);
                if (region_filter && region_filter[0] &&
                    strcmp(s->sram_write_ring[idx].region, region_filter)) {
                    continue;
                }
                if (total_match++ < skip) {
                    continue;
                }
                qlist_append_obj(writes,
                                 QOBJECT(sl6801_sram_event_to_qdict(
                                     &s->sram_write_ring[idx], false)));
                shown++;
            }
        }
    } else {
        writes = qlist_new();
        for (i = 0; i < s->sram_write_count; i++) {
            unsigned idx = sl6801_sram_ring_index(s->sram_write_head,
                                                  s->sram_write_count, i);
            if (region_filter && region_filter[0] &&
                strcmp(s->sram_write_ring[idx].region, region_filter)) {
                continue;
            }
            qlist_append_obj(writes,
                             QOBJECT(sl6801_sram_event_to_qdict(
                                 &s->sram_write_ring[idx], false)));
        }
    }
    rsp = qdict_new();
    qdict_put_obj(rsp, "writes", QOBJECT(writes));
    qdict_put_obj(rsp, "status",
                  QOBJECT(sl6801_sram_status_dict_locked(s)));
    qemu_mutex_unlock(&s->sram_lock);
    *ret_data = QOBJECT(rsp);
}

static void qmp_sl6801_sram_clear(QDict *qdict, QObject **ret_data,
                                  Error **errp)
{
    SL6801MachineState *s = sl6801_active_machine;
    const char *what = qdict_get_try_str(qdict, "what");
    QDict *rsp;

    if (!s) {
        error_setg(errp, "SL6801 machine is not initialized");
        return;
    }
    if (!what || !what[0]) {
        what = "all";
    }
    if (strcmp(what, "conflicts") && strcmp(what, "writes") &&
        strcmp(what, "stats") && strcmp(what, "regions") &&
        strcmp(what, "all")) {
        error_setg(errp,
                   "invalid clear target '%s' "
                   "(expected conflicts, writes, stats, regions or all)",
                   what);
        return;
    }

    qemu_mutex_lock(&s->sram_lock);
    if (!strcmp(what, "conflicts")) {
        sl6801_sram_clear_conflicts_locked(s);
    } else if (!strcmp(what, "writes")) {
        sl6801_sram_clear_writes_locked(s);
    } else if (!strcmp(what, "stats")) {
        sl6801_sram_clear_all_stats_locked(s);
    } else if (!strcmp(what, "regions") || !strcmp(what, "all")) {
        sl6801_sram_clear_regions_locked(s);
        sl6801_sram_clear_all_stats_locked(s);
    }
    rsp = qdict_new();
    qdict_put_str(rsp, "cleared", what);
    qdict_put_obj(rsp, "status",
                  QOBJECT(sl6801_sram_status_dict_locked(s)));
    qemu_mutex_unlock(&s->sram_lock);
    *ret_data = QOBJECT(rsp);
}

static void qmp_sl6801_sram_config(QDict *qdict, QObject **ret_data,
                                   Error **errp)
{
    SL6801MachineState *s = sl6801_active_machine;
    QDict *rsp;

    if (!s) {
        error_setg(errp, "SL6801 machine is not initialized");
        return;
    }
    qemu_mutex_lock(&s->sram_lock);
    if (qdict_haskey(qdict, "trace")) {
        s->sram_trace = qdict_get_bool(qdict, "trace");
    }
    if (qdict_haskey(qdict, "conflict_stop")) {
        s->sram_conflict_stop = qdict_get_bool(qdict, "conflict_stop");
        if (!s->sram_conflict_stop) {
            s->sram_stop_pending = false;
        }
    }
    rsp = qdict_new();
    qdict_put_obj(rsp, "status",
                  QOBJECT(sl6801_sram_status_dict_locked(s)));
    qemu_mutex_unlock(&s->sram_lock);
    *ret_data = QOBJECT(rsp);
}

static bool sl6801_sram_parse_config(SL6801MachineState *s, const char *spec,
                                     Error **errp)
{
    gchar **entries = g_strsplit(spec, ";", -1);
    bool ok = true;
    unsigned i;

    for (i = 0; entries[i] && ok; i++) {
        char *entry = g_strstrip(entries[i]);
        gchar **parts;
        char *end = NULL;
        unsigned long long addr;
        unsigned long long size;
        SL6801SramPolicy policy = SL6801_SRAM_POLICY_WATCH;

        if (!entry[0]) {
            continue;
        }
        parts = g_strsplit(entry, ":", -1);
        if (!parts[0] || !parts[1] || !parts[2] ||
            (parts[3] && parts[4])) {
            error_setg(errp,
                       "invalid sram-regions entry '%s' "
                       "(expected NAME:ADDR:SIZE[:POLICY])", entry);
            ok = false;
            g_strfreev(parts);
            break;
        }
        addr = g_ascii_strtoull(parts[1], &end, 0);
        if (!parts[1][0] || (end && *end) || addr > UINT32_MAX) {
            error_setg(errp, "invalid address in sram-regions entry '%s'",
                       entry);
            ok = false;
            g_strfreev(parts);
            break;
        }
        size = g_ascii_strtoull(parts[2], &end, 0);
        if (!parts[2][0] || (end && *end) || size > UINT32_MAX) {
            error_setg(errp, "invalid size in sram-regions entry '%s'",
                       entry);
            ok = false;
            g_strfreev(parts);
            break;
        }
        if (parts[3] && !sl6801_sram_parse_policy(parts[3], &policy)) {
            error_setg(errp, "invalid policy '%s' in sram-regions entry '%s'",
                       parts[3], entry);
            ok = false;
            g_strfreev(parts);
            break;
        }
        ok = sl6801_sram_add_region_locked(s, parts[0], (uint32_t)addr,
                                           (uint32_t)size, policy, errp);
        g_strfreev(parts);
    }
    g_strfreev(entries);
    return ok;
}

static bool sl6801_sram_qmp_registered;

extern QmpCommandList qmp_commands;

static void sl6801_sram_register_qmp(void)
{
    if (sl6801_sram_qmp_registered) {
        return;
    }
    sl6801_sram_qmp_registered = true;
    qmp_register_command(&qmp_commands, "sl6801-sram-region-add",
                         qmp_sl6801_sram_region_add, 0, 0);
    qmp_register_command(&qmp_commands, "sl6801-sram-region-set",
                         qmp_sl6801_sram_region_set, 0, 0);
    qmp_register_command(&qmp_commands, "sl6801-sram-region-remove",
                         qmp_sl6801_sram_region_remove, 0, 0);
    qmp_register_command(&qmp_commands, "sl6801-sram-list",
                         qmp_sl6801_sram_list, 0, 0);
    qmp_register_command(&qmp_commands, "sl6801-sram-conflicts",
                         qmp_sl6801_sram_conflicts, 0, 0);
    qmp_register_command(&qmp_commands, "sl6801-sram-writes",
                         qmp_sl6801_sram_writes, 0, 0);
    qmp_register_command(&qmp_commands, "sl6801-sram-clear",
                         qmp_sl6801_sram_clear, 0, 0);
    qmp_register_command(&qmp_commands, "sl6801-sram-config",
                         qmp_sl6801_sram_config, 0, 0);
}

static void sl6801_trace_mmio(SL6801MachineState *s, const char *name,
                              hwaddr offset, uint64_t value,
                              unsigned size, bool write)
{
    if (!s->trace_mmio) {
        return;
    }
    fprintf(stderr,
            "sl6801-mmio pc=%08x %s %s off=%03x size=%u val=0x%08" PRIx64 "\n",
            sl6801_guest_pc(), name, write ? "W" : "R",
            (unsigned)offset, size, value);
}

static void sl6801_hang_tick(void *opaque)
{
    SL6801MachineState *s = opaque;
    uint32_t pc = sl6801_guest_pc();
    uint64_t need;

    if (!s->hang_detect) {
        timer_mod(s->hang_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  SL6801_HANG_PERIOD_MS * 1000000ULL);
        return;
    }

    /*
     * A halted CPU is idle in WFI, not hung.  Do not count it.  CPU1 is
     * parked in a spin loop on purpose in the current M2 profile, so only
     * CPU0 is sampled.
     */
    if (!first_cpu || first_cpu->halted) {
        s->hang_last_pc = pc;
        s->hang_same_ticks = 0;
        s->hang_reported = false;
        goto out;
    }

    need = (s->hang_ms + SL6801_HANG_PERIOD_MS - 1) /
           SL6801_HANG_PERIOD_MS;
    if (need == 0) {
        need = 1;
    }

    if (pc == s->hang_last_pc) {
        s->hang_same_ticks++;
        if (s->hang_same_ticks >= need && !s->hang_reported) {
            uint64_t elapsed = s->hang_same_ticks * SL6801_HANG_PERIOD_MS;

            /*
             * One concise report per stuck episode.  Do not stop the guest
             * unless explicitly requested with hang-action=.
             */
            fprintf(stderr, "HANG pc=0x%08x after %" PRIu64 "ms\n",
                    pc, elapsed);
            fflush(stderr);
            s->hang_reported = true;
            if (s->hang_action == SL6801_HANG_ACTION_PAUSE) {
                vm_stop(RUN_STATE_PAUSED);
            } else if (s->hang_action == SL6801_HANG_ACTION_EXIT) {
                exit(1);
            }
        }
    } else {
        s->hang_last_pc = pc;
        s->hang_same_ticks = 0;
        s->hang_reported = false;
    }

out:
    timer_mod(s->hang_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              SL6801_HANG_PERIOD_MS * 1000000ULL);
}

/*
 * SD-init workaround.
 *
 * In the single-core profile the bootloader's storage init (HAL_sd_disk_init)
 * disables the periodic "view event" notification that normally makes
 * ViewTask run lv_timer_handler() every few milliseconds.  The CST816D poll
 * and the LVGL input timer then stop even though the rest of the UI and the
 * key-ADC keep running.  The real trigger lives in the missing context-2
 * code; keep the bit alive from the machine side while an SD image is
 * attached.  The flag is a bitmask (0x81BBA8 + 0x3c), so preserve other bits.
 */
#define SL6801_VIEW_FLAG_ADDR   0x0081BBE4u
#define SL6801_TOUCH_REKICK_MS  10
#define SL6801_TOUCH_DEV_HINT   0x0082B350u

static uint32_t sl6801_touch_read32(uint32_t addr)
{
    uint32_t value = 0;

    cpu_physical_memory_read(addr, &value, sizeof(value));
    return le32_to_cpu(value);
}

static void sl6801_touch_write16(uint32_t addr, uint16_t value)
{
    uint16_t le = cpu_to_le16(value);

    cpu_physical_memory_write(addr, &le, sizeof(le));
}

/*
 * The stock CST816D poll (FUN_00d67ef8) is disabled together with the
 * storage-init timer service.  Reproduce its visible effect directly in the
 * /dev/tp driver state so the LVGL input timer (which still runs once the
 * view-event bit is kept alive) sees real coordinates.  This is the same
 * state the I2C poll would have written: +0x20 x, +0x22 y, +0x24 event,
 * +0x38/+0x3a max, +0x3c/+0x3e press origin.
 */
static void sl6801_touch_sync_state(SL6801MachineState *s)
{
    uint32_t dev = s->touch_dev_addr;
    uint16_t x = s->touch_x & 0xFFFF;
    uint16_t y = s->touch_y & 0xFFFF;
    uint16_t event = !s->touch_pressed ? 1 : (s->touch_moved ? 2 : 0);

    if (!dev) {
        return;
    }
    sl6801_touch_write16(dev + 0x20, x);
    sl6801_touch_write16(dev + 0x22, y);
    sl6801_touch_write16(dev + 0x24, event);
    sl6801_touch_write16(dev + 0x38, 128);
    sl6801_touch_write16(dev + 0x3a, 160);
    if (event == 0) {
        sl6801_touch_write16(dev + 0x3c, x);
        sl6801_touch_write16(dev + 0x3e, y);
    }

    /*
     * Storage init also clobbers the LVGL indev state object allocated next
     * to the /dev/tp timer (the block whose address is kept in 0x81CB84).
     * The indev read timer keeps running but then sees stale 0x0190 values.
     * Mirror the screen point into the three last/act/prev slots and the
     * pressed byte so LVGL can generate click/release events again.
     */
    {
        uint32_t indev = sl6801_touch_read32(0x0081CB84u);
        uint16_t sx = (uint16_t)(128 - x);
        uint8_t pressed = s->touch_pressed ? 1 : 0;
        static int last_pressed = -1;
        static bool indev_bad_logged;

        if ((int)pressed != last_pressed) {
            fprintf(stderr,
                    "sl6801: touch sync pressed=%u dev=0x%08x indev=0x%08x "
                    "x=%u y=%u event=%u\n",
                    pressed, dev, indev, x, y, event);
            last_pressed = pressed;
        }
        if (!indev_bad_logged &&
            !(indev >= SL6801_SRAM_BASE &&
              indev + 0x20 < SL6801_SRAM_BASE + SL6801_SRAM_SIZE)) {
            fprintf(stderr,
                    "sl6801: touch indev pointer 0x%08x is outside SRAM\n",
                    indev);
            indev_bad_logged = true;
        }

        if (indev >= SL6801_SRAM_BASE &&
            indev + 0x20 < SL6801_SRAM_BASE + SL6801_SRAM_SIZE) {
            sl6801_touch_write16(indev + 0x08, sx);
            sl6801_touch_write16(indev + 0x0a, y);
            sl6801_touch_write16(indev + 0x0c, sx);
            sl6801_touch_write16(indev + 0x0e, y);
            sl6801_touch_write16(indev + 0x10, sx);
            sl6801_touch_write16(indev + 0x12, y);
            cpu_physical_memory_write(indev + 0x05, &pressed, 1);
        }
    }
}

static void sl6801_touch_dev_find(SL6801MachineState *s)
{
    uint32_t off;
    static unsigned tries;

    tries++;
    if (tries == 300 || (tries > 300 && (tries % 1000) == 0)) {
        fprintf(stderr,
                "sl6801: touch hint 0x%08x = %08x %08x %08x %08x (try %u)\n",
                SL6801_TOUCH_DEV_HINT,
                sl6801_touch_read32(SL6801_TOUCH_DEV_HINT),
                sl6801_touch_read32(SL6801_TOUCH_DEV_HINT + 4),
                sl6801_touch_read32(SL6801_TOUCH_DEV_HINT + 8),
                sl6801_touch_read32(SL6801_TOUCH_DEV_HINT + 0xC), tries);
    }

    /* Fast path: the heap address is deterministic for this firmware. */
    if (sl6801_touch_read32(SL6801_TOUCH_DEV_HINT) == 0x00D67C81u) {
        if (!s->touch_dev_scanned) {
            fprintf(stderr, "sl6801: touch device found at 0x%08x\n",
                    SL6801_TOUCH_DEV_HINT);
        }
        s->touch_dev_addr = SL6801_TOUCH_DEV_HINT;
        s->touch_dev_scanned = true;
        return;
    }
    if (s->touch_dev_scanned) {
        return;
    }
    /*
     * The re-kick timer starts before the UI has opened /dev/tp, so the
     * first scan often runs while the object does not exist yet.  Retry
     * on every tick until the signature is found; only then stop scanning.
     */
    for (off = 0; off + 0x40 < SL6801_SRAM_SIZE; off += 4) {
        uint32_t addr = SL6801_SRAM_BASE + off;

        if (sl6801_touch_read32(addr) == 0x00D67C81u &&
            sl6801_touch_read32(addr + 4) == 0x00D67C61u &&
            sl6801_touch_read32(addr + 8) == 0x00D67DF5u) {
            s->touch_dev_addr = addr;
            s->touch_dev_scanned = true;
            return;
        }
    }
}

static void sl6801_touch_rekick(void *opaque)
{
    SL6801MachineState *s = opaque;
    uint8_t value = 0;
    static bool kick_logged;
    static unsigned ticks;

    ticks++;
    if (ticks == 1 || ticks == 100 || ticks == 1000 || ticks == 10000) {
        fprintf(stderr,
                "sl6801: touch re-kick tick #%u sd=%s patched=%d sleeping=%d "
                "halted=%d dev=0x%08x indev=0x%08x flag=0x%02x\n",
                ticks, s->sd_image_path ? s->sd_image_path : "(null)",
                s->viewtask_patched, s->sleeping,
                first_cpu ? first_cpu->halted : -1,
                s->touch_dev_addr, sl6801_touch_read32(0x0081CB84u),
                sl6801_touch_read32(SL6801_VIEW_FLAG_ADDR) & 0xff);
    }

    if (s->sd_image_path && s->sd_image_path[0] && s->viewtask_patched &&
        !s->sleeping && first_cpu) {
        static bool active_logged;

        sl6801_touch_dev_find(s);
        sl6801_touch_sync_state(s);
        if (!active_logged) {
            fprintf(stderr,
                    "sl6801: touch re-kick active dev=0x%08x found=%d halted=%d\n",
                    s->touch_dev_addr, s->touch_dev_scanned,
                    first_cpu->halted);
            active_logged = true;
        }
        cpu_physical_memory_read(SL6801_VIEW_FLAG_ADDR, &value, 1);
        if (!(value & 1)) {
            value |= 1;
            cpu_physical_memory_write(SL6801_VIEW_FLAG_ADDR, &value, 1);
        }
        /*
         * Writing guest memory does not leave WFI, so kick the CPU when it
         * is parked in WFI.  Do not gate this on !halted: the halted case is
         * exactly the one that needs the kick (the old condition made the
         * kick below unreachable).
         */
        if (first_cpu->halted) {
            if (!kick_logged) {
                fprintf(stderr,
                        "sl6801: touch re-kick active (dev=0x%08x)\n",
                        s->touch_dev_addr);
                kick_logged = true;
            }
            qemu_cpu_kick(first_cpu);
        }
    }
    timer_mod(s->touch_rekick_timer,
              qemu_clock_get_ns(QEMU_CLOCK_REALTIME) +
              SL6801_TOUCH_REKICK_MS * 1000000ULL);
}

/*
 * 0x40080000 clock controller model.
 *
 * Previously this region was an all-ones stub: reads of 0x60..0x7e
 * returned 0xffffffff and 0x00/0x10 returned a fake ready bit.  That hid
 * missing clock-gate/PLL enables and made stock "is gate already enabled"
 * checks (ROM 0x2518) skip the actual enable write.
 *
 * Now registers are backed by clk_reg[] and ready bits only appear after
 * the firmware has enabled the corresponding bit:
 *   - PLL core/cpu/aux (+0x00/+0x08/+0x10): lock bit28 is set only when
 *     both enable bits 31:30 are written;
 *   - gate ACK words (+0x60/+0x64/+0x68): read as stored_ack & stored_req,
 *     so a gate reports ready only after REQ and ACK bits are set;
 *   - CPU/AHB (+0x40/+0x48): bit31 is the divider "busy" flag (0 = done),
 *     so writes leave it clear; the ROM polls until it reads back 0.
 */
static uint32_t sl6801_clk_word_value(SL6801MachineState *s, uint32_t idx)
{
    uint32_t v = s->clk_reg[idx];

    switch (idx) {
    case 0x00 / 4:      /* core PLL */
    case 0x08 / 4:      /* cpu PLL */
    case 0x10 / 4:      /* aux PLL */
        if ((v & 0xc0000000u) == 0xc0000000u) {
            v |= (1u << 28);
        } else {
            v &= ~(1u << 28);
        }
        break;
    case 0x60 / 4:      /* gate ACK bank 0 (ids 0..31) */
    case 0x64 / 4:      /* gate ACK bank 1 (ids 32..63) */
    case 0x68 / 4:      /* gate ACK bank 2 (ids 64..95) */
        v &= s->clk_reg[idx + 4];   /* REQ word is ACK + 0x10 */
        break;
    default:
        break;
    }
    return v;
}

/*
 * A peripheral clock is running only when both its REQ and ACK bits are set.
 * The two gate register banks are laid out as ACK at +0x60 (ids 0..31),
 * +0x64 (32..63), +0x68 (64..95) and REQ at +0x70, +0x74, +0x78.
 */
static bool sl6801_clk_gate_enabled(SL6801MachineState *s, unsigned id)
{
    unsigned bank;
    uint32_t bit;

    if (id > SL6801_CLK_GATE_MAX) {
        return false;
    }
    bank = id / 32u;
    bit = 1u << (id % 32u);
    return ((s->clk_reg[(SL6801_CLK_GATE_ACK_OFF / 4u) + bank] &
             s->clk_reg[(SL6801_CLK_GATE_REQ_OFF / 4u) + bank] & bit) != 0);
}

/*
 * Exported to the sl6801-audio device: the codec block is clocked only
 * while gate 0x25 is enabled (REQ+ACK) and clock id 0x13 is enabled in
 * RCC+0x88 bit0.  The real block reads 0 / ignores writes otherwise
 * (TEST 289d hardware finding).
 */
bool sl6801_audio_clock_enabled(void)
{
    Object *m = qdev_get_machine();

    if (!m || !object_dynamic_cast(m, TYPE_SMARTLINK_SL6801_MACHINE)) {
        return true;
    }
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(m);
    return sl6801_clk_gate_enabled(s, SL6801_GATE_AUDIO) &&
           (s->clk_reg[0x88u / 4] & 1u) != 0;
}

static uint64_t sl6801_clk_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    uint64_t value = 0;

    if (offset < sizeof(s->clk_reg)) {
        uint32_t word = sl6801_clk_word_value(s, (uint32_t)(offset >> 2));
        unsigned shift = (unsigned)(offset & 3) * 8;
        uint32_t mask = (size >= 4) ? 0xffffffffu
                                    : ((1u << (size * 8)) - 1u);
        value = (word >> shift) & mask;
    }
    sl6801_trace_mmio(s, "clk", offset, value, size, false);
    return value;
}

/* CPU1 is held in reset/clock-gated while gate id 0 is low (the stock
 * context-2 start wrapper pulses gate 0).  Model that gate: deasserting it
 * halts a released CPU1, reasserting it lets the release timer wake the
 * core again at the context-2 vector. */
static bool sl6801_cpu1_gate0_enabled(SL6801MachineState *s)
{
    return (s->clk_reg[SL6801_CLK_GATE_ACK_OFF / 4u] &
            s->clk_reg[SL6801_CLK_GATE_REQ_OFF / 4u] & 1u) != 0;
}

static void sl6801_cpu1_gate_update(SL6801MachineState *s)
{
    if (s->cpu1_released && !sl6801_cpu1_gate0_enabled(s)) {
        CPUState *cs = CPU(s->armv7m2.cpu);

        s->cpu1_released = false;
        cs->halted = 1;
        qemu_cpu_kick(cs);
        fprintf(stderr, "sl6801: CPU1 gated off (gate 0 disabled)\n");
    }
}

static void sl6801_clk_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    SL6801MachineState *s = opaque;

    sl6801_trace_mmio(s, "clk", offset, value, size, true);
    if (offset >= sizeof(s->clk_reg)) {
        return;
    }

    uint32_t idx = (uint32_t)(offset >> 2);
    unsigned shift = (unsigned)(offset & 3) * 8;
    uint32_t mask = (size >= 4) ? 0xffffffffu
                                : ((1u << (size * 8)) - 1u);
    uint32_t cur = s->clk_reg[idx];
    uint32_t w = (uint32_t)value & mask;

    if (size >= 4) {
        cur = w;
    } else {
        cur = (cur & ~(mask << shift)) | (w << shift);
    }

    if (idx == 0x40 / 4 || idx == 0x48 / 4) {
        /* CPU/AHB divider busy bit31: update finishes immediately. */
        cur &= ~(1u << 31);
    }
    s->clk_reg[idx] = cur;

    if (idx == SL6801_CLK_GATE_ACK_OFF / 4u ||
        idx == SL6801_CLK_GATE_REQ_OFF / 4u) {
        sl6801_cpu1_gate_update(s);
    }
    sl6801_bt_rf_clock_check(s);
}

static void sl6801_clk_reset(void *opaque)
{
    SL6801MachineState *s = opaque;

    memset(s->clk_reg, 0, sizeof(s->clk_reg));
}

/* ------------------------------------------------------------------ */
/* Bluetooth RF / baseband / IRQ26 model                              */
/* ------------------------------------------------------------------ */

static inline uint32_t sl6801_le32_get(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void sl6801_le32_put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/*
 * 0x4002001c/0x40020020 timestamp engine: writing 1 to 0x1c latches the
 * free-running counter and reads 0 until the capture is complete; 0x20
 * returns the latched 32-bit value.  Stock/ROM timing code uses bits
 * 4..19 as a 16-bit microsecond timestamp, so the counter runs at 16 MHz.
 */
static uint32_t sl6801_bb_timer_ticks(SL6801MachineState *s)
{
    uint64_t ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    return (uint32_t)muldiv64(ns, SL6801_BB_TIMER_HZ, NSEC_PER_SEC);
}

static uint32_t sl6801_bb_raw_word(SL6801MachineState *s, hwaddr reg)
{
    return sl6801_le32_get(s->bb_reg + reg);
}

static void sl6801_bb_set_raw_word(SL6801MachineState *s, hwaddr reg,
                                   uint32_t value)
{
    sl6801_le32_put(s->bb_reg + reg, value);
}

static bool sl6801_bb_trace(void)
{
    return getenv("SL6801_BB_TRACE") != NULL;
}

static void sl6801_bb_update_irq(SL6801MachineState *s)
{
    if (sl6801_bb_trace()) {
        fprintf(stderr, "sl6801-bb: irq flags=%08x ack=%08x\n",
                s->bb_irq_flags, s->bb_irq_ack);
    }
    if (s->bt_irq) {
        qemu_set_irq(s->bt_irq, s->bb_irq_flags != 0);
    }
    if (s->bt_irq2) {
        qemu_set_irq(s->bt_irq2, s->bb_irq_flags != 0);
    }
}

static void sl6801_bb_compare_update(SL6801MachineState *s)
{
    uint32_t ctl, now, us, target, delta;

    if (!s->bb_compare_timer) {
        return;
    }
    timer_del(s->bb_compare_timer);
    ctl = sl6801_bb_raw_word(s, 0x0c);
    if (!(ctl & 0x400u)) {          /* bit10 = baseband compare IRQ enable */
        return;
    }
    now = sl6801_bb_timer_ticks(s);
    us = (now >> 4) & 0xffffu;
    target = sl6801_bb_raw_word(s, 0xe0) & 0xffffu;
    delta = (target - us) & 0xffffu;
    if (delta == 0) {
        delta = 0x10000u;
    }
    timer_mod(s->bb_compare_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (int64_t)delta * 1000);
}

static void sl6801_bb_compare_expire(void *opaque)
{
    SL6801MachineState *s = opaque;
    uint32_t ctl = sl6801_bb_raw_word(s, 0x0c);

    if (!(ctl & 0x400u)) {
        return;
    }
    /* One-shot compare: hardware drops the enable bit on match. */
    sl6801_bb_set_raw_word(s, 0x0c, ctl & ~0x400u);
    s->bb_irq_flags |= 0x400u;      /* IRQ26 flag bit10 */
    if (sl6801_bb_trace()) {
        fprintf(stderr, "sl6801-bb: compare expire target=%04x\n",
                sl6801_bb_raw_word(s, 0xe0) & 0xffffu);
    }
    sl6801_bb_update_irq(s);
}

static void sl6801_bt_ready_expire(void *opaque)
{
    SL6801MachineState *s = opaque;

    /* RF/PLL/clock ready event: stock IRQ26 bit12 path (0x818D7C). */
    s->bb_irq_flags |= 0x1000u;
    if (sl6801_bb_trace()) {
        fprintf(stderr, "sl6801-bb: rf/clock ready event\n");
    }
    sl6801_bb_update_irq(s);
}

static void sl6801_bt_rf_clock_check(SL6801MachineState *s)
{
    bool gate22, root4, e8;

    if (s->rf_clock_ready || !s->bt_baseband_inited) {
        return;
    }
    gate22 = sl6801_clk_gate_enabled(s, 0x22u);
    root4 = (s->clk_reg[0x30u / 4u] & 0x10u) != 0;
    e8 = (s->clk_reg[0xe8u / 4u] & 1u) != 0;
    if (!(gate22 && root4 && e8)) {
        return;
    }
    s->rf_clock_ready = true;
    if (s->bt_ready_timer) {
        /* Leave time for bt_baseband_init() to install/enable IRQ26. */
        timer_mod(s->bt_ready_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000ULL);
    }
}

/*
 * Effective value of a baseband register word.  Most of the 64 KiB window
 * is plain state RAM; the small control block at 0x40020000 has hardware
 * side effects/status bits described in the comments.
 */
static uint32_t sl6801_bb_word(SL6801MachineState *s, hwaddr reg)
{
    reg &= ~3u;
    if (reg >= SL6801_BB_SIZE) {
        return 0;
    }
    switch (reg) {
    case 0x000: /* 0x40020000: bits 29/31 are self-clearing reset/clock commands */
        return sl6801_bb_raw_word(s, reg) & ~0xA0000000u;
    case 0x010: /* 0x40020010: pending IRQ26 event flags */
        return s->bb_irq_flags;
    case 0x01c: /* 0x4002001c: capture busy/command, completes immediately */
        return 0;
    case 0x020: /* 0x40020020: latched timestamp counter */
        return s->bb_timer_latch_valid ? s->bb_timer_latch
                                       : sl6801_bb_timer_ticks(s);
    case 0x030: /* 0x40020030: bit3 capture busy, bit31 busy/done clear */
        return sl6801_bb_raw_word(s, reg) & ~0x80000008u;
    default:
        return sl6801_bb_raw_word(s, reg);
    }
}

static void sl6801_bb_write_word(SL6801MachineState *s, hwaddr reg,
                                 uint32_t value)
{
    switch (reg) {
    case 0x000:
        sl6801_bb_set_raw_word(s, reg, value & ~0xA0000000u);
        break;
    case 0x00c: /* IRQ mask/enable, bit10 = baseband compare timer */
        sl6801_bb_set_raw_word(s, reg, value);
        sl6801_bb_compare_update(s);
        break;
    case 0x010: /* pending flags are read-only hardware state */
        break;
    case 0x018: /* write-one-to-clear ack/mode for 0x40020010 bits */
        s->bb_irq_ack = value;
        sl6801_le32_put(s->bb_reg + reg, value);
        s->bb_irq_flags &= ~value;
        if (sl6801_bb_trace()) {
            fprintf(stderr, "sl6801-bb: ack write=%08x -> flags=%08x\n",
                    value, s->bb_irq_flags);
        }
        sl6801_bb_update_irq(s);
        break;
    case 0x01c: /* write 1 latches the timestamp counter */
        s->bb_timer_latch = sl6801_bb_timer_ticks(s);
        s->bb_timer_latch_valid = true;
        break;
    case 0x020: /* timestamp read-only */
        break;
    case 0x02c:
    case 0x080:
        sl6801_le32_put(s->bb_reg + reg, value);
        s->bt_baseband_inited = true;
        sl6801_bt_rf_clock_check(s);
        break;
    case 0x030:
        sl6801_le32_put(s->bb_reg + reg, value & ~0x80000008u);
        if (sl6801_bb_trace()) {
            fprintf(stderr, "sl6801-bb: status write=%08x -> %08x\n",
                    value, value & ~0x80000008u);
        }
        break;
    case 0x0e0: /* baseband compare target (16-bit microseconds) */
        sl6801_le32_put(s->bb_reg + reg, value);
        sl6801_bb_compare_update(s);
        break;
    default:
        sl6801_le32_put(s->bb_reg + reg, value);
        break;
    }
}

static void sl6801_bb_reset(void *opaque)
{
    SL6801MachineState *s = opaque;

    memset(s->rf0_reg, 0, sizeof(s->rf0_reg));
    memset(s->rf1_reg, 0, sizeof(s->rf1_reg));
    memset(s->bb_reg, 0, sizeof(s->bb_reg));
    memset(s->bbr_ram, 0, sizeof(s->bbr_ram));
    s->bb_irq_flags = 0;
    s->bb_irq_ack = 0;
    s->bb_timer_latch = 0;
    s->bb_timer_latch_valid = false;
    s->rf_clock_ready = false;
    s->bt_baseband_inited = false;
    if (s->bb_compare_timer) {
        timer_del(s->bb_compare_timer);
    }
    if (s->bt_ready_timer) {
        timer_del(s->bt_ready_timer);
    }
    if (s->bt_irq) {
        qemu_set_irq(s->bt_irq, 0);
    }
    if (s->bt_irq2) {
        qemu_set_irq(s->bt_irq2, 0);
    }
}

static uint32_t sl6801_rf_word(SL6801MachineState *s, bool bank1, hwaddr reg)
{
    uint8_t *mem = bank1 ? s->rf1_reg : s->rf0_reg;
    uint32_t w = sl6801_le32_get(mem + reg);

    if (bank1) {
        switch (reg) {
        case 0x004: /* 0x40011004 bit16: command/status self-clears */
            w &= ~0x00010000u;
            break;
        case 0x010: /* 0x40011010 bit31: capture busy, clears when done */
            w &= ~0x80000000u;
            break;
        case 0x020: /* 0x40011020 bit31: measurement busy, clears */
            w &= ~0x80000000u;
            break;
        case 0x080: /* 0x40011080 bit16: command/status self-clears */
            w &= ~0x00010000u;
            break;
        case 0x0ac: /* 0x400110ac bit8: command/status self-clears */
            w &= ~0x00000100u;
            break;
        case 0x0c0: /* 0x400110c0 bit8: command/status self-clears */
            w &= ~0x00000100u;
            break;
        default:
            break;
        }
    }
    return w;
}

static uint64_t sl6801_rf_read_common(SL6801MachineState *s, bool bank1,
                                      hwaddr offset, unsigned size)
{
    uint64_t value = 0;
    hwaddr reg = ~(hwaddr)0;
    uint32_t word = 0;

    if (offset >= SL6801_RF_SIZE) {
        return 0;
    }
    for (unsigned i = 0; i < size; i++) {
        hwaddr o = offset + i;
        if (o >= SL6801_RF_SIZE) {
            break;
        }
        if ((o & ~3u) != reg) {
            reg = o & ~3u;
            word = sl6801_rf_word(s, bank1, reg);
        }
        value |= (uint64_t)((word >> ((o & 3u) * 8u)) & 0xffu) << (8u * i);
    }
    return value;
}

static void sl6801_rf_write_common(SL6801MachineState *s, bool bank1,
                                   hwaddr offset, uint64_t value,
                                   unsigned size)
{
    uint8_t *mem = bank1 ? s->rf1_reg : s->rf0_reg;

    if (offset >= SL6801_RF_SIZE) {
        return;
    }
    for (unsigned i = 0; i < size; i++) {
        hwaddr o = offset + i;
        uint32_t w, mask;
        unsigned shift;

        if (o >= SL6801_RF_SIZE) {
            break;
        }
        shift = (unsigned)(o & 3u) * 8u;
        w = sl6801_le32_get(mem + (o & ~3u));
        mask = 0xffu << shift;
        w = (w & ~mask) |
            ((((uint32_t)value >> (8u * i)) & 0xffu) << shift);
        if (bank1) {
            switch (o & ~3u) {
            case 0x004:
                w &= ~0x00010000u;
                break;
            case 0x010:
                w &= ~0x80000000u;
                break;
            case 0x020:
                w &= ~0x80000000u;
                break;
            case 0x080:
                w &= ~0x00010000u;
                break;
            case 0x0ac:
                w &= ~0x00000100u;
                break;
            case 0x0c0:
                w &= ~0x00000100u;
                break;
            default:
                break;
            }
        }
        sl6801_le32_put(mem + (o & ~3u), w);
    }
    if (bank1) {
        sl6801_bt_rf_clock_check(s);
    }
}

static uint64_t sl6801_rf0_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    uint64_t v = sl6801_rf_read_common(s, false, offset, size);

    sl6801_trace_mmio(s, "rf0", offset, v, size, false);
    return v;
}

static void sl6801_rf0_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    SL6801MachineState *s = opaque;

    sl6801_trace_mmio(s, "rf0", offset, value, size, true);
    sl6801_rf_write_common(s, false, offset, value, size);
}

static uint64_t sl6801_rf1_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    uint64_t v = sl6801_rf_read_common(s, true, offset, size);

    sl6801_trace_mmio(s, "rf1", offset, v, size, false);
    return v;
}

static void sl6801_rf1_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    SL6801MachineState *s = opaque;

    sl6801_trace_mmio(s, "rf1", offset, value, size, true);
    sl6801_rf_write_common(s, true, offset, value, size);
}

static const MemoryRegionOps sl6801_rf0_ops = {
    .read = sl6801_rf0_read,
    .write = sl6801_rf0_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static const MemoryRegionOps sl6801_rf1_ops = {
    .read = sl6801_rf1_read,
    .write = sl6801_rf1_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static uint64_t sl6801_bb_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    uint64_t value = 0;
    hwaddr reg = ~(hwaddr)0;
    uint32_t word = 0;

    if (offset < SL6801_BB_SIZE) {
        for (unsigned i = 0; i < size; i++) {
            hwaddr o = offset + i;
            if (o >= SL6801_BB_SIZE) {
                break;
            }
            if ((o & ~3u) != reg) {
                reg = o & ~3u;
                word = sl6801_bb_word(s, reg);
            }
            value |= (uint64_t)((word >> ((o & 3u) * 8u)) & 0xffu) <<
                     (8u * i);
        }
    }
    sl6801_trace_mmio(s, "bb", offset, value, size, false);
    return value;
}

static void sl6801_bb_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    SL6801MachineState *s = opaque;
    hwaddr pos = offset;
    unsigned remaining = size;
    unsigned bitpos = 0;

    sl6801_trace_mmio(s, "bb", offset, value, size, true);
    while (remaining > 0 && pos < SL6801_BB_SIZE) {
        hwaddr reg = pos & ~3u;
        unsigned inword = (unsigned)(pos - reg);
        unsigned n = MIN(remaining, 4u - inword);
        uint32_t w = sl6801_le32_get(s->bb_reg + reg);

        for (unsigned j = 0; j < n; j++) {
            unsigned shift = (inword + j) * 8u;
            uint8_t b = (uint8_t)(value >> (bitpos + 8u * j));
            w = (w & ~(0xffu << shift)) | ((uint32_t)b << shift);
        }
        sl6801_bb_write_word(s, reg, w);
        pos += n;
        bitpos += 8u * n;
        remaining -= n;
    }
}

static const MemoryRegionOps sl6801_bb_ops = {
    .read = sl6801_bb_read,
    .write = sl6801_bb_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static uint64_t sl6801_bbr_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    uint64_t value = 0;

    if (offset < SL6801_BBR_SIZE) {
        for (unsigned i = 0; i < size; i++) {
            if (offset + i >= SL6801_BBR_SIZE) {
                break;
            }
            value |= (uint64_t)s->bbr_ram[offset + i] << (8u * i);
        }
    }
    sl6801_trace_mmio(s, "bbr", offset, value, size, false);
    return value;
}

static void sl6801_bbr_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    SL6801MachineState *s = opaque;

    sl6801_trace_mmio(s, "bbr", offset, value, size, true);
    for (unsigned i = 0; i < size; i++) {
        if (offset + i >= SL6801_BBR_SIZE) {
            break;
        }
        s->bbr_ram[offset + i] = (uint8_t)(value >> (8u * i));
    }
}

static const MemoryRegionOps sl6801_bbr_ops = {
    .read = sl6801_bbr_read,
    .write = sl6801_bbr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static uint64_t sl6801_timer_read(void *opaque, hwaddr offset, unsigned size)
{
    uint64_t ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t cycles = muldiv64(ns, SL6801_SYSCLK_HZ, NSEC_PER_SEC);

    switch (offset) {
    case 0x04: /* low half: changes with time */
        return (uint32_t)cycles;
    case 0x08: /* high half: stable during a 32-bit read */
        return (uint32_t)(cycles >> 32);
    default:
        return 0;
    }
}

static void sl6801_timer_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    SL6801MachineState *s = opaque;
    sl6801_trace_mmio(s, "timer", offset, value, size, true);
}

static uint64_t sl6801_all_ones_read(void *opaque, hwaddr offset,
                                      unsigned size)
{
    SL6801MachineState *s = opaque;

    sl6801_trace_mmio(s, "ones", offset, 0xFFFFFFFF, size, false);
    return 0xFFFFFFFF;
}

static void sl6801_all_ones_write(void *opaque, hwaddr offset,
                                  uint64_t value, unsigned size)
{
    SL6801MachineState *s = opaque;

    sl6801_trace_mmio(s, "ones", offset, value, size, true);
}

static const MemoryRegionOps sl6801_all_ones_ops = {
    .read = sl6801_all_ones_read,
    .write = sl6801_all_ones_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/*
 * GPIO block 0x40081000: four ports, 0x40 bytes apart.
 *   +0x00 mux (4 bits/pin), +0x14 direction (2 bits/pin),
 *   +0x24/+0x2c drive A/B, +0x34 set, +0x38 clear.
 * The real chip has no readable output-latch register in this window; for
 * emulator debugging we expose it at port+0x3c and through the gpio-out*
 * QOM properties.  The rest of the 0x40081000 page keeps the old
 * all-ones stub behaviour for the SPI/LCD paths that share the block.
 */
/*
 * Floating pad level for a port.  The stock ROM pin helper loads the board
 * descriptor's drive/pull field into DRIVE_A/DRIVE_B (+0x24/+0x2c).  Mode
 * 0xB (used to scan active-low keys) programs both fields to 2 and needs a
 * high idle level, while mode 0x5 (active-high keys) programs 1/3 and needs
 * a low idle level.  A driven output reads back its latch; everything else
 * defaults low.
 */
static uint32_t sl6801_gpio_float_level(SL6801MachineState *s, unsigned port)
{
    uint32_t dir_lo = s->gpio_reg[(port * 0x40u + 0x14u) >> 2];
    uint32_t dir_hi = s->gpio_reg[(port * 0x40u + 0x18u) >> 2];
    uint32_t drv_a = s->gpio_reg[(port * 0x40u + 0x24u) >> 2];
    uint32_t drv_b = s->gpio_reg[(port * 0x40u + 0x2cu) >> 2];
    uint32_t level = 0;
    unsigned pin;

    for (pin = 0; pin < 32; pin++) {
        uint32_t dir = ((pin < 16 ? dir_lo : dir_hi) >>
                        (2u * (pin & 15u))) & 3u;
        uint32_t a = (drv_a >> (2u * pin)) & 3u;
        uint32_t b = (drv_b >> (2u * pin)) & 3u;
        bool high;

        if (dir != 0) {
            high = ((s->gpio_out[port] >> pin) & 1u) != 0;
        } else {
            high = (a == 2u && b == 2u);
        }
        if (high) {
            level |= 1u << pin;
        }
    }
    return level;
}

static uint64_t sl6801_gpio_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    uint64_t value;

    if (offset < 0x100u) {
        unsigned port = offset >> 6;
        unsigned reg = offset & 0x3fu;

        if (reg == 0x3cu) {
            value = s->gpio_out[port];
        } else if (reg == 0x10u) {
            uint32_t mask = s->gpio_in_mask[port];
            uint32_t pull = sl6801_gpio_float_level(s, port);

            value = (s->gpio_in_value[port] & mask) | (pull & ~mask);
        } else {
            value = s->gpio_reg[offset >> 2];
        }
    } else {
        value = 0xffffffffu;
    }
    sl6801_trace_mmio(s, "gpio", offset, value, size, false);
    return value;
}

static void sl6801_gpio_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    SL6801MachineState *s = opaque;

    if (offset < sizeof(s->gpio_reg)) {
        s->gpio_reg[offset >> 2] = (uint32_t)value;
    }
    if (offset < 0x100u) {
        unsigned port = offset >> 6;
        unsigned reg = offset & 0x3fu;

        if (reg == 0x34u) {
            s->gpio_out[port] |= (uint32_t)value;
        } else if (reg == 0x38u) {
            s->gpio_out[port] &= ~(uint32_t)value;
        } else if (reg == 0x10u) {
            /* Direct input-register write overrides every floating pad. */
            s->gpio_in_value[port] = (uint32_t)value;
            s->gpio_in_mask[port] = 0xffffffffu;
        }
        if (s->gpio_trace) {
            fprintf(stderr,
                    "sl6801-gpio W off=%03" PRIx64 " val=%08" PRIx64
                    " out=%08x/%08x/%08x/%08x pc=%08x\n",
                    (uint64_t)offset, value, s->gpio_out[0], s->gpio_out[1],
                    s->gpio_out[2], s->gpio_out[3], sl6801_guest_pc());
        }
    }
    sl6801_trace_mmio(s, "gpio", offset, value, size, true);
}

static const MemoryRegionOps sl6801_gpio_ops = {
    .read = sl6801_gpio_read,
    .write = sl6801_gpio_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/*
 * 0x40092000: low-level audio DMA/engine (docs/audio.md 2.3).
 *
 * The firmware programs this block from FUN_00d7fddc / FUN_00d7fdb4 and
 * polls bit31 of +0x10 as a "busy" flag.  The old all-ones stub made
 * that bit stay set forever, so every low-level audio start waited for
 * its timeout (~20 s) before falling back.  Keep the written values for
 * read-back, but never report busy.
 */
static uint64_t sl6801_io_dma_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    uint32_t v = 0;

    if ((offset & 3) == 0 && offset + 4 <= 0x1000) {
        v = s->io_dma_reg[offset >> 2];
    }
    if (offset == 0x10 || offset == 0x14 || offset == 0x00) {
        v &= 0x7fffffffu;
    }
    sl6801_trace_mmio(s, "audiodma", offset, v, size, false);
    return v;
}

static void sl6801_io_dma_write(void *opaque, hwaddr offset,
                                uint64_t value, unsigned size)
{
    SL6801MachineState *s = opaque;

    sl6801_trace_mmio(s, "audiodma", offset, value, size, true);
    if ((offset & 3) == 0 && offset + 4 <= 0x1000) {
        s->io_dma_reg[offset >> 2] = (uint32_t)value;
    }
}

static const MemoryRegionOps sl6801_io_dma_ops = {
    .read = sl6801_io_dma_read,
    .write = sl6801_io_dma_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static const MemoryRegionOps sl6801_timer_ops = {
    .read = sl6801_timer_read,
    .write = sl6801_timer_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/*
 * Four-channel hardware timer at 0x40082000, stride 0x20.
 * Reversed from the stock /dev/timer driver (0xD7FAA4/0xD7FC60/0xD7FCB0):
 *   +0x00  control: bit0 = enable (periodic)
 *   +0x04  irq status: bit0 = pending; write clears it
 *   +0x10  start/status: bit0 = arm, bit28 = busy (always 0 here)
 *   +0x14  limit in timer ticks (24 kHz -> 24 ticks = 1 ms)
 * Channels 0..3 raise NVIC IRQ 8..11; the timer ISR is 0x81683C.
 */
#define SL6801_TIMER_BASE   0x40082000
#define SL6801_TIMER_CHANS  4
#define SL6801_TIMER_TICK_HZ 3000000
/* Slow source selected when start bits 4:5 are clear (24 kHz / 1 ms). */
#define SL6801_TIMER_SLOW_HZ 24000

static void sl6801_timer_arm(SL6801TimerCh *tc)
{
    SL6801MachineState *s = tc->s;
    int ch = tc->ch;
    uint32_t limit = s->tmr_reg[ch][5]; /* +0x14 */
    uint32_t start = s->tmr_reg[ch][4]; /* +0x10 */
    uint32_t tick_hz = (start & 0x30) ? SL6801_TIMER_TICK_HZ
                                      : SL6801_TIMER_SLOW_HZ;
    int64_t ns;

    if (limit == 0) {
        limit = 1;
    }
    ns = (int64_t)limit * NSEC_PER_SEC / tick_hz;
    if (ns < 1000) {
        ns = 1000;
    }
    timer_mod(s->tmr[ch], qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
}

static void sl6801_timer_expire(void *opaque)
{
    SL6801TimerCh *tc = opaque;
    SL6801MachineState *s = tc->s;
    int ch = tc->ch;

    s->tmr_reg[ch][1] |= 1; /* +0x04: pending */
    qemu_set_irq(s->tmr_irq[ch], 1);
    if (s->tmr_reg[ch][0] & 1) {
        sl6801_timer_arm(tc); /* periodic while enabled */
    }
}

static void sl6801_timer_disarm(SL6801MachineState *s, int ch)
{
    timer_del(s->tmr[ch]);
    s->tmr_reg[ch][1] = 0;
    qemu_set_irq(s->tmr_irq[ch], 0);
}

static uint64_t sl6801_timer4_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    unsigned ch = offset / 0x20;
    unsigned reg = (offset % 0x20) / 4;

    if (ch >= SL6801_TIMER_CHANS || reg >= 8) {
        return 0;
    }
    if (reg == 4) {
        /* +0x10: never report busy, let the driver's start poll exit */
        return s->tmr_reg[ch][reg] & ~0x10000000u;
    }
    return s->tmr_reg[ch][reg];
}

static void sl6801_timer4_write(void *opaque, hwaddr offset, uint64_t value,
                                unsigned size)
{
    SL6801MachineState *s = opaque;
    unsigned ch = offset / 0x20;
    unsigned reg = (offset % 0x20) / 4;
    SL6801TimerCh *tc;

    if (ch >= SL6801_TIMER_CHANS || reg >= 8) {
        return;
    }
    tc = &s->tmr_ch[ch];

    if (reg == 1) {
        /* +0x04: IRQ acknowledge / clear */
        s->tmr_reg[ch][1] = 0;
        qemu_set_irq(s->tmr_irq[ch], 0);
        return;
    }
    s->tmr_reg[ch][reg] = (uint32_t)value;
    if (reg == 4) {
        if (value & 1) {
            sl6801_timer_arm(tc);
        } else {
            sl6801_timer_disarm(s, ch);
        }
    } else if (reg == 0 && !(value & 1)) {
        sl6801_timer_disarm(s, ch);
    }
}

static const MemoryRegionOps sl6801_timer4_ops = {
    .read = sl6801_timer4_read,
    .write = sl6801_timer4_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/*
 * 10-channel 12-bit key ADC at 0x40096000 (/dev/kadc_ch0..9).
 * Reversed from 0xD7F094/0xD7F0EC and 0x8150F0:
 *   +0x00, +0x04, +0x0C, +0x10, +0x18  control/config (read-modify-write)
 *   +0x20 + ch*0x10                    channel config
 *   +0x24 + ch*0x10                    channel result (12 bits)
 * The driver reads results directly, without a ready-bit poll.
 * 0x0FFF is above every threshold in the key table (max 0x0FE0), so it
 * means "no key pressed" and the scan loop keeps running.
 */
static uint64_t sl6801_kadc_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    unsigned idx = offset / 4;
    bool clocked = sl6801_clk_gate_enabled(s, SL6801_GATE_KADC);

    if (offset >= 0x24 && offset <= 0xB4 && (offset & 0xF) == 4) {
        unsigned ch = (offset - 0x24) / 0x10;
        uint64_t value = 0;

        if (clocked && ch < SL6801_KADC_CHANNELS) {
            value = s->kadc_raw[ch] & 0xFFF;
        }
        sl6801_trace_mmio(s, "kadc_result", offset, value, size, false);
        return value;
    }
    if (offset < 0x100 && (offset & 3) == 0) {
        return clocked ? s->kadc_reg[idx] : 0;
    }
    return 0;
}

static void sl6801_kadc_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    SL6801MachineState *s = opaque;
    unsigned idx = offset / 4;

    /* The KADC block ignores bus writes while its clock gate (0x54) is off. */
    if (!sl6801_clk_gate_enabled(s, SL6801_GATE_KADC)) {
        return;
    }
    if (offset < 0x100 && (offset & 3) == 0) {
        s->kadc_reg[idx] = (uint32_t)value;
    }
}

static const MemoryRegionOps sl6801_kadc_ops = {
    .read = sl6801_kadc_read,
    .write = sl6801_kadc_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/*
 * Card-detect is a level on the key ladder, not a physical button.  The
 * FIRM unmounts the card (HAL_sd_disk_deinit) as soon as channel 1 returns
 * to idle, and the file manager then reports "No Memory Device Detected"
 * even though the FAT mount succeeded.  Keep the level asserted for the
 * whole session; the key scanner ignores repeats for this detect entry.
 */
static void sl6801_sd_detect_hold(void *opaque)
{
    SL6801MachineState *s = opaque;

    if (!s->kadc_raw_user[1]) {
        s->kadc_raw[1] = SL6801_KADC_SD_DETECT;
    }
}

static uint64_t sl6801_console_read(void *opaque, hwaddr offset,
                                    unsigned size)
{
    /* 0x264 waits for bit 5 in [base+8]. */
    if (offset == 0x08) {
        return 0xFFFFFFFF;
    }
    return 0;
}

static void sl6801_console_write(void *opaque, hwaddr offset,
                                 uint64_t value, unsigned size)
{
    if (offset == 0x00) {
        char c = (char)(value & 0xff);
        fputc(c, stderr);
        if (c == '\n') {
            fflush(stderr);
        }
    }
}

static bool sl6801_rtc_localtime(SL6801MachineState *s, struct tm *tmv)
{
    time_t now;

    if (s->rtc_override) {
        int64_t elapsed_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) -
                             s->rtc_base_ns;
        now = (time_t)s->rtc_epoch + (time_t)(elapsed_ns / NSEC_PER_SEC);
    } else {
        now = time(NULL);
    }
    return localtime_r(&now, tmv) != NULL;
}

/* ------------------------------------------------------------------ */
/* PWM / display backlight (0x40084000, channel 3 at 0x40084080)       */
/* ------------------------------------------------------------------ */

static uint32_t sl6801_pwm_reg_read(SL6801MachineState *s, hwaddr offset)
{
    if (offset + 4 > SL6801_PWM_SIZE) {
        return 0;
    }
    return s->pwm_reg[offset >> 2];
}

static void sl6801_pwm_reg_write(SL6801MachineState *s, hwaddr offset,
                                 uint32_t value)
{
    if (offset + 4 > SL6801_PWM_SIZE) {
        return;
    }
    s->pwm_reg[offset >> 2] = value;
}

/*
 * Derive the visible backlight state from the channel-3 registers.
 * +0x04 holds (period << 16) | duty; +0x00 bit4 is the channel enable
 * written by the stock HAL (HAL 0xC483FC).  backlight_global_seen keeps
 * the initial power-on duty write (which may precede the enable write)
 * from being treated as disabled.
 */
static void sl6801_backlight_refresh(SL6801MachineState *s)
{
    hwaddr ch = SL6801_PWM_CH3_BASE;
    uint32_t dutyreg = sl6801_pwm_reg_read(s, ch + SL6801_PWM_CH3_DUTY);
    uint32_t compare = dutyreg & 0xFFFF;
    uint32_t period = dutyreg >> 16;
    uint32_t level = 0;
    bool enabled = true;
    bool was_on = s->backlight_on;

    if (period != 0) {
        level = (compare * 100u + period / 2u) / period;
        if (level > 100) {
            level = 100;
        }
    } else if (compare != 0) {
        /* Raw/free-running duty: preserve a sane non-zero indication. */
        level = SL6801_BACKLIGHT_DEFAULT;
    }

    if (s->backlight_global_seen) {
        enabled = (sl6801_pwm_reg_read(s, ch + SL6801_PWM_CH3_CTRL) & 0x10) != 0;
    }

    s->backlight_level = level;
    s->backlight_on = enabled && level > 0;
    if (was_on && !s->backlight_on) {
        s->sleeping = true;
    } else if (!was_on && s->backlight_on) {
        s->sleeping = false;
    }
}

/* Program the channel-3 registers from the QOM/GUI level. */
static void sl6801_backlight_program(SL6801MachineState *s, bool on)
{
    hwaddr ch = SL6801_PWM_CH3_BASE;
    uint32_t duty = on ? s->backlight_level * SL6801_PWM_BL_DUTY_STEP : 0;
    bool was_on = s->backlight_on;

    sl6801_pwm_reg_write(s, ch + SL6801_PWM_CH3_DUTY,
                         (SL6801_PWM_BL_PERIOD << 16) | (duty & 0xFFFF));
    if (on) {
        sl6801_pwm_reg_write(s, ch + SL6801_PWM_CH3_CTRL,
                             sl6801_pwm_reg_read(s, ch + SL6801_PWM_CH3_CTRL) |
                             0x10);
        sl6801_pwm_reg_write(s, ch + SL6801_PWM_CH3_START,
                             sl6801_pwm_reg_read(s, ch + SL6801_PWM_CH3_START) |
                             1);
        s->backlight_global_seen = true;
    }
    s->backlight_on = on && s->backlight_level > 0;
    if (was_on && !s->backlight_on) {
        s->sleeping = true;
    } else if (!was_on && s->backlight_on) {
        s->sleeping = false;
    }
}

static uint64_t sl6801_pwm_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    uint32_t word = 0;
    uint64_t value;
    unsigned shift = (offset & 3) * 8;

    if (sl6801_clk_gate_enabled(s, SL6801_GATE_PWM)) {
        word = sl6801_pwm_reg_read(s, offset & ~3u);
    }
    switch (size) {
    case 1:
        value = (word >> shift) & 0xFF;
        break;
    case 2:
        value = (word >> shift) & 0xFFFF;
        break;
    default:
        value = word;
        break;
    }
    sl6801_trace_mmio(s, "pwm", offset, value, size, false);
    return value;
}

static void sl6801_pwm_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    SL6801MachineState *s = opaque;
    uint32_t word;
    unsigned shift = (offset & 3) * 8;
    uint32_t mask;

    sl6801_trace_mmio(s, "pwm", offset, value, size, true);
    if (!sl6801_clk_gate_enabled(s, SL6801_GATE_PWM)) {
        return;
    }
    word = sl6801_pwm_reg_read(s, offset & ~3u);
    switch (size) {
    case 1:
        mask = 0xFFu << shift;
        word = (word & ~mask) | ((uint32_t)value << shift);
        break;
    case 2:
        mask = 0xFFFFu << shift;
        word = (word & ~mask) | ((uint32_t)value << shift);
        break;
    default:
        word = (uint32_t)value;
        break;
    }
    sl6801_pwm_reg_write(s, offset & ~3u, word);

    if (offset < SL6801_PWM_CH3_BASE + 0x20) {
        hwaddr ch = SL6801_PWM_CH3_BASE;

        if (offset >= ch + SL6801_PWM_CH3_CTRL &&
            offset < ch + SL6801_PWM_CH3_CTRL + 4) {
            s->backlight_global_seen = true;
        }
        sl6801_backlight_refresh(s);
    }
}

static const MemoryRegionOps sl6801_pwm_ops = {
    .read = sl6801_pwm_read,
    .write = sl6801_pwm_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static uint64_t sl6801_cpld_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    uint64_t val = 0;

    if (offset == 0x98) {
        if (s->cpld98_busy > 0) {
            s->cpld98_busy--;
            if (s->cpld98_busy == 0) {
                s->cpld98_applied = s->cpld98_pending;
            }
        }
        val = s->cpld98_applied & ~(0x02000000u | 0x20000000u | 0x80000000u);
        if (s->cpld98_applied & 0x00010000u) {
            val |= 0x02000000u;          /* bit25: response to bit16 */
        }
        if (s->cpld98_applied & 0x00080000u) {
            val |= 0x20000000u;          /* bit29: response to bit19 */
        }
        if (s->cpld98_busy > 0) {
            val |= 0x80000000u;          /* bit31: operation still busy */
        }
        if (s->jack_present) {
            val |= SL6801_CPLD_JACK_PRESENT;
        }
        sl6801_trace_mmio(s, "cpld", offset, val, size, false);
        return val;
    }
    if (offset == 0xD0) {
        /* Reset/power-down handshake: bit1 reports "reset asserted". */
        val = s->cpld_d0;
    } else if (offset == 0x84) {
        /* Clock frequency in kHz (24 MHz crystal). */
        val = 24000;
    } else if (offset == 0x04 || offset == 0x08) {
        /*
         * RTC date/time registers.  The firmware's /dev/rtc read op
         * (0x80D4E4) loads *(0x81AAF8) == 0x40085000 and decodes:
         *   +0x04: [22:16] year (2-digit), [11:8] month, [4:0] day
         *   +0x08: [26:24] weekday, [20:16] hour, [13:8] minute, [5:0] second
         * Feeding the host wall clock here makes the stock UI show real time.
         */
        struct tm tmv;

        if (sl6801_rtc_localtime(s, &tmv)) {
            if (offset == 0x04) {
                unsigned year = (unsigned)(tmv.tm_year + 1900) % 100;
                unsigned mon = (unsigned)(tmv.tm_mon + 1);
                unsigned day = (unsigned)tmv.tm_mday;

                val = ((uint64_t)(year & 0x7f) << 16) |
                      ((uint64_t)(mon & 0xf) << 8) |
                      (uint64_t)(day & 0x1f);
            } else {
                val = ((uint64_t)(tmv.tm_wday & 0x7) << 24) |
                      ((uint64_t)(tmv.tm_hour & 0x1f) << 16) |
                      ((uint64_t)(tmv.tm_min & 0x3f) << 8) |
                      (uint64_t)(tmv.tm_sec & 0x3f);
            }
        }
    } else if (offset == 0x2C) {
        val = s->rtc_status;
    } else if (offset == 0x10) {
        val = s->rtc_alarm0;
    } else if (offset == 0x18) {
        /* bit31 is the ALARM0 busy flag; never assert it. */
        val = s->rtc_alarm0_en & ~0x80000000u;
    } else if (offset == 0x20) {
        val = s->rtc_alarm1;
    } else if (offset == 0x24) {
        val = s->rtc_alarm1_m;
    } else if (offset == 0x30) {
        val = s->rtc_mask30;
    } else if (offset == 0x34) {
        val = s->rtc_ack34;
    } else if (offset == 0x100 || offset == 0x104) {
        /* Bridge control / PMU command status: bit 31 clears when done. */
        val = 0;
    } else if (offset == 0x10C) {
        /*
         * PMU register read.  The firmware selects the register through
         * +0x104 and reads the 8-bit result here.  See docs/pmu.md for the
         * register map used by the stock PMU driver.
         */
        val = s->pmu_reg[s->pmu_reg_addr & 0xFF] & 0xFF;
    } else if (offset == 0x110) {
        val = 0;
    } else if (offset < sizeof(s->cpld_regs)) {
        val = s->cpld_regs[offset / 4] >> ((offset & 3u) * 8u);
    }
    sl6801_trace_mmio(s, "cpld", offset, val, size, false);
    return val;
}

static void sl6801_cpld_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    SL6801MachineState *s = opaque;

    sl6801_trace_mmio(s, "cpld", offset, value, size, true);
    if (offset == 0x98) {
        /*
         * Command/status register.  Mask the read-only status bits; keep
         * the voltage-select fields and the two handshake request bits
         * (16 = core LDO, 19 = rail switch).  Changing a request bit starts
         * a short busy period; the matching read-only status bit (25/29)
         * appears only after the request has been accepted.  Low-bit writes
         * (voltage select) update immediately and do not touch the status.
         */
        uint32_t newval = (uint32_t)value &
                          ~(0x02000000u | 0x20000000u | 0x80000000u);
        uint32_t changed = (s->cpld98_ctrl ^ newval) &
                           (0x00010000u | 0x00080000u);
        s->cpld98_ctrl = newval;
        if (changed) {
            s->cpld98_pending = newval;
            s->cpld98_busy = 2;
        } else {
            s->cpld98_applied = newval;
        }
    } else if (offset == 0xD0) {
        /*
         * Reset/power-down handshake.  The guest writes 0x8, polls
         * bit1 until set, then ORs 0x4 and polls bit1 until clear.
         * Latch the ack in the register: bit1 stays set while the
         * "assert" value is present and clears on the release write.
         */
        if (value & 0x4) {
            s->cpld_d0 = 0;
        } else if (value & 0x8) {
            s->cpld_d0 = ((uint32_t)value & ~0x2u) | 0x2u;
        } else {
            s->cpld_d0 = (uint32_t)value;
        }
    } else if (offset == 0x104) {
        /*
         * PMU command register.  Bit 30 selects a real command, bits 15:8
         * carry the PMU register number and bit 0 distinguishes read
         * (0x...61) from write (0x...60):
         *
         *   read:  0x40000061 | reg << 8, then 0x80000000 to start
         *   write: value -> +0x108, then 0x40000060 | reg << 8
         *
         * The 0x80000000 "start" write must not clobber the selected
         * register (otherwise battery reg 0x2E is lost and the firmware
         * reads a stale/zero value).
         */
        if (value & 0x40000000) {
            s->pmu_reg_addr = (value >> 8) & 0xFF;
            if (!(value & 1)) {
                /*
                 * The PMU event registers 0x30/0x31/0x4a are cleared by
                 * writing back the bits that were just read (W1C).  The
                 * stock bottom half at 0xD67028 does exactly that.
                 */
                if (s->pmu_reg_addr == 0x30 ||
                    s->pmu_reg_addr == 0x31 ||
                    s->pmu_reg_addr == 0x4A) {
                    s->pmu_reg[s->pmu_reg_addr] &=
                        ~(s->pmu_write_data & 0xFF);
                } else if (s->pmu_reg_addr == 0x19 ||
                           s->pmu_reg_addr == 0x1A ||
                           s->pmu_reg_addr == 0x4B) {
                    /* Interrupt-mask registers: all-ones readback. */
                    s->pmu_reg[s->pmu_reg_addr] |=
                        (s->pmu_write_data & 0xFF);
                } else {
                    s->pmu_reg[s->pmu_reg_addr] =
                        s->pmu_write_data & 0xFF;
                }
            }
        }
    } else if (offset == 0x108) {
        s->pmu_write_data = (uint32_t)value & 0xFF;
    } else if (offset == 0x2C) {
        /*
         * Interrupt status: write-one-to-clear.  The stock dispatcher
         * (0x80D524) writes 1/2/4 here after calling the callback.
         */
        s->rtc_status &= ~(uint32_t)value;
        qemu_set_irq(s->rtc_irq, s->rtc_status != 0);
    } else if (offset == 0x10) {
        s->rtc_alarm0 = (uint32_t)value;
    } else if (offset == 0x18) {
        s->rtc_alarm0_en = (uint32_t)value & ~0x80000000u;
    } else if (offset == 0x20) {
        s->rtc_alarm1 = (uint32_t)value;
    } else if (offset == 0x24) {
        s->rtc_alarm1_m = (uint32_t)value;
    } else if (offset == 0x30) {
        s->rtc_mask30 = (uint32_t)value;
    } else if (offset == 0x34) {
        s->rtc_ack34 = (uint32_t)value;
    }
    if (offset != 0x98 && offset < sizeof(s->cpld_regs)) {
        s->cpld_regs[offset / 4] = (uint32_t)value;
    }
}

static void sl6801_cpld_reset(void *opaque)
{
    SL6801MachineState *s = opaque;

    s->cpld_d0 = 0;
    s->cpld_status = 0;
    memset(s->cpld_regs, 0, sizeof(s->cpld_regs));
    s->cpld98_ctrl = 0;
    s->cpld98_applied = 0;
    s->cpld98_pending = 0;
    s->cpld98_busy = 0;
    s->sleeping = false;
    if (s->wake_fallback_timer) {
        timer_del(s->wake_fallback_timer);
    }
}

/*
 * SPI NOR flash model.
 *
 * The 0x30000000 block is a shared SPI master used both by the LCD panel
 * init (command 0x9F et al.) and by the mask ROM's NOR flash driver.  The
 * flash driver writes a start bit plus a command word to +0x10, with the
 * length-1 in +0x14, the flash offset in +0x18 and the RAM address in
 * +0x1C.  Command words produced by the ROM table have bit 26 set
 * (0x04000000); the LCD panel commands do not.  Use that bit to tell the
 * two users apart.
 *
 * The flash contents live in the XIP RAM region, so a program/erase is a
 * plain memory update there.  When a persistent NV image is configured,
 * the touched 4 KiB sectors are written back to it.
 */
#define SL6801_FLASH_SECTOR_SIZE 0x1000

static void sl6801_flash_nv_flush(SL6801MachineState *s, uint32_t off,
                                  uint32_t len)
{
    uint8_t *base;
    uint32_t start, end, addr;
    bool warned = false;

    if (s->flash_nv_fd < 0) {
        return;
    }
    base = (uint8_t *)memory_region_get_ram_ptr(&s->xip);
    start = off & ~(SL6801_FLASH_SECTOR_SIZE - 1);
    end = (off + len + SL6801_FLASH_SECTOR_SIZE - 1) &
          ~(SL6801_FLASH_SECTOR_SIZE - 1);
    if (end > SL6801_XIP_SIZE) {
        end = SL6801_XIP_SIZE;
    }
    for (addr = start; addr < end; addr += SL6801_FLASH_SECTOR_SIZE) {
        ssize_t w = pwrite(s->flash_nv_fd, base + addr,
                           SL6801_FLASH_SECTOR_SIZE, addr);
        if (w != SL6801_FLASH_SECTOR_SIZE && !warned) {
            warn_report("sl6801: short NV flash write at 0x%x (%zd)",
                        addr, w);
            warned = true;
        }
    }
}

static void sl6801_flash_erase(SL6801MachineState *s, uint32_t off,
                               uint32_t len)
{
    uint8_t *base = (uint8_t *)memory_region_get_ram_ptr(&s->xip);

    if (off >= SL6801_XIP_SIZE) {
        return;
    }
    if (len > SL6801_XIP_SIZE - off) {
        len = SL6801_XIP_SIZE - off;
    }
    memset(base + off, 0xff, len);
    sl6801_flash_nv_flush(s, off, len);
}

static void sl6801_flash_program(SL6801MachineState *s, uint32_t off,
                                 uint32_t ram, uint32_t len)
{
    uint8_t *base = (uint8_t *)memory_region_get_ram_ptr(&s->xip);
    uint8_t buf[256];
    uint32_t start = off;
    uint32_t total;

    if (off >= SL6801_XIP_SIZE) {
        return;
    }
    if (len > SL6801_XIP_SIZE - off) {
        len = SL6801_XIP_SIZE - off;
    }
    total = len;
    while (len) {
        uint32_t chunk = len < sizeof(buf) ? len : sizeof(buf);
        cpu_physical_memory_read(ram, buf, chunk);
        /* NOR programming can only clear bits. */
        for (uint32_t i = 0; i < chunk; i++) {
            base[off + i] &= buf[i];
        }
        off += chunk;
        ram += chunk;
        len -= chunk;
    }
    sl6801_flash_nv_flush(s, start, total);
}

static void sl6801_flash_read(SL6801MachineState *s, uint32_t off,
                              uint32_t ram, uint32_t len)
{
    uint8_t *base = (uint8_t *)memory_region_get_ram_ptr(&s->xip);

    if (off >= SL6801_XIP_SIZE) {
        return;
    }
    if (len > SL6801_XIP_SIZE - off) {
        len = SL6801_XIP_SIZE - off;
    }
    cpu_physical_memory_write(ram, base + off, len);
}

static void sl6801_flash_nv_init(SL6801MachineState *s)
{
    struct stat st;
    uint8_t *base;
    int fd;

    s->flash_nv_fd = -1;
    if (!s->flash_nv_path || !s->flash_nv_path[0]) {
        return;
    }
    base = (uint8_t *)memory_region_get_ram_ptr(&s->xip);
    fd = open(s->flash_nv_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        warn_report("sl6801: cannot open NV flash image '%s': %s",
                    s->flash_nv_path, strerror(errno));
        return;
    }
    if (fstat(fd, &st) == 0 && st.st_size >= SL6801_XIP_SIZE) {
        if (pread(fd, base, SL6801_XIP_SIZE, 0) != SL6801_XIP_SIZE) {
            warn_report("sl6801: short read from NV flash image '%s'",
                        s->flash_nv_path);
        }
    } else {
        /* Seed the mutable image from the pristine SPI dump. */
        if (ftruncate(fd, SL6801_XIP_SIZE) != 0 ||
            pwrite(fd, base, SL6801_XIP_SIZE, 0) != SL6801_XIP_SIZE) {
            warn_report("sl6801: cannot create NV flash image '%s': %s",
                        s->flash_nv_path, strerror(errno));
            close(fd);
            return;
        }
    }
    s->flash_nv_fd = fd;
}

static void sl6801_bank004_init(SL6801MachineState *s)
{
    uint8_t *base;
    FILE *f;
    size_t n, i;
    bool empty = true;

    if (!s->bank004_path || !s->bank004_path[0]) {
        return;
    }
    base = (uint8_t *)memory_region_get_ram_ptr(&s->bank004_ram);
    f = fopen(s->bank004_path, "rb");
    if (!f) {
        warn_report("sl6801: cannot open bank004 image '%s': %s",
                    s->bank004_path, strerror(errno));
        return;
    }
    n = fread(base, 1, SL6801_BANK004_SIZE, f);
    fclose(f);
    for (i = 0; i < n; i++) {
        if (base[i] != 0x00 && base[i] != 0xff) {
            empty = false;
            break;
        }
    }
    if (empty) {
        /*
         * A dump taken through the ROM USB-boot path sees 0x00400000
         * before the stock firmware has populated the context-2 overlay.
         * Do not execute a bank of zeroes/0xFF.
         */
        memset(base, 0, SL6801_BANK004_SIZE);
        warn_report("sl6801: bank004 image '%s' is empty (all 00/FF); "
                    "ignoring it", s->bank004_path);
        return;
    }
    memset(base + n, 0, SL6801_BANK004_SIZE - n);
    if (s->trace_mmio) {
        fprintf(stderr, "sl6801: loaded %zu bytes of bank004 from '%s'\n",
                n, s->bank004_path);
    }
}

static void sl6801_flash_op(SL6801MachineState *s, uint32_t ctrl)
{
    uint8_t opcode = ctrl & 0xff;
    uint32_t off = s->lcd_src;
    uint32_t ram = s->lcd_dst;
    uint32_t len = s->lcd_len + 1;

    switch (opcode) {
    case 0x02: /* page program (RAM -> NOR) */
        if (!s->flash_wel) {
            if (s->trace_mmio) {
                fprintf(stderr, "sl6801-mmio flash program ignored: WEL=0\n");
            }
            break;
        }
        sl6801_flash_program(s, off, ram, len);
        s->flash_wel = false;
        break;
    case 0x03: /* read */
    case 0x3b: /* dual output read */
    case 0xeb: /* fast read */
        sl6801_flash_read(s, off, ram, len);
        break;
    case 0x20: /* 4 KiB sector erase */
        if (!s->flash_wel) {
            if (s->trace_mmio) {
                fprintf(stderr, "sl6801-mmio flash erase ignored: WEL=0\n");
            }
            break;
        }
        sl6801_flash_erase(s, off & ~0xfff, 0x1000);
        s->flash_wel = false;
        break;
    case 0x52: /* 32 KiB block erase */
        if (!s->flash_wel) break;
        sl6801_flash_erase(s, off & ~0x7fff, 0x8000);
        s->flash_wel = false;
        break;
    case 0xd8: /* 64 KiB block erase */
        if (!s->flash_wel) break;
        sl6801_flash_erase(s, off & ~0xffff, 0x10000);
        s->flash_wel = false;
        break;
    case 0xc7: /* chip erase */
        if (!s->flash_wel) break;
        sl6801_flash_erase(s, 0, SL6801_XIP_SIZE);
        s->flash_wel = false;
        break;
    case 0x05: /* read status: never busy */
    case 0x35:
    {
        uint8_t status[8] = { 0 };
        uint32_t n = len < sizeof(status) ? len : sizeof(status);
        cpu_physical_memory_write(ram, status, n);
        break;
    }
    case 0x9f: /* JEDEC ID (Puya P25Q16) */
    {
        uint8_t id[4] = { 0x14, 0x85, 0x14, 0x85 };
        uint32_t n = len < sizeof(id) ? len : sizeof(id);
        cpu_physical_memory_write(ram, id, n);
        break;
    }
    case 0x01: /* write status (bit26 path) */
    {
        uint8_t d[8] = { 0 };
        uint32_t n = len < sizeof(d) ? len : sizeof(d);
        cpu_physical_memory_read(ram, d, n);
        if (n >= 1) s->flash_sr1 = d[0] & ~0x03u;
        if (n >= 2) s->flash_sr2 = d[1];
        s->flash_wel = false;
        break;
    }
    case 0x06: /* write enable */
    case 0x04: /* write disable */
        break;
    default:
        if (s->trace_mmio) {
            fprintf(stderr,
                    "sl6801-mmio flash unhandled opcode=0x%02x off=0x%x "
                    "ram=0x%x len=%u ctrl=0x%08x\n",
                    opcode, off, ram, len, ctrl);
        }
        break;
    }
}

static uint64_t sl6801_lcd_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    uint64_t v = 0;

    /* Offset 0xc: ready bit for the earlier init poll. */
    if (offset == 0x0C) {
        v = 0x2;
    }
    sl6801_trace_mmio(s, "lcd", offset, v, size, false);
    return v;
}

static void sl6801_lcd_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    SL6801MachineState *s = opaque;

    if (offset == 0x10 && getenv("SL6801_FLASH_TRACE")) {
        fprintf(stderr, "flash ctrl=0x%08x len=%u src=0x%x dst=0x%x wel=%d\n",
                (unsigned)value, (unsigned)s->lcd_len,
                (unsigned)s->lcd_src, (unsigned)s->lcd_dst,
                s->flash_wel);
    }
    sl6801_trace_mmio(s, "lcd", offset, value, size, true);

    switch (offset) {
    case 0x14:
        s->lcd_len = value;
        break;
    case 0x18:
        s->lcd_src = value;
        break;
    case 0x1C:
        s->lcd_dst = value;
        break;
    case 0x10:
        s->lcd_ctrl = value;
        if (value & 0x80000000) {
            uint8_t opcode = (uint8_t)(value & 0xFF);
            if (value & 0x04000000) {
                /* NOR flash data transaction issued by the flash driver
                 * (read/program/erase with the bit26 command word). */
                sl6801_flash_op(s, value);
            } else {
                /* Command-only SPI NOR ops (WREN/WRDI/RDSR/RDID). */
                switch (opcode) {
                case 0x06: /* write enable */
                    s->flash_wel = true;
                    break;
                case 0x04: /* write disable */
                    s->flash_wel = false;
                    break;
                case 0x01: /* write status (command-only 2-byte path) */
                {
                    uint8_t d[8] = { 0 };
                    uint32_t n = s->lcd_len + 1u;
                    if (n > sizeof(d)) n = sizeof(d);
                    if (s->lcd_dst) {
                        cpu_physical_memory_read(s->lcd_dst, d, n);
                    }
                    /* Puya P25Q16: 01h accepts SR1 then SR2 in one data
                     * phase (stock sends SR1=02h, SR2=02h to set QE). */
                    if (n >= 1) s->flash_sr1 = d[0] & ~0x03u;
                    if (n >= 2) s->flash_sr2 = d[1];
                    s->flash_wel = false;
                    break;
                }
                case 0x05: /* read status */
                case 0x35: /* read config/status 2 */
                case 0x9F: /* JEDEC ID */
                    if (s->lcd_dst) {
                        uint32_t data;
                        if (opcode == 0x9F) {
                            data = 0x00146085; /* existing ST7735-class id */
                        } else if (opcode == 0x05) {
                            data = (s->flash_sr1 & ~0x03u) |
                                   (s->flash_wel ? 0x02u : 0u);
                        } else if (opcode == 0x35) {
                            data = s->flash_sr2;
                        } else {
                            data = 0u;
                        }
                        cpu_physical_memory_write(s->lcd_dst, &data,
                                                  sizeof(data));
                    }
                    break;
                default:
                    break;
                }
            }
        }
        break;
    }
}

static const MemoryRegionOps sl6801_lcd_ops = {
    .read = sl6801_lcd_read,
    .write = sl6801_lcd_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/*
 * ST7735S panel SPI/LCD controller at 0x40095000.
 *
 * The stock driver polls +0x14:
 *   - bits 29/30: busy
 *   - bit 31:     transaction done
 * Report "idle + done" so st7735s_lcd_init() completes.  Pixel/command
 * traffic is accepted and discarded for now; hooking it is the next step
 * for a real panel framebuffer.
 *
 * The batching driver keeps its own "transfer in flight" byte at
 * 0x0081D242 (controller struct 0x0081D22C + 0x16) and waits for a DMA
 * completion callback to clear it.  We do not model that callback yet,
 * so release the flag when the guest acknowledges the LCDC done bit.
 * Without this the first filled-rectangle upload leaves the flag set and
 * ViewTask spins forever in the wait loop at 0x00812A82.
 */
#define SL6801_LCD_DRV_BUSY 0x0081D242

static void sl6801_panel_config(SL6801MachineState *s)
{
    const char *p = getenv("SL6801_PANEL");

    s->panel_w = 128;
    s->panel_h = 160;
    s->panel_xoff = 0;
    s->panel_yoff = 0;
    s->panel_native_bgr = false;
    s->panel_off_white = false;
    s->panel_needs_power_cmd = false;
    if (p && !strcmp(p, "st7735s")) {
        s->panel_w = 132;
        s->panel_h = 162;
        s->panel_xoff = 2;
        s->panel_yoff = 1;
        s->panel_native_bgr = true;
    } else if (p && !strcmp(p, "gc9106")) {
        s->panel_w = 130;
        s->panel_h = 160;
        s->panel_xoff = 2;
        s->panel_yoff = 0;
        s->panel_native_bgr = false;
        s->panel_off_white = true;
        s->panel_needs_power_cmd = true;
    }
    s->panel_ram = g_new0(uint16_t, (size_t)s->panel_w * s->panel_h);
    s->dcs_madctl = 0;
    s->dcs_inv = false;
    s->dcs_powered = false;
    s->dcs_power = 0;
    s->dcs_colmod = 0;
    s->dcs_last_cmd = 0;
    s->dcs_cmd_count = 0;
}

static void sl6801_dma_reset(void *opaque)
{
    SL6801MachineState *s = opaque;
    int ch;

    for (ch = 0; ch < 8; ch++) {
        if (s->dma_timer[ch]) {
            timer_del(s->dma_timer[ch]);
        }
    }
    s->rcc_dma_status = 0;
    s->dma_stalled = false;
    s->dma_stall_ch = 0;
    s->dma_stall_addr = 0;
    s->dma_stall_len = 0;
}

static void sl6801_lcd_reset(void *opaque)
{
    SL6801MachineState *s = opaque;

    if (s->panel_ram) {
        memset(s->panel_ram, 0,
               (size_t)s->panel_w * s->panel_h * sizeof(uint16_t));
    }
    s->dcs_cmd = 0;
    s->dcs_nparam = 0;
    s->dcs_value = 0;
    s->dcs_x0 = 0;
    s->dcs_x1 = 127;
    s->dcs_y0 = 0;
    s->dcs_y1 = 159;
    s->dcs_cx = 0;
    s->dcs_cy = 0;
    s->dcs_ramwr = false;
    s->dcs_dirty = true;
    s->dcs_madctl = 0;
    s->dcs_inv = false;
    s->dcs_sleep = true;
    s->dcs_display_on = false;
    s->dcs_powered = false;
    s->dcs_power = 0;
    s->dcs_colmod = 0;
    s->dcs_last_cmd = 0;
    s->dcs_cmd_count = 0;
    s->lcddma_configured = false;
    s->lcddma_started = false;
    s->panel_before_dma = false;
    s->panel_dma_dropped = 0;
}

/* Rebuild the visible 128x160 surface from the controller panel RAM. */
static void sl6801_lcd2_flush(SL6801MachineState *s)
{
    DisplaySurface *srf = s->lcd_surface;
    uint16_t *vis;
    uint32_t *pixels;
    int stride;

    if (!s->dcs_dirty || !srf) {
        return;
    }
    s->dcs_dirty = false;

    vis = (uint16_t *)memory_region_get_ram_ptr(&s->fb);
    pixels = (uint32_t *)surface_data(srf);
    stride = surface_stride(srf) / 4;
    for (int y = 0; y < 160; y++) {
        for (int x = 0; x < 128; x++) {
            uint32_t sx = (uint32_t)x + s->panel_xoff;
            uint32_t sy = (uint32_t)y + s->panel_yoff;
            uint16_t v = 0;

            if (s->panel_ram && sx < s->panel_w && sy < s->panel_h) {
                v = s->panel_ram[sy * s->panel_w + sx];
            }
            /* MADCTL BGR is interpreted by the controller; the panel's
             * native wiring may already be BGR (ST7735S), so the visible
             * swap is the XOR of the two. */
            bool swap = ((s->dcs_madctl & 0x08) != 0) ^ s->panel_native_bgr;
            if (swap) {
                v = (uint16_t)(((v & 0x1f) << 11) |
                               (v & 0x07e0) |
                               ((v >> 11) & 0x1f));
            }
            /* The GC9106 init sends INVON but the glass still shows a
             * non-inverted picture; the stock ST7735 init sends no
             * INVON and is also non-inverted.  Keep dcs_inv as state
             * only, do not apply it. */
            if (!s->backlight_on || s->backlight_level == 0) {
                /* Backlight off: the panel is black. */
                v = 0x0000;
            } else if (s->dcs_sleep || !s->dcs_display_on ||
                       (s->panel_needs_power_cmd && !s->dcs_powered)) {
                /* Panel asleep / display off / booster not enabled yet:
                 * the GC9106 glass shows white, which is exactly what the
                 * stock short/long power paths produce. */
                v = s->panel_off_white ? 0xffff : 0x0000;
            }
            vis[y * 128 + x] = v;

            uint32_t r = ((v >> 11) & 0x1f) << 3;
            uint32_t g = ((v >> 5) & 0x3f) << 2;
            uint32_t b = (v & 0x1f) << 3;
            pixels[y * stride + x] = (r << 16) | (g << 8) | b;
        }
    }
    dpy_gfx_update(s->lcd_con, 0, 0, 128, 160);
}

static const char *sl6801_panel_state_name(const SL6801MachineState *s)
{
    if (s->dcs_sleep) {
        return "off";
    }
    if (s->panel_needs_power_cmd && !s->dcs_powered) {
        return "awake";
    }
    if (s->dcs_display_on) {
        return "on";
    }
    return "idle";
}

static void sl6801_lcd2_set_command(SL6801MachineState *s, uint8_t cmd)
{
    if (!s->lcddma_configured) {
        s->panel_before_dma = true;
        s->panel_dma_dropped++;
        if (s->panel_trace) {
            fprintf(stderr,
                    "sl6801-panel cmd=0x%02x DROPPED: LCD DMA channel 1 "
                    "is not configured yet pc=%08x\n",
                    cmd, sl6801_guest_pc());
        }
        return;
    }

    /* The stock bootloader may have sent an early init before the FIRM
     * programmed the DMA route.  A real init command after the route is
     * up starts a fresh sequence; forget the stale traffic. */
    if (s->panel_before_dma && (cmd == 0x01 || cmd == 0x11 || cmd == 0xaf)) {
        s->panel_before_dma = false;
        s->panel_dma_dropped = 0;
    }

    sl6801_lcd2_flush(s);
    s->dcs_cmd = cmd;
    s->dcs_nparam = 0;
    s->dcs_ramwr = false;
    s->dcs_last_cmd = cmd;
    s->dcs_cmd_count++;

    if (s->panel_trace) {
        fprintf(stderr,
                "sl6801-panel cmd=0x%02x state=%s sleep=%d display=%d "
                "powered=%d power=0x%02x pc=%08x\n",
                cmd, sl6801_panel_state_name(s), s->dcs_sleep,
                s->dcs_display_on, s->dcs_powered, s->dcs_power,
                sl6801_guest_pc());
    }

    if (cmd == 0x01) {                  /* SWRESET */
        if (s->panel_ram) {
            memset(s->panel_ram, 0,
                   (size_t)s->panel_w * s->panel_h * sizeof(uint16_t));
        }
        s->dcs_sleep = true;
        s->dcs_display_on = false;
        s->dcs_powered = false;
        s->dcs_power = 0;
        s->dcs_colmod = 0;
        s->dcs_madctl = 0;
        s->dcs_inv = false;
        s->dcs_dirty = true;
    } else if (cmd == 0x21) {           /* INVON */
        s->dcs_inv = true;
        s->dcs_dirty = true;
    } else if (cmd == 0x20) {           /* INVOFF */
        s->dcs_inv = false;
        s->dcs_dirty = true;
    } else if (cmd == 0x11) {           /* SLPOUT */
        s->dcs_sleep = false;
        s->dcs_dirty = true;
    } else if (cmd == 0x10) {           /* SLPIN */
        s->dcs_sleep = true;
        s->dcs_dirty = true;
    } else if (cmd == 0x29) {           /* DISPON */
        s->dcs_display_on = true;
        s->dcs_dirty = true;
    } else if (cmd == 0x28) {           /* DISPOFF */
        s->dcs_display_on = false;
        s->dcs_dirty = true;
    }

    if (cmd == 0x2c) {              /* RAMWR: enter pixel mode */
        s->dcs_ramwr = true;
        s->dcs_cx = s->dcs_x0;
        s->dcs_cy = s->dcs_y0;
    }
}

static void sl6801_lcd2_param(SL6801MachineState *s, uint8_t b)
{
    if (s->dcs_nparam < sizeof(s->dcs_param)) {
        s->dcs_param[s->dcs_nparam++] = b;
    }
    if (s->panel_trace) {
        fprintf(stderr,
                "sl6801-panel param cmd=0x%02x n=%u val=0x%02x state=%s "
                "pc=%08x\n",
                s->dcs_cmd, s->dcs_nparam, b,
                sl6801_panel_state_name(s), sl6801_guest_pc());
    }
    if (s->dcs_nparam == 1) {
        if (s->dcs_cmd == 0x36) {                   /* MADCTL */
            s->dcs_madctl = b;
            s->dcs_dirty = true;
        } else if (s->dcs_cmd == 0x3a) {            /* COLMOD */
            s->dcs_colmod = b;
        } else if (s->dcs_cmd == 0xaf && b == 0x80) {
            /* GC9106: AF takes the 0x80 power/display parameter.  The
             * stock sequence is AF 80, not a separate 0x80 command; this
             * is the point where the analog/booster section is enabled. */
            s->dcs_power = b;
            s->dcs_powered = true;
            s->dcs_dirty = true;
        }
    }
    if (s->dcs_nparam != 4) {
        return;
    }
    switch (s->dcs_cmd) {
    case 0x2a:                      /* CASET */
        s->dcs_x0 = (s->dcs_param[0] << 8) | s->dcs_param[1];
        s->dcs_x1 = (s->dcs_param[2] << 8) | s->dcs_param[3];
        break;
    case 0x2b:                      /* RASET */
        s->dcs_y0 = (s->dcs_param[0] << 8) | s->dcs_param[1];
        s->dcs_y1 = (s->dcs_param[2] << 8) | s->dcs_param[3];
        break;
    default:
        break;
    }
}

static void sl6801_lcd2_put_pixel(SL6801MachineState *s, uint16_t v)
{
    if (s->panel_ram && s->dcs_cx < s->panel_w && s->dcs_cy < s->panel_h) {
        s->panel_ram[s->dcs_cy * s->panel_w + s->dcs_cx] = v;
        s->dcs_dirty = true;
    }

    s->dcs_cx++;
    if (s->dcs_cx > s->dcs_x1) {
        s->dcs_cx = s->dcs_x0;
        s->dcs_cy++;
        if (s->dcs_cy > s->dcs_y1) {
            s->dcs_cy = s->dcs_y0;
            sl6801_lcd2_flush(s);
        }
    }
}

/*
 * Panel DMA channel.  The stock display driver flushes each LVGL band from
 * a RAM draw buffer to the panel data port 0x40095030:
 *
 *   0x40001040 +0x44 = memory address (draw buffer)
 *   0x40001040 +0x48 = device address (0x40095030)
 *   0x40001040 +0x4c = length (bytes)
 *   0x40001040 +0x40 = control, bit 30 starts the transfer
 *
 * Without this the LVGL frame never reaches the panel: the byte path is
 * only used by st7735s_lcd_init's screen clear.
 */
static int sl6801_fw_profile = -1;

static bool sl6801_lcd_dma_key_enabled(void);

static void sl6801_lcddma_start(SL6801MachineState *s)
{
    uint32_t len = s->lcddma_len & 0x3ffff;
    uint32_t mem = s->lcddma_mem;
    uint32_t i;

    if (s->dma_stalled) {
        return;                 /* wedged generic DMA blocks LCD channel 1 */
    }
    if (s->lcddma_dev != 0x40095030) {
        return;
    }
    if (s->trace_mmio) {
        fprintf(stderr,
                "sl6801: lcddma start mem=%08x len=%x win=%dx%d\n",
                s->lcddma_mem, s->lcddma_len,
                s->dcs_x1 - s->dcs_x0 + 1, s->dcs_y1 - s->dcs_y0 + 1);
    }

    /*
     * Touch build: the controller moves at most 0x1000 bytes per start and
     * continues the remaining blocks from its completion IRQ.  Its driver
     * sends a full band per start, so take the whole CASET/RASET window.
     *
     * Keys-only build: the driver splits a band into 0x1000/0x800-byte
     * chunks; `len` is a byte count and the pixel cursor (dcs_cx/cy)
     * carries across starts inside the window.
     */
    {
        uint32_t w = (uint32_t)s->dcs_x1 - s->dcs_x0 + 1;
        uint32_t h = (uint32_t)s->dcs_y1 - s->dcs_y0 + 1;

        if (sl6801_lcd_dma_key_enabled()) {
            if (len == 0 && w && h && w <= 128 && h <= 160) {
                len = w * h * 2;
            }
            len /= 2;               /* bytes -> RGB565 pixels */
        } else {
            if (w && h && w <= 128 && h <= 160) {
                len = w * h;
            }
        }
    }

    if (len < 1) {
        return;
    }

    for (i = 0; i < len; i++) {
        uint16_t px = 0;

        cpu_physical_memory_read(mem + 2 * i, &px, sizeof(px));
        /* The panel data port expects byte-swapped RGB565 (the byte path
         * does rev16 before writing); normalise to guest little-endian. */
        px = (uint16_t)((px >> 8) | (px << 8));
        sl6801_lcd2_put_pixel(s, px);
    }
    sl6801_lcd2_flush(s);

    /* The real controller raises the channel IRQ which clears the
     * driver's "transfer in flight" byte. */
    {
        uint8_t zero = 0;

        cpu_physical_memory_write(SL6801_LCD_DRV_BUSY, &zero, sizeof(zero));
    }
    if (sl6801_lcd_dma_key_enabled() && s->dma_irq[1]) {
        s->lcddma_status = 0x2;
        qemu_irq_raise(s->dma_irq[1]);
    }
}

static bool sl6801_dma_debug_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0) {
        enabled = getenv("SL6801_DMA_TRACE") != NULL;
    }
    return enabled > 0;
}

/*
 * Focused trace for the generic DMA channels.  The LCD owns channel 1
 * and is very chatty, so only log the other channels.  Enabled with
 * SL6801_DMA_TRACE=1 in the environment (inherited by QEMU).
 */
static void sl6801_dma_debug(hwaddr offset, uint64_t value, unsigned size,
                             bool write)
{
    unsigned ch = (offset >> 6) & 7;

    if (!sl6801_dma_debug_enabled() || ch == 1) {
        return;
    }
    fprintf(stderr,
            "sl6801-dma ch%u %s off=%03x size=%u val=0x%08" PRIx64
            " pc=%08x\n",
            ch, write ? "W" : "R", (unsigned)offset, size, value,
            sl6801_guest_pc());
}

static void sl6801_dma_update_irq(SL6801MachineState *s, int ch)
{
    if (!s->dma_irq[ch]) {
        return;
    }
    if (s->dma_reg[ch][9] & 0x3u) {
        qemu_irq_raise(s->dma_irq[ch]);   /* level: cleared only by W1C */
    } else {
        qemu_irq_lower(s->dma_irq[ch]);
    }
}

static void sl6801_dma_copy(SL6801MachineState *s, int ch, uint32_t src,
                           uint32_t dst, uint32_t len)
{
    uint8_t buf[4];
    uint32_t wave_pos = s->audio_wave_pos;

    /*
     * The codec write port at 0x4000910C is the PCM sink.  Route the
     * samples into the codec wave RAM (0x40033000, 4 KiB) so the audio
     * model can stream them to the GUI/spectrum even when host speaker
     * output is disabled.  Other codec registers stay untouched.
     */
    if (dst >= 0x40009000 && dst < 0x40009600 && dst != 0x4000910c) {
        return;
    }
    /*
     * 0x4000910C is the codec write port.  The refill callback also
     * pushes short (16-byte) codec control writes there; those are not
     * PCM and must not be mixed into the wave RAM stream.  Only real
     * PCM blocks (>= 64 bytes) are tapped for the visualizer, and only
     * while the codec clock is on and DMA_ROUTE[28:24] selects this
     * channel.
     */
    if (dst == 0x4000910c) {
        if (len < 64) {
            return;
        }
        if (!sl6801_audio_clock_enabled()) {
            return;
        }
        /* A real PCM block written to the codec port is audio even when the
         * guest skipped audio_dma_config (stock T90026 leaves DMA_ROUTE at 0
         * and still streams channel 2 into 0x4000910C). */
    }
    while (len >= 4) {
        if (address_space_read(&address_space_memory, src,
                               MEMTXATTRS_UNSPECIFIED, buf, sizeof(buf)) !=
            MEMTX_OK) {
            break;
        }
        if (dst == 0x4000910c) {
            address_space_write(&address_space_memory,
                                0x40033000u + wave_pos,
                                MEMTXATTRS_UNSPECIFIED, buf, sizeof(buf));
            wave_pos = (wave_pos + 4) & 0xfff;
        } else {
            address_space_write(&address_space_memory, dst,
                                MEMTXATTRS_UNSPECIFIED, buf, sizeof(buf));
            dst += 4;
        }
        src += 4;
        len -= 4;
    }
    s->audio_wave_pos = wave_pos;
}

static void sl6801_dma_done(void *opaque)
{
    SL6801TimerCh *tc = opaque;
    SL6801MachineState *s = tc->s;
    int ch = tc->ch;

    if (s->dma_stalled) {
        return;
    }
    s->dma_reg[ch][9] |= s->dma_done_bit[ch];
    sl6801_dma_update_irq(s, ch);
    /* Shared DMA summary (IRQ 36, status at 0x400D000C). */
    s->rcc_dma_status |= (1u << ch);
    if (s->dma_summary_irq) {
        qemu_irq_raise(s->dma_summary_irq);
    }
}

static void sl6801_dma_kick(SL6801MachineState *s, int ch, bool stream_form)
{
    uint32_t src = 0, dst = 0, len = 0;
    uint64_t ns;

    if (stream_form) {
        /*
         * Stream form: src/dst live in the RTOS descriptor table, the
         * table base pointer is at the firmware constant 0xD7EBB0 and
         * each entry is 0x10 bytes.  The start register +0x20 carries
         * the length in bits 14..29.
         */
        uint32_t table = 0;

        if (address_space_read(&address_space_memory, 0xD7EBB0,
                               MEMTXATTRS_UNSPECIFIED, &table, 4) == MEMTX_OK &&
            table >= 0x800000 && table < 0x880000) {
            address_space_read(&address_space_memory, table + ch * 0x10,
                               MEMTXATTRS_UNSPECIFIED, &src, 4);
            address_space_read(&address_space_memory, table + ch * 0x10 + 4,
                               MEMTXATTRS_UNSPECIFIED, &dst, 4);
        }
        len = (s->dma_reg[ch][8] >> 14) & 0xffff;
    } else {
        src = s->dma_reg[ch][1];
        dst = s->dma_reg[ch][2];
        len = s->dma_reg[ch][3] & 0x3ffff;
    }

    if (len > 0x10000) {
        len = 0x10000;
    }
    if (s->dma_stalled && ch != 1) {
        return;                 /* DMA controller wedged: nothing completes */
    }
    if (len && src && dst && ch != 1 && s->dma_sram_limit) {
        uint64_t f0 = s->dma_sram_limit;
        uint64_t f1 = (uint64_t)SL6801_SRAM_BASE + SL6801_SRAM_SIZE;
        uint64_t s0 = src;
        uint64_t s1 = s0 + len;
        uint64_t d0 = dst;
        uint64_t d1 = d0 + len;
        bool src_bad = f0 < f1 && s0 < f1 && s1 > f0;
        bool dst_bad = f0 < f1 && d0 < f1 && d1 > f0;

        if (src_bad || dst_bad) {
            if (!s->dma_stalled) {
                s->dma_stalled = true;
                s->dma_stall_ch = (uint32_t)ch;
                s->dma_stall_addr = src_bad ? src : dst;
                s->dma_stall_len = len;
                fprintf(stderr,
                        "sl6801-dma: ch%d src=%08x dst=%08x len=%u touches "
                        "SRAM >= 0x%08x; transfer stalls and blocks LCD DMA "
                        "(pc=%08x)\n",
                        ch, src, dst, len,
                        s->dma_sram_limit, sl6801_guest_pc());
            }
            return;
        }
    }
    s->dma_done_bit[ch] = stream_form ? 0x1 : 0x2;
    if (len && src && dst) {
        sl6801_dma_copy(s, ch, src, dst, len);
    }

    /*
     * 48 kHz stereo S16: 192000 bytes per second (the codec runs at 48 kHz
     * and the firmware resamples everything to it; the old 44.1 kHz figure
     * made every block underrun and click).  The codec refill callback runs
     * on every completed block, and its state machine first emits a number
     * of 16-byte codec config writes to 0x4000910C.  Those are real control
     * traffic, not a storm: the earlier 100 ms-per-small-transfer rule made
     * them add up to ~20 s and throttled playback to ~160 B/s.  A config
     * delay can still be forced with SL6801_DMA_CFG_DELAY_US (microseconds)
     * for A/B tests.
     */
    if (len < 64 && dst == 0x4000910c) {
        static int cfg_us = -1;
        if (cfg_us < 0) {
            const char *e = getenv("SL6801_DMA_CFG_DELAY_US");
            cfg_us = e ? atoi(e) : 1000;
            if (cfg_us < 0) {
                cfg_us = 0;
            }
        }
        ns = (uint64_t)cfg_us * 1000ULL;
    } else {
        ns = (uint64_t)len * 1000000000ULL / 192000ULL;
        if (ns < 50000ULL) {
            ns = 50000ULL;
        }
    }
    if (ns > 100000000ULL) {
        ns = 100000000ULL;
    }
    timer_del(s->dma_timer[ch]);
    timer_mod(s->dma_timer[ch],
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
}

static uint64_t sl6801_lcddma_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    unsigned ch = (offset >> 6) & 7;
    uint64_t v = 0;

    if (!sl6801_clk_gate_enabled(s, SL6801_GATE_DMA)) {
        sl6801_dma_debug(offset, 0, size, false);
        sl6801_trace_mmio(s, "lcddma", offset, 0, size, false);
        return 0;
    }

    /*
     * The key-only stock build drives the panel through channel 1 of this
     * DMA block (0x40001040) and polls +0x14 for "idle + done":
     * bits 29/30 are busy, bit 31 is done.  Report a finished transfer,
     * like the 0x40095000 DCS model does, otherwise gc9106_lcd_init()
     * spins before ViewTask reaches its main loop.
     */
    if (ch == 1 && (offset & 0x3f) == 0x14) {
        v = s->dma_stalled ? 0 : 0x80000000;
        sl6801_dma_debug(offset, v, size, false);
        sl6801_trace_mmio(s, "lcddma", offset, v, size, false);
        return v;
    }
    if (ch == 1 && (offset & 0x3f) == 0x24 && s->lcddma_status) {
        v = s->lcddma_status;
        sl6801_dma_debug(offset, v, size, false);
        sl6801_trace_mmio(s, "lcddma", offset, v, size, false);
        return v;
    }
    if (ch != 1 && (offset & 0x3f) == 0x24) {
        v = s->dma_reg[ch][9];
    } else if (ch != 1) {
        v = s->dma_reg[ch][(offset & 0x3f) >> 2];
    }
    sl6801_dma_debug(offset, v, size, false);
    sl6801_trace_mmio(s, "lcddma", offset, v, size, false);
    return v;
}

static void sl6801_lcddma_write(void *opaque, hwaddr offset, uint64_t value,
                                unsigned size)
{
    SL6801MachineState *s = opaque;
    unsigned ch = (offset >> 6) & 7;
    uint32_t reg = (offset & 0x3f) >> 2;

    sl6801_dma_debug(offset, value, size, true);
    sl6801_trace_mmio(s, "lcddma", offset, value, size, true);
    if (!sl6801_clk_gate_enabled(s, SL6801_GATE_DMA)) {
        return;
    }

    if (ch != 1) {
        if (reg == 9) {
            /* W1C status bits 0/1; the ISR writes back what it read. */
            s->dma_reg[ch][9] &= ~(uint32_t)value;
            sl6801_dma_update_irq(s, (int)ch);
            return;
        }
        s->dma_reg[ch][reg] = (uint32_t)value;
        if (reg == 0 && (value & 0x40000000)) {
            sl6801_dma_kick(s, ch, false);
        } else if (reg == 8 && (value & 0x2)) {
            sl6801_dma_kick(s, ch, true);
        }
        return;
    }

    switch (offset) {
    case 0x44:
        s->lcddma_mem = value;
        break;
    case 0x48:
        s->lcddma_dev = value;
        break;
    case 0x4c:
        s->lcddma_len = value;
        break;
    case 0x40:
        s->lcddma_ctrl = value;
        if ((value & 0x633bf3bfu) == 0x002891a0u) {
            s->lcddma_configured = true;
            if (s->panel_trace) {
                fprintf(stderr,
                        "sl6801-panel LCD DMA channel 1 configured "
                        "ctrl=0x%08x pc=%08x\n",
                        (unsigned)value, sl6801_guest_pc());
            }
        }
        if (value & 0x40000000) {
            s->lcddma_started = true;
            sl6801_lcddma_start(s);
            s->lcddma_ctrl = 0;
        }
        break;
    /*
     * The GC9106 driver in the key-only build pushes DCS traffic through
     * the channel-1 register window (0x40001040 + 0x24/0x28/0x30) instead
     * of the 0x40095000 block.  Reuse the same DCS decoder so the panel
     * framebuffer at 0x50000000 gets the pixels.
     */
    case 0x64:                      /* +0x24: command byte / DMA status */
        if ((value & 0x2) && s->lcddma_status) {
            s->lcddma_status = 0;
            if (s->dma_irq[1]) {
                qemu_irq_lower(s->dma_irq[1]);
            }
            break;
        }
        sl6801_lcd2_set_command(s, value & 0xff);
        break;
    case 0x70:                      /* +0x30: value latch */
        s->dcs_value = value & 0xffff;
        break;
    case 0x68:                      /* +0x28: data kind */
        if ((value & 0xff) == 0) {
            sl6801_lcd2_param(s, s->dcs_value & 0xff);
        } else if ((value & 0xff) == 1 && s->dcs_ramwr) {
            /* The data port consumes byte-swapped RGB565 just like DMA. */
            uint16_t px = s->dcs_value & 0xffff;
            px = (uint16_t)((px >> 8) | (px << 8));
            sl6801_lcd2_put_pixel(s, px);
        }
        break;
    default:
        break;
    }
}

static const MemoryRegionOps sl6801_lcddma_ops = {
    .read = sl6801_lcddma_read,
    .write = sl6801_lcddma_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static uint64_t sl6801_lcd2_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    uint64_t v = 0;

    if (sl6801_clk_gate_enabled(s, SL6801_GATE_LCDC) && offset == 0x14) {
        v = s->dma_stalled ? 0 : 0x80000000;
    }
    sl6801_trace_mmio(s, "lcd2", offset, v, size, false);
    return v;
}

static void sl6801_lcd2_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    SL6801MachineState *s = opaque;

    sl6801_trace_mmio(s, "lcd2", offset, value, size, true);
    if (!sl6801_clk_gate_enabled(s, SL6801_GATE_LCDC)) {
        return;
    }

    switch (offset) {
    case 0x24:                      /* command byte */
        sl6801_lcd2_set_command(s, value & 0xff);
        break;
    case 0x30:                      /* value latch */
        s->dcs_value = value & 0xffff;
        break;
    case 0x28:                      /* data kind: 0 = param, 1 = pixel */
        if ((value & 0xff) == 0) {
            sl6801_lcd2_param(s, s->dcs_value & 0xff);
        } else if ((value & 0xff) == 1 && s->dcs_ramwr) {
            /* The data port consumes byte-swapped RGB565 just like DMA. */
            uint16_t px = s->dcs_value & 0xffff;
            px = (uint16_t)((px >> 8) | (px << 8));
            sl6801_lcd2_put_pixel(s, px);
        }
        break;
    case 0x14:
        if (value & 0x80000000) {
            uint8_t zero = 0;

            cpu_physical_memory_write(SL6801_LCD_DRV_BUSY, &zero,
                                      sizeof(zero));
        }
        break;
    default:
        break;
    }
}

static const MemoryRegionOps sl6801_lcd2_ops = {
    .read = sl6801_lcd2_read,
    .write = sl6801_lcd2_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/*
 * CST816D touch controller behind the I2C master at 0x40089000.
 *
 * The stock driver only needs the controller to complete transfers; the
 * data it reads at probe time is the chip ID (reg 0xA8) and the firmware
 * version (reg 0xA6..0xA7).  Keep a minimal register window and report a
 * plausible CST816D ID/version so drv_tp_open() succeeds.
 */
static uint8_t sl6801_cst816d_reg(SL6801MachineState *s, uint8_t reg)
{
    uint8_t finger = s->touch_pressed ? 1 : 0;
    uint32_t x = s->touch_x & 0xFF;
    uint32_t y = s->touch_y & 0xFF;
    /*
     * The stock driver (FUN_00d67ef8) reads nine bytes starting at
     * register 0 and decodes:
     *   buf[3] (reg 0x03) bits 7:6 = event (0 down, 2 move, 1 up)
     *   buf[3] bits 3:0 | buf[4] = x
     *   buf[5] & 0x0f | buf[6] = y
     * Hence the event lives in the high nibble of register 0x03.
     */
    switch (reg) {
    case 0x00: /* reserved */
        return 0;
    case 0x01: /* gesture (CST816S/D register 0x01; not used by stock) */
        return (uint8_t)s->touch_gesture;
    case 0x02: /* finger count (CST816S/D register 0x02) */
        return finger;
    case 0x03: {
        unsigned ev = !s->touch_pressed ? 1 : (s->touch_moved ? 2 : 0);
        return (uint8_t)((ev << 6) | ((x >> 8) & 0x0F));
    }
    case 0x04:
        return (uint8_t)(x & 0xFF);
    case 0x05:
        return (uint8_t)((y >> 8) & 0x0F);
    case 0x06:
        return (uint8_t)(y & 0xFF);
    case 0x07: /* pressure (best effort) */
        return s->touch_pressed ? 0x40 : 0;
    case 0xA6:
        return 0x01;
    case 0xA7:
        return 0xB6; /* CST816D ChipID (CST816S 0xB4, CST816T 0xB5) */
    case 0xA8:
        return 0xB5; /* ProjID: stock driver reads this as "chip id" */
    case 0xA9:
        return 0x01; /* FwVersion */
    default:
        return 0;
    }
}

static uint64_t sl6801_i2c_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    uint64_t v = 0;

    switch (offset) {
    case 0x04:
        /* no busy/error bits: every poll completes immediately */
        v = 0;
        break;
    case 0x0C:
        v = sl6801_cst816d_reg(s, s->i2c_reg + s->i2c_pos);
        s->i2c_pos++;
        break;
    case 0x10:
        v = 0;
        break;
    default:
        v = 0;
        break;
    }
    sl6801_trace_mmio(s, "i2c", offset, v, size, false);
    return v;
}

static void sl6801_i2c_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    SL6801MachineState *s = opaque;

    sl6801_trace_mmio(s, "i2c", offset, value, size, true);
    if (offset == 0x08) {
        /*
         * 0x2A/0x2B are the CST816D 7-bit address with the R/W bit; the
         * next non-address byte is the register pointer.
         */
        if ((value & 0xFF) != 0x2A && (value & 0xFF) != 0x2B) {
            s->i2c_reg = value & 0xFF;
            s->i2c_pos = 0;
        }
    }
}

static const MemoryRegionOps sl6801_i2c_ops = {
    .read = sl6801_i2c_read,
    .write = sl6801_i2c_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/*
 * Legacy 0x40011000 scratch window: early bring-up treated this address as a
 * USB stub, but the SL6801 USB device controller is at 0x40040000.  Keep the
 * window inert (all registers read zero, writes ignored) so any stray access
 * from old profiles cannot fault.
 */
static uint64_t sl6801_usb_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    uint64_t v = 0;

    sl6801_trace_mmio(s, "usb-legacy", offset, v, size, false);
    return v;
}

static void sl6801_usb_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    SL6801MachineState *s = opaque;

    sl6801_trace_mmio(s, "usb-legacy", offset, value, size, true);
}

static const MemoryRegionOps sl6801_usb_ops = {
    .read = sl6801_usb_read,
    .write = sl6801_usb_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/*
 * SL6801 USB 2.0 full-speed device controller (0x40040000) and
 * host-side USB channel.
 *
 * The SL6801 uses an Inventra/MUSB-style peripheral controller for its
 * mass-storage card-reader mode.  The register map recovered from the
 * stock ROM is:
 *
 *   0x00 FADDR            0x01 POWER (bit6 = SOFT_CONN)
 *   0x02 INTRTX           0x04 INTRRX
 *   0x06 INTRTXE          0x08 INTRRXE
 *   0x0a INTRUSB          0x0b INTRUSBE
 *   0x0c FRAME            0x0e INDEX
 *   0x0f TESTMODE
 *   0x10 TXMAXP (indexed) 0x12 TXCSR / CSR0
 *   0x14 RXMAXP (indexed) 0x16 RXCSR
 *   0x18 COUNT0/RXCOUNT
 *   0x20 + ep*4 FIFO0..3  (32-bit data window; 4 FIFO lanes per endpoint)
 *   0x200 DMA interrupt status (read to clear)
 *   0x204 + ch*0x10 DMA control/address/length (three channels)
 *   0x300/0x304 PHY/charger control, 0x308 event status (W1C, IRQ43)
 *
 * The controller implements the MUSB peripheral CSR semantics used by
 * the mask-ROM USB stack (PIO and DMA bulk transfers, EP0 control
 * transfers), and a small emulated host that drives enumeration and
 * Bulk-Only Transport / SCSI commands.  The host can be controlled via
 * an optional chardev socket (see docs/usb.md).
 */


#define SL6801_USB_NUM_EP       4
#define SL6801_USB_FIFO_SIZE    512
#define SL6801_USB_MAXP_FS      64

/* Controller interrupt bits (MUSB). */
#define USB_INTR_SUSPEND        0x01
#define USB_INTR_RESUME         0x02
#define USB_INTR_RESET          0x04
#define USB_INTR_SOF            0x08
#define USB_INTR_CONNECT        0x10
#define USB_INTR_DISCONNECT     0x20

/* CSR0 / TXCSR bits. */
#define USB_CSR0_RXPKTRDY       0x0001
#define USB_CSR0_TXPKTRDY       0x0002
#define USB_CSR0_SENTSTALL      0x0004
#define USB_CSR0_DATAEND        0x0008
#define USB_CSR0_SETUPEND       0x0010
#define USB_CSR0_SENDSTALL      0x0020
#define USB_CSR0_SVDRXPKTRDY    0x0040
#define USB_CSR0_SVDSETUPEND    0x0080
#define USB_CSR0_FLUSHFIFO      0x0100

/* EP1+ TXCSR: TXPKTRDY is bit 0 (FIFONOTEMPTY is bit 1, read-only).  EP0
 * reuses the same register as CSR0, where TXPKTRDY is bit 1. */
#define USB_TXCSR_TXPKTRDY      0x0001
#define USB_TXCSR_FIFONOTEMPTY  0x0002
#define USB_TXCSR_FLUSHFIFO     0x0008
#define USB_TXCSR_CLRDATATOG    0x0040
#define USB_TXCSR_DMAENAB       0x1000
#define USB_TXCSR_AUTOSET       0x8000

/* RXCSR bits. */
#define USB_RXCSR_RXPKTRDY      0x0001
#define USB_RXCSR_FIFOFULL      0x0002
#define USB_RXCSR_FLUSHFIFO     0x0010
#define USB_RXCSR_CLRDATATOG    0x0080

/* POWER bit. */
#define USB_POWER_SOFTCONN      0x40

/* DMA control register bits. */
#define USB_DMA_CTRL_START      0x0001
#define USB_DMA_CTRL_TX         0x0002

#define SL6801_USB_CTL_TIMEOUT_MS   2000
#define SL6801_USB_BOT_TIMEOUT_MS   12000
#define SL6801_USB_HOST_POLL_NS     500000ULL
/* Full-speed bulk carries at most 19 x 64-byte transactions per 1 ms
 * frame (1.216 MB/s).  A 20 us poll lets the guest refill EP1 promptly
 * while the per-packet slot token below enforces the wire-rate ceiling. */
#define SL6801_USB_BULK_POLL_NS      20000ULL
#define SL6801_USB_BULK_SLOT_NS      52632ULL
#define SL6801_USB_SOF_PERIOD_NS    1000000ULL

/* Host / BOT state. */
enum {
    USBH_OFF = 0,
    USBH_DETECT,          /* initial attach: SOF only (PC-arrival) */
    USBH_DEBOUNCE,        /* reconnect: wait before bus reset */
    USBH_RESET_DELAY,     /* bus reset issued, let firmware settle */
    USBH_CONTROL,         /* control transfer in progress */
    USBH_ENUMERATED,      /* ready for BOT command */
    USBH_BOT,             /* BOT transaction in progress */
};

enum {
    CTLP_SEND = 0,
    CTLP_WAIT,
    CTLP_IN,
};

enum {
    BOTP_CBW = 0,
    BOTP_DATA_IN,
    BOTP_DATA_OUT,
    BOTP_CSW,
};

/* Enumeration request sequence. */
enum {
    ENUM_DEV_DESC = 0,
    ENUM_SET_ADDRESS,
    ENUM_CFG_DESC,
    ENUM_STR_BASE,
    ENUM_SET_CONFIG = ENUM_STR_BASE + 6,
    ENUM_DONE,
};

static void sl6801_usb_irq_update(SL6801MachineState *s);
static void sl6801_usb_host_tick(void *opaque);
static void sl6801_usb_host_sof_tick(void *opaque);
static void sl6801_usb_host_attach_check(SL6801MachineState *s, uint64_t now);
static void sl6801_usb_host_abort_cmd(SL6801MachineState *s, const char *why);
static void usb_host_chr_read(void *opaque, const uint8_t *buf, int size);
static void usb_host_chr_event(void *opaque, QEMUChrEvent event);

static int usb_host_chr_can_read(void *opaque)
{
    return 4096;
}

/* ------------------------------------------------------------------ */
/* Controller helpers                                                 */
/* ------------------------------------------------------------------ */

static inline uint16_t usb_rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t usb_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void usb_wr16(uint8_t *p, uint16_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
}

static inline void usb_wr32(uint8_t *p, uint32_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
    p[2] = (v >> 16) & 0xff;
    p[3] = (v >> 24) & 0xff;
}

static void usb_ep_clear_fifo(SL6801UsbEp *e)
{
    e->tx_len = 0;
    e->tx_pos = 0;
    e->rx_len = 0;
    e->rx_pos = 0;
}

static void usb_ep_reset(SL6801UsbEp *e)
{
    uint16_t txmaxp = e->txmaxp;
    uint16_t rxmaxp = e->rxmaxp;

    memset(e, 0, sizeof(*e));
    /* Endpoint max packet registers survive a bus reset (the firmware
     * reprograms them anyway, but keeping them avoids transient NAKs). */
    e->txmaxp = txmaxp;
    e->rxmaxp = rxmaxp;
}

static void sl6801_usb_irq_update(SL6801MachineState *s)
{
    bool main_irq = ((s->usb4_intrusb & s->usb4_intrusbe) != 0) ||
                    ((s->usb4_intrtx & s->usb4_intrtxe) != 0) ||
                    ((s->usb4_intrrx & s->usb4_intrrxe) != 0);
    bool phy_irq = (s->usb4_reg[0x308] & 0x03) != 0;

    if (s->usb4_irq[0]) {
        qemu_set_irq(s->usb4_irq[0], main_irq);
    }
    if (s->usb4_irq[1]) {
        qemu_set_irq(s->usb4_irq[1], s->usb4_dma_status != 0);
    }
    if (s->usb4_irq[2]) {
        qemu_set_irq(s->usb4_irq[2], phy_irq);
    }
}

static void sl6801_usb_bus_reset(SL6801MachineState *s)
{
    unsigned i;

    s->usb4_faddr = 0;
    s->usb4_intrtx = 0;
    s->usb4_intrrx = 0;
    s->usb4_index = 0;
    for (i = 0; i < SL6801_USB_NUM_EP; i++) {
        usb_ep_reset(&s->usb_ep[i]);
    }
    for (i = 0; i < 3; i++) {
        s->usb4_dma_active[i] = false;
        s->usb4_dma_remaining[i] = 0;
        s->usb4_dma_tx[i] = false;
        s->usb4_dma_ep[i] = 0;
        if (s->usb4_dma_mem[i * 0x10] & USB_DMA_CTRL_START) {
            s->usb4_dma_mem[i * 0x10] &= ~USB_DMA_CTRL_START;
        }
    }
    s->usb4_dma_status = 0;
    s->usb4_intrusb |= USB_INTR_RESET;
    sl6801_usb_irq_update(s);
}

static void usb_dma_start(SL6801MachineState *s, int ch)
{
    uint8_t *base = &s->usb4_dma_mem[ch * 0x10];
    uint16_t ctrl = usb_rd16(base);
    uint32_t addr = usb_rd32(base + 4);
    uint32_t len = usb_rd32(base + 8);

    s->usb4_dma_active[ch] = false;
    s->usb4_dma_remaining[ch] = len;
    s->usb4_dma_tx[ch] = (ctrl & USB_DMA_CTRL_TX) != 0;
    s->usb4_dma_ep[ch] = (ctrl >> 4) & 0xf;
    /* Store the current address in a side field: reuse the last word of
     * the per-channel register block is not possible (it is the length),
     * so keep the running address in usb4_dma_addr[]. */
    s->usb4_dma_addr[ch] = addr;
    if (len == 0) {
        /* Zero-length DMA completes immediately. */
        base[0] &= ~USB_DMA_CTRL_START;
        s->usb4_dma_status |= (1u << ch);
        sl6801_usb_irq_update(s);
        return;
    }
    s->usb4_dma_active[ch] = true;
}

static void usb_dma_cancel(SL6801MachineState *s, int ch)
{
    s->usb4_dma_active[ch] = false;
    s->usb4_dma_remaining[ch] = 0;
    s->usb4_dma_mem[ch * 0x10] &= ~USB_DMA_CTRL_START;
}

static void usb_csr0_write(SL6801MachineState *s, uint16_t value)
{
    SL6801UsbEp *e = &s->usb_ep[0];
    uint16_t old = e->txcsr;
    uint16_t v = value;
    bool flush = (v & USB_CSR0_FLUSHFIFO) != 0;
    bool clear_rx = (v & USB_CSR0_SVDRXPKTRDY) != 0;
    bool clear_setup = (v & USB_CSR0_SVDSETUPEND) != 0;
    uint16_t rw;

    v &= ~(USB_CSR0_FLUSHFIFO | USB_CSR0_SVDRXPKTRDY |
           USB_CSR0_SVDSETUPEND);
    rw = v & ~USB_CSR0_RXPKTRDY;   /* RXPKTRDY is status/action only */

    /* Preserve RXPKTRDY status unless the software acknowledged it. */
    e->txcsr = (old & USB_CSR0_RXPKTRDY) | rw;
    if (flush) {
        usb_ep_clear_fifo(e);
        e->txcsr &= ~(USB_CSR0_TXPKTRDY | USB_CSR0_RXPKTRDY |
                      USB_CSR0_DATAEND);
    }
    if (clear_rx) {
        e->txcsr &= ~USB_CSR0_RXPKTRDY;
    }
    if (clear_setup) {
        e->txcsr &= ~USB_CSR0_SETUPEND;
    }
    /* SENDSTALL sets SENTSTALL and is self-clearing in the written value. */
    if (e->txcsr & USB_CSR0_SENDSTALL) {
        e->txcsr |= USB_CSR0_SENTSTALL;
        e->txcsr &= ~USB_CSR0_SENDSTALL;
    }
    if (value & USB_CSR0_SVDSETUPEND) {
        e->txcsr &= ~USB_CSR0_SETUPEND;
    }
    (void)old;
}

static void usb_txcsr_write(SL6801MachineState *s, int ep, uint16_t value)
{
    SL6801UsbEp *e = &s->usb_ep[ep];
    uint16_t v = value;

    if (v & USB_TXCSR_FLUSHFIFO) {
        e->tx_len = 0;
        e->tx_pos = 0;
        v &= ~(USB_TXCSR_FLUSHFIFO | USB_TXCSR_TXPKTRDY |
               USB_TXCSR_FIFONOTEMPTY);
    }
    if (v & USB_TXCSR_CLRDATATOG) {
        v &= ~USB_TXCSR_CLRDATATOG;
    }
    e->txcsr = v;
    if ((v & USB_TXCSR_TXPKTRDY) && e->tx_len > 0) {
        e->txcsr |= USB_TXCSR_FIFONOTEMPTY;
    }
}

static void usb_rxcsr_write(SL6801MachineState *s, int ep, uint16_t value)
{
    SL6801UsbEp *e = &s->usb_ep[ep];
    uint16_t v = value;
    uint16_t old = e->rxcsr;

    if (v & USB_RXCSR_FLUSHFIFO) {
        e->rx_len = 0;
        e->rx_pos = 0;
        old &= ~(USB_RXCSR_RXPKTRDY | USB_RXCSR_FIFOFULL);
        v &= ~USB_RXCSR_FLUSHFIFO;
    }
    if (v & USB_RXCSR_CLRDATATOG) {
        v &= ~USB_RXCSR_CLRDATATOG;
    }
    if (!(v & USB_RXCSR_RXPKTRDY)) {
        old &= ~USB_RXCSR_RXPKTRDY;
    }
    /* RXPKTRDY is a hardware status bit, not set by a register write. */
    e->rxcsr = (old & USB_RXCSR_RXPKTRDY) |
               (v & ~(USB_RXCSR_RXPKTRDY | USB_RXCSR_FIFOFULL));
}

static uint64_t sl6801_usb4_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    uint64_t v = 0;
    unsigned i;

    if (size == 0 || offset >= 0x1000) {
        return 0;
    }

    /* Endpoint FIFO data ports: 0x20 + ep*4, 4 byte lanes per endpoint.
     * Every bus access consumes/produces 'size' bytes from the selected
     * endpoint's RX FIFO regardless of the lane offset. */
    if (offset >= 0x20 && offset < 0x20 + SL6801_USB_NUM_EP * 4) {
        int ep = (offset - 0x20) >> 2;
        SL6801UsbEp *e = &s->usb_ep[ep];
        for (i = 0; i < size; i++) {
            uint8_t b = 0;
            if (e->rx_pos < e->rx_len) {
                b = e->rx_fifo[e->rx_pos];
            }
            e->rx_pos++;
            v |= (uint64_t)b << (8 * i);
        }
        return v;
    }

    /* DMA register window 0x204..0x233. */
    if (offset >= 0x204 && offset < 0x234) {
        for (i = 0; i < size && offset + i < 0x234; i++) {
            v |= (uint64_t)s->usb4_dma_mem[offset - 0x204 + i] << (8 * i);
        }
        return v;
    }

    switch (offset) {
    case 0x00:
        v = s->usb4_faddr;
        break;
    case 0x01:
        v = s->usb4_power;
        break;
    case 0x02: {
        unsigned shift = (offset - 0x02) * 8;
        uint16_t ret = (uint16_t)(s->usb4_intrtx >> shift);
        unsigned nbits = size * 8;
        uint16_t mask = nbits >= 16 ? 0xffff : (uint16_t)((1u << nbits) - 1);
        v = ret & mask;
        s->usb4_intrtx &= ~(uint16_t)(mask << shift);
        sl6801_usb_irq_update(s);
        break;
    }
    case 0x03: {
        v = (s->usb4_intrtx >> 8) & 0xff;
        s->usb4_intrtx &= ~0xff00;
        sl6801_usb_irq_update(s);
        break;
    }
    case 0x04: {
        uint16_t mask = size >= 2 ? 0xffff : 0x00ff;
        v = s->usb4_intrrx & mask;
        s->usb4_intrrx &= ~mask;
        sl6801_usb_irq_update(s);
        break;
    }
    case 0x05:
        v = (s->usb4_intrrx >> 8) & 0xff;
        s->usb4_intrrx &= ~0xff00;
        sl6801_usb_irq_update(s);
        break;
    case 0x06:
        v = size >= 2 ? s->usb4_intrtxe : (s->usb4_intrtxe & 0xff);
        break;
    case 0x07:
        v = (s->usb4_intrtxe >> 8) & 0xff;
        break;
    case 0x08:
        v = size >= 2 ? s->usb4_intrrxe : (s->usb4_intrrxe & 0xff);
        break;
    case 0x09:
        v = (s->usb4_intrrxe >> 8) & 0xff;
        break;
    case 0x0a:
        v = s->usb4_intrusb;
        /* INTRUSB is read-to-clear. */
        s->usb4_intrusb = 0;
        sl6801_usb_irq_update(s);
        break;
    case 0x0b:
        v = s->usb4_intrusbe;
        break;
    case 0x0c:
        /* The stock USB manager uses FRAME as a host heartbeat: it treats
         * three identical samples as a PC disconnect.  A real frame number
         * advances every 1 ms; our host core supplies a new sample whenever
         * the firmware reads it while the PC is attached, and freezes it
         * after detach so the disconnect detector still fires. */
        if (s->usb_host_attached) {
            s->usb4_frame = (s->usb4_frame + 1) & 0x7ff;
        }
        v = size >= 2 ? s->usb4_frame : (s->usb4_frame & 0xff);
        break;
    case 0x0d:
        v = (s->usb4_frame >> 8) & 0xff;
        break;
    case 0x0e:
        v = s->usb4_index;
        break;
    case 0x0f:
        v = s->usb4_testmode;
        break;
    case 0x200:
        /* DMA interrupt status is read-to-clear. */
        v = s->usb4_dma_status & (size >= 2 ? 0xffff : 0xff);
        s->usb4_dma_status &= ~(uint8_t)v;
        sl6801_usb_irq_update(s);
        break;
    case 0x201:
        v = 0;
        break;
    default:
        if (offset >= 0x10 && offset < 0x20) {
            int ep = s->usb4_index & 0x3;
            SL6801UsbEp *e = &s->usb_ep[ep];
            hwaddr sub = offset - 0x10;
            switch (sub) {
            case 0x00:
                v = size >= 2 ? e->txmaxp : (e->txmaxp & 0xff);
                break;
            case 0x01:
                v = (e->txmaxp >> 8) & 0xff;
                break;
            case 0x02:
                v = size >= 2 ? e->txcsr : (e->txcsr & 0xff);
                break;
            case 0x03:
                v = (e->txcsr >> 8) & 0xff;
                break;
            case 0x04:
                v = size >= 2 ? e->rxmaxp : (e->rxmaxp & 0xff);
                break;
            case 0x05:
                v = (e->rxmaxp >> 8) & 0xff;
                break;
            case 0x06:
                v = size >= 2 ? e->rxcsr : (e->rxcsr & 0xff);
                break;
            case 0x07:
                v = (e->rxcsr >> 8) & 0xff;
                break;
            case 0x08:
                v = ep == 0 ? (e->rx_len & 0xffff) :
                              (size >= 2 ? e->rx_len : (e->rx_len & 0xff));
                break;
            case 0x09:
                v = (e->rx_len >> 8) & 0xff;
                break;
            default:
                v = 0;
                break;
            }
            break;
        }
        /* Generic byte storage (PHY/charger regs, reserved space). */
        for (i = 0; i < size && offset + i < 0x1000; i++) {
            v |= (uint64_t)s->usb4_reg[offset + i] << (8 * i);
        }
        break;
    }

    return v;
}

static void sl6801_usb4_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    SL6801MachineState *s = opaque;
    unsigned i;

    if (size == 0 || offset >= 0x1000) {
        return;
    }

    if (offset >= 0x20 && offset < 0x20 + SL6801_USB_NUM_EP * 7) {
        /* FIFO write port (0x20 + ep*4, any lane 0..3). */
        int ep = (offset - 0x20) >> 2;
        SL6801UsbEp *e = &s->usb_ep[ep];
        for (i = 0; i < size; i++) {
            if (e->tx_len < SL6801_USB_FIFO_SIZE) {
                e->tx_fifo[e->tx_len++] = (value >> (8 * i)) & 0xff;
            }
        }
        if (ep != 0 && e->tx_len > 0) {
            e->txcsr |= USB_TXCSR_FIFONOTEMPTY;
        }
        return;
    }

    if (offset >= 0x204 && offset < 0x234) {
        int ch = (offset - 0x204) / 0x10;
        uint16_t old_ctrl = usb_rd16(&s->usb4_dma_mem[ch * 0x10]);
        for (i = 0; i < size && offset + i < 0x234; i++) {
            s->usb4_dma_mem[offset - 0x204 + i] = (value >> (8 * i)) & 0xff;
        }
        if (ch >= 0 && ch < 3) {
            uint16_t new_ctrl = usb_rd16(&s->usb4_dma_mem[ch * 0x10]);
            if (new_ctrl & USB_DMA_CTRL_START) {
                usb_dma_start(s, ch);
            } else if (old_ctrl & USB_DMA_CTRL_START) {
                usb_dma_cancel(s, ch);
            }
        }
        return;
    }

    switch (offset) {
    case 0x00:
        s->usb4_faddr = value & 0x7f;
        return;
    case 0x01: {
        uint8_t old = s->usb4_power;
        s->usb4_power = value & 0xff;
        if ((old ^ s->usb4_power) & USB_POWER_SOFTCONN) {
            sl6801_usb_host_attach_check(s,
                qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
        }
        return;
    }
    case 0x02:
        s->usb4_intrtx &= ~(uint16_t)value;
        sl6801_usb_irq_update(s);
        return;
    case 0x04:
        s->usb4_intrrx &= ~(uint16_t)value;
        sl6801_usb_irq_update(s);
        return;
    case 0x06:
        if (size >= 2) {
            s->usb4_intrtxe = value & 0xffff;
        } else {
            s->usb4_intrtxe = (s->usb4_intrtxe & 0xff00) | (value & 0xff);
        }
        sl6801_usb_irq_update(s);
        return;
    case 0x08:
        if (size >= 2) {
            s->usb4_intrrxe = value & 0xffff;
        } else {
            s->usb4_intrrxe = (s->usb4_intrrxe & 0xff00) | (value & 0xff);
        }
        sl6801_usb_irq_update(s);
        return;
    case 0x0a:
        s->usb4_intrusb &= ~(value & 0xff);
        sl6801_usb_irq_update(s);
        return;
    case 0x0b:
        s->usb4_intrusbe = value & 0xff;
        sl6801_usb_irq_update(s);
        return;
    case 0x0e:
        s->usb4_index = value & 0xf;
        return;
    case 0x0f:
        s->usb4_testmode = value & 0xff;
        return;
    case 0x200:
        /* W1C in case software tries to acknowledge. */
        s->usb4_dma_status &= ~(value & 0xff);
        sl6801_usb_irq_update(s);
        return;
    case 0x304: {
        uint32_t old = (uint32_t)s->usb4_reg[0x304] |
                       ((uint32_t)s->usb4_reg[0x305] << 8) |
                       ((uint32_t)s->usb4_reg[0x306] << 16) |
                       ((uint32_t)s->usb4_reg[0x307] << 24);
        uint32_t neu = (size >= 4) ? (uint32_t)value :
            ((old & ~(((1ULL << (8 * size)) - 1) << 0)) | (uint32_t)value);
        for (i = 0; i < size && 0x304 + i < 0x308; i++) {
            s->usb4_reg[0x304 + i] = (value >> (8 * i)) & 0xff;
        }
        if ((neu & 1) && !(old & 1)) {
            s->usb4_reg[0x308] |= 0x01;
        }
        sl6801_usb_irq_update(s);
        return;
    }
    case 0x308: {
        uint8_t clr = value & 0x07;
        s->usb4_reg[0x308] &= (uint8_t)~clr;
        if (size >= 2) {
            s->usb4_reg[0x309] &= (uint8_t)~((value >> 8) & 0x07);
        }
        sl6801_usb_irq_update(s);
        return;
    }
    default:
        break;
    }

    if (offset >= 0x10 && offset < 0x20) {
        int ep = s->usb4_index & 0x3;
        SL6801UsbEp *e = &s->usb_ep[ep];
        hwaddr sub = offset - 0x10;

        switch (sub) {
        case 0x00:
        case 0x01: {
            uint16_t nv = size >= 2 ? (uint16_t)value :
                (uint16_t)(((sub & 1) ? (value & 0xff) << 8 : value & 0xff) |
                           ((sub & 1) ? (e->txmaxp & 0xff) :
                            (e->txmaxp & 0xff00)));
            e->txmaxp = nv;
            return;
        }
        case 0x02:
        case 0x03: {
            uint16_t nv = e->txcsr;
            if (size >= 2) {
                nv = value & 0xffff;
            } else if (sub == 0x02) {
                nv = (nv & 0xff00) | (value & 0xff);
            } else {
                nv = (nv & 0x00ff) | ((value & 0xff) << 8);
            }
            if (ep == 0) {
                usb_csr0_write(s, nv);
            } else {
                usb_txcsr_write(s, ep, nv);
            }
            return;
        }
        case 0x04:
        case 0x05: {
            uint16_t nv = size >= 2 ? (uint16_t)value :
                (uint16_t)(((sub & 1) ? (value & 0xff) << 8 : value & 0xff) |
                           ((sub & 1) ? (e->rxmaxp & 0xff) :
                            (e->rxmaxp & 0xff00)));
            e->rxmaxp = nv;
            return;
        }
        case 0x06:
        case 0x07: {
            uint16_t nv = e->rxcsr;
            if (size >= 2) {
                nv = value & 0xffff;
            } else if (sub == 0x06) {
                nv = (nv & 0xff00) | (value & 0xff);
            } else {
                nv = (nv & 0x00ff) | ((value & 0xff) << 8);
            }
            usb_rxcsr_write(s, ep, nv);
            return;
        }
        default:
            return;
        }
    }

    /* Generic read/write storage (PHY/charger regs, reserved registers). */
    for (i = 0; i < size && offset + i < 0x1000; i++) {
        s->usb4_reg[offset + i] = (value >> (8 * i)) & 0xff;
    }
}

static const MemoryRegionOps sl6801_usb4_ops = {
    .read = sl6801_usb4_read,
    .write = sl6801_usb4_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* Device-side host transaction primitives                             */
/* ------------------------------------------------------------------ */

static void usb_host_ep0_setup(SL6801MachineState *s, const uint8_t setup[8])
{
    SL6801UsbEp *e = &s->usb_ep[0];

    memcpy(e->rx_fifo, setup, 8);
    e->rx_len = 8;
    e->rx_pos = 0;
    e->tx_len = 0;
    e->tx_pos = 0;
    e->txcsr &= ~(USB_CSR0_TXPKTRDY | USB_CSR0_DATAEND |
                  USB_CSR0_SENTSTALL | USB_CSR0_SETUPEND);
    e->txcsr |= USB_CSR0_RXPKTRDY;
    s->usb4_intrtx |= 1u << 0;
    sl6801_usb_irq_update(s);
}

/*
 * Host IN token on EP0.  Returns 1 if a packet was transferred (possibly a
 * zero-length status packet), 0 if the endpoint NAKs.  *dataend is true if
 * the device had DATAEND set on this packet (last data packet of an IN
 * transfer).  *status_in is true for a zero-length status IN packet.
 */
static int usb_host_ep0_in(SL6801MachineState *s, uint8_t *buf, int maxlen,
                           int *out_len, bool *dataend, bool *status_in)
{
    SL6801UsbEp *e = &s->usb_ep[0];

    if (e->txcsr & USB_CSR0_TXPKTRDY) {
        int n = e->tx_len - e->tx_pos;
        if (n < 0) {
            n = 0;
        }
        if (n > maxlen) {
            n = maxlen;
        }
        memcpy(buf, e->tx_fifo + e->tx_pos, n);
        e->tx_pos += n;
        if (e->tx_pos >= e->tx_len) {
            e->tx_len = 0;
            e->tx_pos = 0;
        }
        *out_len = n;
        *dataend = (e->txcsr & USB_CSR0_DATAEND) != 0;
        *status_in = false;
        e->txcsr &= ~(USB_CSR0_TXPKTRDY | USB_TXCSR_FIFONOTEMPTY);
        if (*dataend) {
            e->txcsr &= ~USB_CSR0_DATAEND;
            s->usb_ep0_status_out_pending = true;
        }
        s->usb4_intrtx |= 1u << 0;
        sl6801_usb_irq_update(s);
        return 1;
    }
    if (e->txcsr & USB_CSR0_DATAEND) {
        /* Control write / no-data status stage: zero-length IN packet. */
        e->txcsr &= ~USB_CSR0_DATAEND;
        *out_len = 0;
        *dataend = false;
        *status_in = true;
        s->usb4_intrtx |= 1u << 0;
        sl6801_usb_irq_update(s);
        return 1;
    }
    return 0;
}

static void usb_host_ep0_status_out(SL6801MachineState *s)
{
    s->usb_ep0_status_out_pending = false;
}

static int usb_dev_host_ep_out(SL6801MachineState *s, int ep,
                               const uint8_t *data, int len)
{
    SL6801UsbEp *e = &s->usb_ep[ep];

    /* Bulk DMA RX (EP1, channel 0): the controller writes OUT payloads
     * straight into guest RAM and raises the DMA completion interrupt when
     * the programmed length has been received. */
    if (ep == 1 && s->usb4_dma_active[0] && !s->usb4_dma_tx[0] &&
        s->usb4_dma_ep[0] == 1 && s->usb4_dma_remaining[0] > 0) {
        uint32_t chunk = (uint32_t)len;
        if (chunk > s->usb4_dma_remaining[0]) {
            chunk = s->usb4_dma_remaining[0];
        }
        if (chunk != (uint32_t)len) {
            return 0;
        }
        address_space_write(&address_space_memory, s->usb4_dma_addr[0],
                            MEMTXATTRS_UNSPECIFIED, data, chunk);
        s->usb4_dma_addr[0] += chunk;
        s->usb4_dma_remaining[0] -= chunk;
        if (s->usb4_dma_remaining[0] == 0) {
            s->usb4_dma_active[0] = false;
            s->usb4_dma_mem[0] &= ~USB_DMA_CTRL_START;
            s->usb4_dma_status |= 0x01;
            e->rxcsr &= ~(USB_RXCSR_RXPKTRDY | USB_RXCSR_FIFOFULL);
            sl6801_usb_irq_update(s);
        }
        return 1;
    }

    if (ep == 0) {
        if (e->txcsr & USB_CSR0_RXPKTRDY) {
            return 0;
        }
        if (len > (int)sizeof(e->rx_fifo)) {
            len = sizeof(e->rx_fifo);
        }
        memcpy(e->rx_fifo, data, len);
        e->rx_len = len;
        e->rx_pos = 0;
        e->txcsr |= USB_CSR0_RXPKTRDY;
        s->usb4_intrtx |= 1u << 0;
        sl6801_usb_irq_update(s);
        return 1;
    }
    if (e->rxcsr & USB_RXCSR_RXPKTRDY) {
        return 0;       /* NAK while previous packet is unserviced */
    }
    if (ep != 0 && (e->rxcsr & ~(USB_RXCSR_RXPKTRDY | USB_RXCSR_FIFOFULL))) {
        /* The stock firmware leaves DMA/auto-set RX control bits set after
         * a bulk OUT DMA and clears them while re-arming the PIO path for
         * the next CBW.  A real controller NAKs OUT tokens until that
         * configuration is done; accepting a packet into the FIFO early
         * lets the firmware's re-arm write clear RXPKTRDY and lose it. */
        return 0;
    }
    if (len > (int)sizeof(e->rx_fifo)) {
        len = sizeof(e->rx_fifo);
    }
    memcpy(e->rx_fifo, data, len);
    e->rx_len = len;
    e->rx_pos = 0;
    e->rxcsr |= USB_RXCSR_RXPKTRDY;
    e->rxcsr &= ~USB_RXCSR_FIFOFULL;
    s->usb4_intrrx |= 1u << ep;
    sl6801_usb_irq_update(s);
    return 1;
}

static int usb_dev_host_ep_in(SL6801MachineState *s, int ep,
                              uint8_t *buf, int maxlen, int *out_len)
{
    SL6801UsbEp *e = &s->usb_ep[ep];

    if (ep == 0) {
        bool dataend = false, status_in = false;
        return usb_host_ep0_in(s, buf, maxlen, out_len, &dataend, &status_in);
    }

    if (e->txcsr & USB_TXCSR_TXPKTRDY) {
        int n = e->tx_len;
        if (n > e->txmaxp && e->txmaxp) {
            n = e->txmaxp;
        }
        if (n > maxlen) {
            n = maxlen;
        }
        memcpy(buf, e->tx_fifo, n);
        e->tx_len = 0;
        e->tx_pos = 0;
        e->txcsr &= ~(USB_TXCSR_TXPKTRDY | USB_TXCSR_FIFONOTEMPTY);
        s->usb4_intrtx |= 1u << ep;
        sl6801_usb_irq_update(s);
        *out_len = n;
        return 1;
    }

    /* Bulk DMA TX channel 0 (EP1). */
    if (ep == 1 && s->usb4_dma_active[0] && s->usb4_dma_tx[0] &&
        s->usb4_dma_ep[0] == 1 && s->usb4_dma_remaining[0] > 0) {
        uint8_t pkt[SL6801_USB_MAXP_FS];
        uint32_t chunk = s->usb4_dma_remaining[0];
        if (chunk > SL6801_USB_MAXP_FS) {
            chunk = SL6801_USB_MAXP_FS;
        }
        if (chunk > (uint32_t)maxlen) {
            chunk = maxlen;
        }
        address_space_read(&address_space_memory, s->usb4_dma_addr[0],
                           MEMTXATTRS_UNSPECIFIED, pkt, chunk);
        memcpy(buf, pkt, chunk);
        s->usb4_dma_addr[0] += chunk;
        s->usb4_dma_remaining[0] -= chunk;
        *out_len = chunk;
        if (s->usb4_dma_remaining[0] == 0) {
            s->usb4_dma_active[0] = false;
            s->usb4_dma_mem[0] &= ~USB_DMA_CTRL_START;
            s->usb4_dma_status |= 0x01;
            e->txcsr &= ~(USB_TXCSR_TXPKTRDY | USB_TXCSR_FIFONOTEMPTY |
                          USB_TXCSR_DMAENAB | USB_TXCSR_AUTOSET | 0x0400);
            sl6801_usb_irq_update(s);
        }
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Host-side channel (chardev socket)                                  */
/* ------------------------------------------------------------------ */

static const char *usb_host_state_name(SL6801MachineState *s)
{
    switch (s->usb_host_state) {
    case USBH_OFF: return "off";
    case USBH_DETECT: return "detect";
    case USBH_DEBOUNCE: return "debounce";
    case USBH_RESET_DELAY: return "reset";
    case USBH_CONTROL: return "control";
    case USBH_ENUMERATED: return "enumerated";
    case USBH_BOT: return "bot";
    default: return "?";
    }
}

static void usb_host_reply(SL6801MachineState *s, const char *fmt, ...)
{
    va_list ap;
    GString *str;
    int wr;

    if (!s->usb_chr_ready || !s->usb_chr_open) {
        return;
    }
    str = g_string_new(NULL);
    va_start(ap, fmt);
    g_string_vprintf(str, fmt, ap);
    va_end(ap);
    g_string_append_c(str, '\n');
    wr = qemu_chr_fe_write_all(&s->usb_chr, (const uint8_t *)str->str,
                               str->len);
    (void)wr;
    g_string_free(str, true);
}

static void usb_host_reply_info(SL6801MachineState *s)
{
    GString *dev = g_string_new(NULL);
    GString *cfg = g_string_new(NULL);
    int i;

    for (i = 0; i < s->usb_dev_desc_len; i++) {
        g_string_append_printf(dev, "%02x", s->usb_dev_desc[i]);
    }
    for (i = 0; i < s->usb_cfg_desc_len; i++) {
        g_string_append_printf(cfg, "%02x", s->usb_cfg_desc[i]);
    }
    usb_host_reply(s,
        "INFO state=%s enabled=%d attached=%d enumerated=%d "
        "vid=%04x pid=%04x ep_in=%02x ep_out=%02x maxp=%u busy=%d "
        "product=%s dev=%s cfg=%s botphase=%d botpos=%u",
        usb_host_state_name(s), s->usb_host ? 1 : 0,
        s->usb_host_attached ? 1 : 0, s->usb_host_enumerated ? 1 : 0,
        s->usb_vid, s->usb_pid, s->usb_ep_in, s->usb_ep_out,
        s->usb_ep_maxp, s->usb_cmd_busy ? 1 : 0,
        s->usb_product[0] ? s->usb_product : "-",
        dev->len ? dev->str : "-", cfg->len ? cfg->str : "-",
        s->usb_bot_phase, s->usb_bot_pos);
    g_string_free(dev, true);
    g_string_free(cfg, true);
}

static void usb_host_detach_locked(SL6801MachineState *s)
{
    s->usb_host_attached = false;
    s->usb_host_had_detach = true;
    s->usb_host_enumerated = false;
    s->usb_host_state = USBH_OFF;
    s->usb_ctl_done = false;
    s->usb_ctl_ok = false;
    if (s->usb_cmd_busy) {
        sl6801_usb_host_abort_cmd(s, "disconnected");
    }
    if (s->usb_host) {
        fprintf(stderr, "sl6801-usbhost: detach\n");
    }
}

static void usb_host_attach_locked(SL6801MachineState *s, uint64_t now)
{
    s->usb_host_attached = true;
    s->usb_ctl_done = false;
    s->usb_ctl_ok = false;
    if (!s->usb_host_had_detach) {
        s->usb_host_state = USBH_DETECT;
        fprintf(stderr, "sl6801-usbhost: attach (PC-arrival detect)\n");
    } else {
        s->usb_host_state = USBH_DEBOUNCE;
        s->usb_host_next_ms = now + 20;
        s->usb_host_enumerated = false;
        fprintf(stderr, "sl6801-usbhost: attach (enumerating)\n");
    }
}

static void sl6801_usb_host_attach_check(SL6801MachineState *s, uint64_t now)
{
    bool want = s->usb_host && (s->pmu_reg[0x2A] & 0x04) &&
                (s->usb4_power & USB_POWER_SOFTCONN);

    if (want && !s->usb_host_attached) {
        usb_host_attach_locked(s, now);
    } else if (!want && s->usb_host_attached) {
        usb_host_detach_locked(s);
    }
}

static void sl6801_usb_host_sof_tick(void *opaque)
{
    SL6801MachineState *s = opaque;
    uint64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (s->usb_host_attached) {
        s->usb4_frame = (s->usb4_frame + 1) & 0x7ff;
        s->usb4_intrusb |= USB_INTR_SOF;
        sl6801_usb_irq_update(s);
    }
    if (s->usb4_sof_timer) {
        timer_mod(s->usb4_sof_timer, now_ns + SL6801_USB_SOF_PERIOD_NS);
    }
}

/* ---- Control transfer engine ---- */

static void usb_host_ctl_start(SL6801MachineState *s, const uint8_t setup[8],
                               uint64_t now)
{
    memcpy(s->usb_ctl_setup, setup, 8);
    s->usb_ctl_phase = CTLP_SEND;
    s->usb_ctl_len = 0;
    s->usb_ctl_max = sizeof(s->usb_ctl_buf);
    s->usb_ctl_start_ms = now;
    s->usb_ctl_done = false;
    s->usb_ctl_ok = false;
    s->usb_ctl_expect_in = ((setup[0] & 0x80) != 0) &&
                            (usb_rd16(setup + 6) != 0);
}

static void usb_host_ctl_tick(SL6801MachineState *s, uint64_t now)
{
    SL6801UsbEp *e = &s->usb_ep[0];
    uint16_t wlen = usb_rd16(s->usb_ctl_setup + 6);

    if (now > s->usb_ctl_start_ms + SL6801_USB_CTL_TIMEOUT_MS) {
        s->usb_ctl_done = true;
        s->usb_ctl_ok = false;
        return;
    }

    if (s->usb_ctl_phase == CTLP_SEND) {
        if (e->txcsr & USB_CSR0_RXPKTRDY) {
            return;
        }
        usb_host_ep0_setup(s, s->usb_ctl_setup);
        s->usb_ctl_phase = CTLP_WAIT;
        return;
    }

    if (e->txcsr & USB_CSR0_SENTSTALL) {
        /* Endpoint stall: clear and report an error for this request. */
        e->txcsr &= ~USB_CSR0_SENTSTALL;
        s->usb_ctl_done = true;
        s->usb_ctl_ok = false;
        return;
    }

    if (s->usb_ctl_expect_in) {
        if (s->usb_ctl_phase == CTLP_WAIT) {
            if (e->txcsr & USB_CSR0_TXPKTRDY) {
                s->usb_ctl_phase = CTLP_IN;
            } else if (e->txcsr & USB_CSR0_DATAEND) {
                /* No data but device asked for status IN. */
                uint8_t tmp[8];
                int n = 0;
                bool de = false, si = false;
                if (usb_host_ep0_in(s, tmp, sizeof(tmp), &n, &de, &si)) {
                    s->usb_ctl_done = true;
                    s->usb_ctl_ok = true;
                }
            }
            return;
        }
        if (s->usb_ctl_phase == CTLP_IN) {
            uint8_t pkt[64];
            int n = 0;
            bool de = false, si = false;
            if (!usb_host_ep0_in(s, pkt, sizeof(pkt), &n, &de, &si)) {
                return;
            }
            if (n > 0) {
                int room = s->usb_ctl_max - s->usb_ctl_len;
                if (n > room) {
                    n = room;
                }
                if (n > 0) {
                    memcpy(s->usb_ctl_buf + s->usb_ctl_len, pkt, n);
                    s->usb_ctl_len += n;
                }
            }
            if (de) {
                usb_host_ep0_status_out(s);
                s->usb_ctl_done = true;
                s->usb_ctl_ok = (s->usb_ctl_len > 0 || wlen == 0);
            } else if (si) {
                s->usb_ctl_done = true;
                s->usb_ctl_ok = true;
            } else if (n < 64 && s->usb_ctl_len >= (int)wlen) {
                /* Defensive: some devices omit DATAEND on exact-size data. */
                usb_host_ep0_status_out(s);
                s->usb_ctl_done = true;
                s->usb_ctl_ok = true;
            }
            return;
        }
        return;
    }

    /* Control transfer without a data-in stage (no data or control OUT). */
    if (e->txcsr & USB_CSR0_TXPKTRDY) {
        uint8_t pkt[64];
        int n = 0;
        bool de = false, si = false;
        if (usb_host_ep0_in(s, pkt, sizeof(pkt), &n, &de, &si)) {
            if (de) {
                usb_host_ep0_status_out(s);
                s->usb_ctl_done = true;
                s->usb_ctl_ok = true;
            } else if (si) {
                s->usb_ctl_done = true;
                s->usb_ctl_ok = true;
            }
        }
        return;
    }
    if (e->txcsr & USB_CSR0_DATAEND) {
        uint8_t pkt[64];
        int n = 0;
        bool de = false, si = false;
        if (usb_host_ep0_in(s, pkt, sizeof(pkt), &n, &de, &si)) {
            s->usb_ctl_done = true;
            s->usb_ctl_ok = true;
        }
    }
}

/* ---- BOT / SCSI state ---- */

static void usb_bot_free_cmd(SL6801MachineState *s)
{
    g_free(s->usb_cmd_out);
    s->usb_cmd_out = NULL;
    s->usb_cmd_out_len = 0;
    g_free(s->usb_cmd_inbuf);
    s->usb_cmd_inbuf = NULL;
    s->usb_cmd_inbuf_len = 0;
    s->usb_cmd_inbuf_cap = 0;
}

static void sl6801_usb_host_abort_cmd(SL6801MachineState *s, const char *why)
{
    if (s->usb_cmd_busy) {
        fprintf(stderr, "sl6801-usbhost: BOT aborted (%s)\n", why);
    }
    if (!s->usb_cmd_busy) {
        return;
    }
    usb_bot_free_cmd(s);
    s->usb_cmd_busy = false;
    if (s->usb_host_state == USBH_BOT) {
        s->usb_host_state = USBH_ENUMERATED;
    }
    usb_host_reply(s, "ERR %s", why);
}

static void usb_bot_finish(SL6801MachineState *s, uint64_t now)
{
    const uint8_t *csw = s->usb_bot_csw;
    uint32_t sig = usb_rd32(csw);
    uint32_t tag = usb_rd32(csw + 4);
    uint32_t residue = usb_rd32(csw + 8);
    uint8_t status = csw[12];
    GString *resp = g_string_new(NULL);
    int i;

    (void)now;
    if (s->usb_bot_csw_len < 13 || sig != 0x53425355u ||
        tag != s->usb_cmd_tag) {
        usb_host_reply(s, "ERR bot csw (sig=%08x tag=%08x/%08x len=%d)",
                       sig, tag, s->usb_cmd_tag, s->usb_bot_csw_len);
        usb_bot_free_cmd(s);
        s->usb_cmd_busy = false;
        s->usb_host_state = USBH_ENUMERATED;
        g_string_free(resp, true);
        return;
    }

    g_string_append_printf(resp, "OK status=%u residue=%u data=", status,
                           residue);
    if (s->usb_cmd_inbuf && s->usb_cmd_inbuf_len > 0) {
        for (i = 0; i < (int)s->usb_cmd_inbuf_len; i++) {
            g_string_append_printf(resp, "%02x", s->usb_cmd_inbuf[i]);
        }
    }
    fprintf(stderr, "sl6801-usbhost: BOT op=%02x len=%u dir=%s status=%u residue=%u\n",
            s->usb_cmd_cdb[0], s->usb_cmd_inbuf_len, s->usb_cmd_in ? "in" : "out",
            status, residue);

    usb_bot_free_cmd(s);
    s->usb_cmd_busy = false;
    s->usb_host_state = USBH_ENUMERATED;
    /* Give the device firmware time to service the CSW TX completion,
     * finish any SD callback work and re-arm its CBW receive path.  Host
     * MSC software in practice also takes time to parse the CSW and issue
     * the next SCSI command. */
    s->usb_bot_ready_ms = now + 100;
    usb_host_reply(s, "%s", resp->str);
    g_string_free(resp, true);
}

static void usb_bot_start(SL6801MachineState *s, uint64_t now)
{
    uint8_t *cbw = s->usb_bot_cbw;

    s->usb_cmd_tag++;
    memset(s->usb_bot_cbw, 0, 31);
    usb_wr32(cbw + 0, 0x43425355u);
    usb_wr32(cbw + 4, s->usb_cmd_tag);
    usb_wr32(cbw + 8, s->usb_cmd_data_len);
    cbw[12] = s->usb_cmd_in ? 0x80 : 0x00;
    cbw[13] = 0; /* LUN 0 */
    cbw[14] = s->usb_cmd_cdb_len;
    memcpy(cbw + 15, s->usb_cmd_cdb, s->usb_cmd_cdb_len);
    s->usb_bot_phase = BOTP_CBW;
    s->usb_bot_pos = 0;
    s->usb_bot_csw_len = 0;
    s->usb_bot_start_ms = now;
    s->usb_bulk_start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->usb_bulk_packets = 0;
    s->usb_host_state = USBH_BOT;
    s->usb_ctl_done = false;
}

static bool usb_bot_bulk_slot_ready(SL6801MachineState *s, uint64_t now_ns)
{
    uint64_t allowed;

    if (now_ns < s->usb_bulk_start_ns) {
        return false;
    }
    allowed = (now_ns - s->usb_bulk_start_ns) / SL6801_USB_BULK_SLOT_NS + 1u;
    return s->usb_bulk_packets < allowed;
}

static void usb_host_bot_tick(SL6801MachineState *s, uint64_t now)
{
    uint64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (now > s->usb_bot_start_ms + SL6801_USB_BOT_TIMEOUT_MS) {
        sl6801_usb_host_abort_cmd(s, "bot timeout");
        return;
    }

    switch (s->usb_bot_phase) {
    case BOTP_CBW:
        if (now < s->usb_bot_ready_ms) {
            break;
        }
        if (usb_dev_host_ep_out(s, 1, s->usb_bot_cbw, 31)) {
            if (s->usb_cmd_data_len > 0) {
                s->usb_bot_phase = s->usb_cmd_in ? BOTP_DATA_IN :
                                                     BOTP_DATA_OUT;
                s->usb_bulk_start_ns = now_ns;
                s->usb_bulk_packets = 0;
            } else {
                s->usb_bot_phase = BOTP_CSW;
            }
            s->usb_bot_pos = 0;
        }
        break;
    case BOTP_DATA_IN:
        if (s->usb_bot_pos >= s->usb_cmd_data_len) {
            s->usb_bot_phase = BOTP_CSW;
            break;
        } else {
            uint8_t pkt[64];
            int n = 0;
            int maxp = s->usb_ep_maxp ? s->usb_ep_maxp : 64;
            if (!usb_bot_bulk_slot_ready(s, now_ns)) {
                break;
            }
            if (!usb_dev_host_ep_in(s, 1, pkt, maxp, &n)) {
                break;
            }
            s->usb_bulk_packets++;
            if (n > 0) {
                uint32_t room = s->usb_cmd_data_len - s->usb_bot_pos;
                uint32_t take = (uint32_t)n;
                if (take > room) {
                    take = room;
                }
                if (s->usb_cmd_inbuf &&
                    s->usb_bot_pos + take <= s->usb_cmd_inbuf_cap) {
                    memcpy(s->usb_cmd_inbuf + s->usb_bot_pos, pkt, take);
                    if (s->usb_bot_pos + take > s->usb_cmd_inbuf_len) {
                        s->usb_cmd_inbuf_len = s->usb_bot_pos + take;
                    }
                }
                s->usb_bot_pos += take;
            }
            if (s->usb_bot_pos >= s->usb_cmd_data_len ||
                n == 0 || n < maxp) {
                s->usb_bot_phase = BOTP_CSW;
            }
        }
        break;
    case BOTP_DATA_OUT:
        if (s->usb_bot_pos >= s->usb_cmd_data_len) {
            s->usb_bot_phase = BOTP_CSW;
            break;
        } else {
            uint32_t rem = s->usb_cmd_data_len - s->usb_bot_pos;
            int maxp = s->usb_ep_maxp ? s->usb_ep_maxp : 64;
            int chunk = rem > (uint32_t)maxp ? maxp : (int)rem;
            if (!usb_bot_bulk_slot_ready(s, now_ns)) {
                break;
            }
            if (usb_dev_host_ep_out(s, 1,
                                    s->usb_cmd_out + s->usb_bot_pos, chunk)) {
                s->usb_bulk_packets++;
                s->usb_bot_pos += chunk;
            }
        }
        break;
    case BOTP_CSW:
        if (s->usb_bot_csw_len < 13) {
            uint8_t pkt[64];
            int n = 0;
            int maxp = s->usb_ep_maxp ? s->usb_ep_maxp : 64;
            if (!usb_dev_host_ep_in(s, 1, pkt, maxp, &n)) {
                break;
            }
            if (n > 0) {
                int room = 13 - s->usb_bot_csw_len;
                if (n > room) {
                    n = room;
                }
                memcpy(s->usb_bot_csw + s->usb_bot_csw_len, pkt, n);
                s->usb_bot_csw_len += n;
            }
        }
        if (s->usb_bot_csw_len >= 13) {
            usb_bot_finish(s, now);
        }
        break;
    default:
        break;
    }
}

/* ---- Enumeration ---- */

static void usb_host_enum_issue(SL6801MachineState *s, uint64_t now)
{
    uint8_t setup[8] = { 0 };
    int step = s->usb_enum_step;

    if (step == ENUM_DEV_DESC) {
        setup[0] = 0x80; setup[1] = 0x06;
        setup[2] = 0x00; setup[3] = 0x01;   /* DEVICE */
        setup[7] = 18;
    } else if (step == ENUM_SET_ADDRESS) {
        setup[0] = 0x00; setup[1] = 0x05;
        setup[2] = 0x01;                    /* address 1 */
    } else if (step == ENUM_CFG_DESC) {
        setup[0] = 0x80; setup[1] = 0x06;
        setup[2] = 0x00; setup[3] = 0x02;   /* CONFIGURATION */
        setup[7] = 64;
    } else if (step >= ENUM_STR_BASE && step < ENUM_STR_BASE + 6) {
        int idx = step - ENUM_STR_BASE;
        setup[0] = 0x80; setup[1] = 0x06;
        setup[2] = idx; setup[3] = 0x03;    /* STRING */
        setup[4] = 0x09; setup[5] = 0x04;   /* English (US) */
        setup[7] = 64;
    } else if (step == ENUM_SET_CONFIG) {
        setup[0] = 0x00; setup[1] = 0x09;
        setup[2] = 0x01;                    /* configuration 1 */
    } else {
        return;
    }
    usb_host_ctl_start(s, setup, now);
    s->usb_host_state = USBH_CONTROL;
}

static void usb_host_enum_process_string(SL6801MachineState *s, int idx,
                                         const uint8_t *buf, int len)
{
    char tmp[64];
    int i, o = 0;

    if (len < 2 || buf[1] != 3) {
        fprintf(stderr, "sl6801-usbhost: string[%d] invalid (len=%d)\n",
                idx, len);
        return;
    }
    for (i = 2; i + 1 < len && o < (int)sizeof(tmp) - 1; i += 2) {
        uint16_t ch = buf[i] | ((uint16_t)buf[i + 1] << 8);
        tmp[o++] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '?';
    }
    tmp[o] = 0;
    if (idx == 2) {
        g_strlcpy(s->usb_product, tmp, sizeof(s->usb_product));
    }
    fprintf(stderr, "sl6801-usbhost: string[%d]=\"%s\" (%d bytes)\n",
            idx, tmp, len);
}

static void usb_host_enum_next(SL6801MachineState *s, uint64_t now)
{
    int step = s->usb_enum_step;
    bool ok = s->usb_ctl_ok;
    bool string_step = (step >= ENUM_STR_BASE &&
                        step < ENUM_STR_BASE + 6);

    if (!ok && !string_step) {
        fprintf(stderr, "sl6801-usbhost: enumeration failed at step %d\n",
                step);
        s->usb_host_state = USBH_DETECT;
        s->usb_host_enumerated = false;
        return;
    }

    switch (step) {
    case ENUM_DEV_DESC:
        if (!ok || s->usb_ctl_len < 18 || s->usb_ctl_buf[1] != 1) {
            fprintf(stderr, "sl6801-usbhost: bad device descriptor\n");
            s->usb_host_state = USBH_DETECT;
            return;
        }
        memcpy(s->usb_dev_desc, s->usb_ctl_buf, 18);
        s->usb_dev_desc_len = 18;
        s->usb_vid = usb_rd16(s->usb_dev_desc + 8);
        s->usb_pid = usb_rd16(s->usb_dev_desc + 10);
        fprintf(stderr,
                "sl6801-usbhost: device vid=%04x pid=%04x maxp0=%u\n",
                s->usb_vid, s->usb_pid, s->usb_dev_desc[7]);
        break;
    case ENUM_SET_ADDRESS:
        break;
    case ENUM_CFG_DESC: {
        int pos = 0;
        int total;
        if (!ok || s->usb_ctl_len < 9 || s->usb_ctl_buf[1] != 2) {
            fprintf(stderr, "sl6801-usbhost: bad config descriptor\n");
            s->usb_host_state = USBH_DETECT;
            return;
        }
        total = usb_rd16(s->usb_ctl_buf + 2);
        if (total > s->usb_ctl_len) {
            total = s->usb_ctl_len;
        }
        if (total > (int)sizeof(s->usb_cfg_desc)) {
            total = sizeof(s->usb_cfg_desc);
        }
        memcpy(s->usb_cfg_desc, s->usb_ctl_buf, total);
        s->usb_cfg_desc_len = total;
        while (pos + 2 <= total) {
            int blen = s->usb_cfg_desc[pos];
            int btype = s->usb_cfg_desc[pos + 1];
            if (blen < 2 || pos + blen > total) {
                break;
            }
            if (btype == 5 && blen >= 7) { /* endpoint */
                uint8_t addr = s->usb_cfg_desc[pos + 2];
                uint16_t maxp = usb_rd16(&s->usb_cfg_desc[pos + 4]);
                if (addr & 0x80) {
                    s->usb_ep_in = addr;
                } else {
                    s->usb_ep_out = addr;
                }
                if (maxp && maxp < 0x800) {
                    s->usb_ep_maxp = maxp;
                }
            }
            pos += blen;
        }
        fprintf(stderr,
                "sl6801-usbhost: config total=%d ep_in=%02x ep_out=%02x maxp=%u\n",
                total, s->usb_ep_in, s->usb_ep_out, s->usb_ep_maxp);
        if (s->usb_ep_in != 0x81 || s->usb_ep_out != 0x01 ||
            s->usb_ep_maxp == 0) {
            fprintf(stderr, "sl6801-usbhost: unexpected bulk endpoints\n");
        }
        break;
    }
    default:
        if (string_step) {
            int idx = step - ENUM_STR_BASE;
            if (ok) {
                usb_host_enum_process_string(s, idx, s->usb_ctl_buf,
                                             s->usb_ctl_len);
            } else {
                fprintf(stderr,
                        "sl6801-usbhost: string[%d] request failed\n", idx);
            }
        }
        break;
    }

    s->usb_enum_step++;
    if (s->usb_enum_step >= ENUM_DONE) {
        s->usb_host_enumerated = true;
        s->usb_host_state = USBH_ENUMERATED;
        s->usb_cmd_tag = 0;
        fprintf(stderr, "sl6801-usbhost: enumeration complete\n");
        return;
    }
    usb_host_enum_issue(s, now);
}

static void usb_host_enum_start(SL6801MachineState *s, uint64_t now)
{
    s->usb_enum_step = ENUM_DEV_DESC;
    s->usb_host_enumerated = false;
    s->usb_vid = 0;
    s->usb_pid = 0;
    s->usb_ep_in = 0;
    s->usb_ep_out = 0;
    s->usb_ep_maxp = 0;
    s->usb_dev_desc_len = 0;
    s->usb_cfg_desc_len = 0;
    s->usb_product[0] = 0;
    usb_host_enum_issue(s, now);
}

static void sl6801_usb_host_tick(void *opaque)
{
    SL6801MachineState *s = opaque;
    uint64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    uint64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    /* Retry attaching the chardev if it was not ready in machine init. */
    if (!s->usb_chr_ready && s->usb_host_chardev &&
        s->usb_host_chardev[0]) {
        Chardev *chr = qemu_chr_find(s->usb_host_chardev);
        if (chr) {
            Error *err = NULL;
            if (qemu_chr_fe_init(&s->usb_chr, chr, &err)) {
                s->usb_chr_ready = true;
                qemu_chr_fe_set_handlers(&s->usb_chr,
                                         usb_host_chr_can_read,
                                         usb_host_chr_read,
                                         usb_host_chr_event,
                                         NULL, s, NULL, true);
            } else {
                error_free(err);
            }
        }
    }

    sl6801_usb_host_attach_check(s, now);

    if (s->usb_host_attached) {
        switch (s->usb_host_state) {
        case USBH_DEBOUNCE:
            if (now >= s->usb_host_next_ms) {
                fprintf(stderr, "sl6801-usbhost: bus reset\n");
                sl6801_usb_bus_reset(s);
                s->usb_host_next_ms = now + 25;
                s->usb_host_state = USBH_RESET_DELAY;
            }
            break;
        case USBH_RESET_DELAY:
            if (now >= s->usb_host_next_ms) {
                usb_host_enum_start(s, now);
            }
            break;
        case USBH_CONTROL:
            usb_host_ctl_tick(s, now);
            if (s->usb_ctl_done) {
                s->usb_ctl_done = false;
                usb_host_enum_next(s, now);
            }
            break;
        case USBH_ENUMERATED:
            /* Nothing to do; commands arrive through the chardev. */
            break;
        case USBH_BOT:
            usb_host_bot_tick(s, now);
            break;
        default:
            break;
        }
    }

    if (s->usb4_host_timer) {
        uint64_t poll_ns = SL6801_USB_HOST_POLL_NS;
        /* Full-speed bulk can carry up to 19 x 64-byte transactions per
         * 1 ms frame.  Poll faster only while a BOT data phase is active;
         * configuration/enumeration/idle keeps the light 0.5 ms cadence. */
        if (s->usb_host_state == USBH_BOT &&
            (s->usb_bot_phase == BOTP_DATA_IN ||
             s->usb_bot_phase == BOTP_DATA_OUT)) {
            poll_ns = SL6801_USB_BULK_POLL_NS;
        }
        timer_mod(s->usb4_host_timer, now_ns + poll_ns);
    }
}

/* ---- Chardev line protocol ---- */

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static uint8_t *hex_decode(const char *text, size_t *out_len)
{
    size_t len = strlen(text);
    uint8_t *out;
    size_t i;

    if (len & 1) {
        return NULL;
    }
    out = g_malloc(len / 2 + 1);
    for (i = 0; i < len; i += 2) {
        int hi = hex_nibble(text[i]);
        int lo = hex_nibble(text[i + 1]);
        if (hi < 0 || lo < 0) {
            g_free(out);
            return NULL;
        }
        out[i / 2] = (uint8_t)((hi << 4) | lo);
    }
    *out_len = len / 2;
    return out;
}

static void usb_host_infer_transfer(const uint8_t *cdb, int cdb_len,
                                    bool has_dataout, uint32_t dataout_len,
                                    uint32_t *len, bool *is_in,
                                    char *err, size_t errlen)
{
    uint8_t op = cdb_len > 0 ? cdb[0] : 0;
    *len = 0;
    *is_in = true;

    switch (op) {
    case 0x00: /* TEST UNIT READY */
    case 0x1e: /* PREVENT ALLOW MEDIUM REMOVAL */
    case 0x35: /* SYNCHRONIZE CACHE(10) */
        *len = 0;
        *is_in = true;
        break;
    case 0x03: /* REQUEST SENSE */
    case 0x12: /* INQUIRY */
    case 0x1a: /* MODE SENSE(6) */
        if (cdb_len < 5) {
            g_strlcpy(err, "short CDB", errlen);
            return;
        }
        *len = cdb[4];
        *is_in = true;
        break;
    case 0x25: /* READ CAPACITY(10) */
        *len = 8;
        *is_in = true;
        break;
    case 0x28: /* READ(10) */
    case 0x2a: /* WRITE(10) */ {
        uint32_t blocks;
        if (cdb_len < 9) {
            g_strlcpy(err, "short CDB", errlen);
            return;
        }
        blocks = ((uint32_t)cdb[7] << 8) | cdb[8];
        if (blocks > 1024) {
            g_strlcpy(err, "transfer too large (max 1024 blocks)", errlen);
            return;
        }
        *len = blocks * 512u;
        *is_in = (op == 0x28);
        break;
    }
    case 0x5a: /* MODE SENSE(10) */
        if (cdb_len < 9) {
            g_strlcpy(err, "short CDB", errlen);
            return;
        }
        *len = ((uint32_t)cdb[7] << 8) | cdb[8];
        *is_in = true;
        break;
    default:
        if (has_dataout) {
            *len = dataout_len;
            *is_in = false;
        } else {
            *len = 0;
            *is_in = true;
        }
        break;
    }

    if (has_dataout && *is_in && *len > 0 && dataout_len > 0) {
        g_strlcpy(err, "data-out supplied for IN command", errlen);
        return;
    }
    if (!*is_in && dataout_len != *len) {
        g_strlcpy(err, "data-out length does not match CDB", errlen);
        return;
    }
    if (*is_in && *len > 512u * 1024u) {
        g_strlcpy(err, "IN transfer too large", errlen);
        return;
    }
    (void)has_dataout;
}

static bool usb_host_queue_scsi(SL6801MachineState *s, const uint8_t *cdb,
                                int cdb_len, const uint8_t *dataout,
                                uint32_t dataout_len, bool has_dataout)
{
    uint32_t len = 0;
    bool is_in = true;
    char err[64] = { 0 };
    uint64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);

    if (!s->usb_host_enumerated || s->usb_host_state != USBH_ENUMERATED) {
        usb_host_reply(s, "ERR NOT_ENUMERATED");
        return false;
    }
    if (s->usb_cmd_busy) {
        usb_host_reply(s, "ERR BUSY");
        return false;
    }
    if (cdb_len < 1 || cdb_len > 16) {
        usb_host_reply(s, "ERR invalid CDB length");
        return false;
    }
    usb_host_infer_transfer(cdb, cdb_len, has_dataout, dataout_len, &len,
                            &is_in, err, sizeof(err));
    if (err[0]) {
        usb_host_reply(s, "ERR %s", err);
        return false;
    }

    memset(s->usb_cmd_cdb, 0, sizeof(s->usb_cmd_cdb));
    memcpy(s->usb_cmd_cdb, cdb, cdb_len);
    s->usb_cmd_cdb_len = cdb_len;
    s->usb_cmd_data_len = len;
    s->usb_cmd_in = is_in;
    s->usb_cmd_inbuf = NULL;
    s->usb_cmd_inbuf_cap = 0;
    s->usb_cmd_inbuf_len = 0;
    s->usb_cmd_out = NULL;
    s->usb_cmd_out_len = 0;

    if (is_in && len > 0) {
        s->usb_cmd_inbuf = g_malloc0(len);
        s->usb_cmd_inbuf_cap = len;
    }
    if (!is_in && len > 0) {
        s->usb_cmd_out = g_malloc0(len);
        memcpy(s->usb_cmd_out, dataout, len);
        s->usb_cmd_out_len = len;
    }
    s->usb_cmd_busy = true;
    usb_bot_start(s, now);
    return true;
}

static void usb_host_process_line(SL6801MachineState *s, char *line)
{
    char *p = line;
    gchar **tok = NULL;
    char err[96] = { 0 };

    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (!*p) {
        return;
    }
    tok = g_strsplit_set(p, " \t\r\n", -1);
    if (!tok[0]) {
        g_strfreev(tok);
        return;
    }

    if (!g_ascii_strcasecmp(tok[0], "INFO")) {
        usb_host_reply_info(s);
    } else if (!g_ascii_strcasecmp(tok[0], "SCSI")) {
        uint8_t *cdb = NULL, *dataout = NULL;
        size_t cdb_len = 0, dataout_len = 0;
        bool has_dataout = false;

        if (!tok[1]) {
            usb_host_reply(s, "ERR usage: SCSI <cdbhex> [dataouthex]");
            goto out;
        }
        cdb = hex_decode(tok[1], &cdb_len);
        if (!cdb || cdb_len < 1 || cdb_len > 16) {
            g_free(cdb);
            usb_host_reply(s, "ERR invalid CDB hex");
            goto out;
        }
        if (tok[2] && strcmp(tok[2], "-") != 0) {
            dataout = hex_decode(tok[2], &dataout_len);
            if (!dataout) {
                g_free(cdb);
                usb_host_reply(s, "ERR invalid data-out hex");
                goto out;
            }
            has_dataout = true;
        }
        usb_host_queue_scsi(s, cdb, cdb_len, dataout, dataout_len,
                            has_dataout);
        g_free(cdb);
        g_free(dataout);
    } else if (!g_ascii_strcasecmp(tok[0], "READ")) {
        uint8_t *cdb = NULL;
        unsigned long lba, blocks;
        char *end1 = NULL, *end2 = NULL;

        if (!tok[1] || !tok[2]) {
            usb_host_reply(s, "ERR usage: READ <lba> <blocks>");
            goto out;
        }
        lba = strtoul(tok[1], &end1, 0);
        blocks = strtoul(tok[2], &end2, 0);
        if (!end1 || *end1 || !end2 || *end2 || blocks == 0 ||
            blocks > 1024 || lba > 0xffffffffUL) {
            usb_host_reply(s, "ERR invalid READ arguments");
            goto out;
        }
        cdb = g_malloc0(10);
        cdb[0] = 0x28;
        cdb[2] = (lba >> 24) & 0xff;
        cdb[3] = (lba >> 16) & 0xff;
        cdb[4] = (lba >> 8) & 0xff;
        cdb[5] = lba & 0xff;
        cdb[7] = (blocks >> 8) & 0xff;
        cdb[8] = blocks & 0xff;
        usb_host_queue_scsi(s, cdb, 10, NULL, 0, false);
        g_free(cdb);
    } else if (!g_ascii_strcasecmp(tok[0], "WRITE")) {
        uint8_t *cdb = NULL, *data = NULL;
        size_t data_len = 0;
        unsigned long lba;
        char *end1 = NULL;
        unsigned long blocks;

        if (!tok[1] || !tok[2]) {
            usb_host_reply(s, "ERR usage: WRITE <lba> <datahex>");
            goto out;
        }
        lba = strtoul(tok[1], &end1, 0);
        data = hex_decode(tok[2], &data_len);
        if (!end1 || *end1 || !data || data_len == 0 ||
            (data_len % 512) != 0 || lba > 0xffffffffUL) {
            g_free(data);
            usb_host_reply(s, "ERR invalid WRITE arguments");
            goto out;
        }
        blocks = data_len / 512;
        if (blocks > 1024) {
            g_free(data);
            usb_host_reply(s, "ERR write too large");
            goto out;
        }
        cdb = g_malloc0(10);
        cdb[0] = 0x2a;
        cdb[2] = (lba >> 24) & 0xff;
        cdb[3] = (lba >> 16) & 0xff;
        cdb[4] = (lba >> 8) & 0xff;
        cdb[5] = lba & 0xff;
        cdb[7] = (blocks >> 8) & 0xff;
        cdb[8] = blocks & 0xff;
        usb_host_queue_scsi(s, cdb, 10, data, data_len, true);
        g_free(cdb);
        g_free(data);
    } else if (!g_ascii_strcasecmp(tok[0], "INQUIRY")) {
        uint8_t cdb[6] = { 0x12, 0, 0, 0, 36, 0 };
        usb_host_queue_scsi(s, cdb, 6, NULL, 0, false);
    } else if (!g_ascii_strcasecmp(tok[0], "CAPACITY")) {
        uint8_t cdb[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        usb_host_queue_scsi(s, cdb, 10, NULL, 0, false);
    } else if (!g_ascii_strcasecmp(tok[0], "TESTUNIT")) {
        uint8_t cdb[6] = { 0x00, 0, 0, 0, 0, 0 };
        usb_host_queue_scsi(s, cdb, 6, NULL, 0, false);
    } else {
        usb_host_reply(s, "ERR unknown command");
    }

out:
    if (tok) {
        g_strfreev(tok);
    }
    (void)err;
}

static void usb_host_chr_read(void *opaque, const uint8_t *buf, int size)
{
    SL6801MachineState *s = opaque;

    if (!s->usb_rx) {
        s->usb_rx = g_string_new(NULL);
    }
    g_string_append_len(s->usb_rx, (const char *)buf, size);
    for (;;) {
        char *nl = memchr(s->usb_rx->str, '\n', s->usb_rx->len);
        size_t pos;
        char *line;

        if (!nl) {
            break;
        }
        pos = (size_t)(nl - s->usb_rx->str);
        line = g_strndup(s->usb_rx->str, pos);
        g_string_erase(s->usb_rx, 0, pos + 1);
        usb_host_process_line(s, line);
        g_free(line);
    }
    if (s->usb_rx->len > 1024 * 1024) {
        g_string_truncate(s->usb_rx, 0);
        usb_host_reply(s, "ERR line too long");
    }
}

static void usb_host_chr_event(void *opaque, QEMUChrEvent event)
{
    SL6801MachineState *s = opaque;

    if (event == CHR_EVENT_OPENED) {
        s->usb_chr_open = true;
        if (s->usb_rx) {
            g_string_truncate(s->usb_rx, 0);
        }
        fprintf(stderr, "sl6801-usbhost: channel connected\n");
    } else if (event == CHR_EVENT_CLOSED) {
        s->usb_chr_open = false;
        fprintf(stderr, "sl6801-usbhost: channel disconnected\n");
    }
}

static uint64_t sl6801_core_read(void *opaque, hwaddr offset, unsigned size)
{
    /* 0x4000000C: core/context id.  CPU0 sees 0. */
    return 0;
}

static uint64_t sl6801_core1_read(void *opaque, hwaddr offset, unsigned size)
{
    /* 0x4000000C in CPU1's private container: context id 1. */
    return 1;
}

static void sl6801_core1_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    SL6801MachineState *s = opaque;

    sl6801_trace_mmio(s, "core1", offset, value, size, true);
}

static const MemoryRegionOps sl6801_core1_ops = {
    .read = sl6801_core1_read,
    .write = sl6801_core1_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/* 0x40000060: context-2 ready/control word written by the CPU1 entry. */
static uint64_t sl6801_ctx2_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;
    return s->ctx2_ready;
}

static void sl6801_ctx2_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    SL6801MachineState *s = opaque;
    s->ctx2_ready = value;
}

static const MemoryRegionOps sl6801_ctx2_ops = {
    .read = sl6801_ctx2_read,
    .write = sl6801_ctx2_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/*
 * CPU1 research release.
 *
 * The single-core profile parks CPU1 in WFI at 0x20000300 and never
 * releases it.  A port that installs its own context-2 entry point writes
 * the vector at 0x30000600 (the same value the real ROM reset path loads).
 * Model the missing hardware release: when that vector differs from the
 * stock 0xCF8A61, wake CPU1 and jump to it.  Stock firmware never changes
 * the value, so its behaviour and host CPU usage are unchanged.
 */
static void sl6801_cpu1_release_tick(void *opaque)
{
    SL6801MachineState *s = opaque;
    uint8_t *p = memory_region_get_ram_ptr(&s->ctx2_regs);
    uint32_t vector = p ? ldl_le_p(p) : 0;

    if (!s->cpu1_released && vector != 0 && vector != 0x00CF8A61u &&
        sl6801_cpu1_gate0_enabled(s)) {
        CPUState *cs = CPU(s->armv7m2.cpu);

        cs->halted = 0;
        cpu_set_pc(cs, vector);
        qemu_cpu_kick(cs);
        s->cpu1_released = true;
        fprintf(stderr, "sl6801: CPU1 released at 0x%08x\n",
                (unsigned)vector);
    }

    timer_mod(s->cpu1_release_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 10);
}

static void sl6801_core_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    SL6801MachineState *s = opaque;
    sl6801_trace_mmio(s, "core", offset, value, size, true);
}

static const MemoryRegionOps sl6801_core_ops = {
    .read = sl6801_core_read,
    .write = sl6801_core_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static uint64_t sl6801_rcc_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801MachineState *s = opaque;

    /* DMA summary status: bit N = channel N completion. */
    if (offset == 0x0c) {
        return s->rcc_dma_status;
    }
    /* Clock gate "ready" bits polled by the ROM clock init. */
    if (offset == 0x08 || offset == 0x10) {
        return 0x10000000;
    }
    return 0;
}

static void sl6801_rcc_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    SL6801MachineState *s = opaque;

    sl6801_trace_mmio(s, "rcc", offset, value, size, true);
    if (offset == 0x0c) {
        /* W1C: the DMA summary handler writes back what it read. */
        s->rcc_dma_status &= ~(uint32_t)value;
        if (!s->rcc_dma_status && s->dma_summary_irq) {
            qemu_irq_lower(s->dma_summary_irq);
        }
    }
}

static uint64_t sl6801_adc_read(void *opaque, hwaddr offset, unsigned size)
{
    /* Battery ADC raw value; tune once the real PMU/ADC model is known. */
    /* 0x9d0 is a hardware semaphore: 0 means free. */
    return 0;
}

static void sl6801_adc_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    SL6801MachineState *s = opaque;
    sl6801_trace_mmio(s, "adc", offset, value, size, true);
}

static const MemoryRegionOps sl6801_adc_ops = {
    .read = sl6801_adc_read,
    .write = sl6801_adc_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static const MemoryRegionOps sl6801_rcc_ops = {
    .read = sl6801_rcc_read,
    .write = sl6801_rcc_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static const MemoryRegionOps sl6801_cpld_ops = {
    .read = sl6801_cpld_read,
    .write = sl6801_cpld_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static const MemoryRegionOps sl6801_console_ops = {
    .read = sl6801_console_read,
    .write = sl6801_console_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static const MemoryRegionOps sl6801_clk_ops = {
    .read = sl6801_clk_read,
    .write = sl6801_clk_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static const MemoryRegionOps sl6801_dwt_ops = {
    .read = sl6801_dwt_read,
    .write = sl6801_dwt_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/* --------------------------------------------------------------------- */
/* Minimal LCD console: a visible welcome screen for GUI bring-up.        */
/* The stock UI itself needs the context-2/high-ROM image (see docs).     */

typedef struct {
    char ch;
    uint8_t col[5];
} SL6801Glyph;

static const SL6801Glyph sl6801_font[] = {
    {'S', {0x46, 0x49, 0x49, 0x49, 0x31}},
    {'M', {0x7F, 0x02, 0x04, 0x02, 0x7F}},
    {'A', {0x7E, 0x11, 0x11, 0x11, 0x7E}},
    {'R', {0x7F, 0x09, 0x19, 0x29, 0x46}},
    {'T', {0x01, 0x01, 0x7F, 0x01, 0x01}},
    {'L', {0x7F, 0x40, 0x40, 0x40, 0x40}},
    {'I', {0x00, 0x41, 0x7F, 0x41, 0x00}},
    {'N', {0x7F, 0x02, 0x0C, 0x10, 0x7F}},
    {'K', {0x7F, 0x08, 0x14, 0x22, 0x41}},
    {'6', {0x3E, 0x49, 0x49, 0x49, 0x32}},
    {'8', {0x36, 0x49, 0x49, 0x49, 0x36}},
    {'0', {0x3E, 0x41, 0x41, 0x41, 0x3E}},
    {'1', {0x00, 0x42, 0x7F, 0x40, 0x00}},
    {'E', {0x7F, 0x49, 0x49, 0x49, 0x41}},
    {'U', {0x7F, 0x40, 0x40, 0x40, 0x7F}},
    {'O', {0x3E, 0x41, 0x41, 0x41, 0x3E}},
    {'W', {0x7F, 0x20, 0x18, 0x20, 0x7F}},
    {'C', {0x3E, 0x41, 0x41, 0x41, 0x22}},
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00}},
};

static const uint8_t *sl6801_glyph(char ch)
{
    for (size_t i = 0; i < ARRAY_SIZE(sl6801_font); i++) {
        if (sl6801_font[i].ch == ch) {
            return sl6801_font[i].col;
        }
    }
    return sl6801_font[ARRAY_SIZE(sl6801_font) - 1].col;
}

static void sl6801_lcd_text(DisplaySurface *srf, const char *text,
                            int x, int y, int scale, uint32_t color)
{
    uint32_t *pixels = (uint32_t *)surface_data(srf);
    int stride = surface_stride(srf) / 4;
    int cx = x;

    for (const char *p = text; *p; p++) {
        const uint8_t *g = sl6801_glyph(*p);
        for (int col = 0; col < 5; col++) {
            for (int row = 0; row < 7; row++) {
                if (g[col] & (1u << row)) {
                    for (int sy = 0; sy < scale; sy++) {
                        for (int sx = 0; sx < scale; sx++) {
                            int px = cx + col * scale + sx;
                            int py = y + row * scale + sy;
                            if (px >= 0 && px < 128 && py >= 0 && py < 160) {
                                pixels[py * stride + px] = color;
                            }
                        }
                    }
                }
            }
        }
        cx += 6 * scale;
    }
}

static void sl6801_lcd_welcome(SL6801MachineState *s)
{
    uint32_t *pixels;
    uint16_t *guest_fb;
    int stride;
    DisplaySurface *srf = s->lcd_surface;

    if (!srf) {
        return;
    }

    pixels = (uint32_t *)surface_data(srf);
    stride = surface_stride(srf) / 4;
    guest_fb = (uint16_t *)memory_region_get_ram_ptr(&s->fb);

    for (int y = 0; y < 160; y++) {
        uint32_t r = 0x10 + ((uint32_t)y * 0x10) / 160;
        uint32_t g = 0x18 + ((uint32_t)y * 0x20) / 160;
        uint32_t b = 0x30 + ((uint32_t)y * 0x30) / 160;
        uint32_t c = (r << 16) | (g << 8) | b;
        uint32_t r5 = r >> 3;
        uint32_t g6 = g >> 2;
        uint32_t b5 = b >> 3;
        uint16_t rgb565 = (r5 << 11) | (g6 << 5) | b5;

        for (int x = 0; x < 128; x++) {
            pixels[y * stride + x] = c;
            guest_fb[y * 128 + x] = rgb565;
        }
    }

    /* Colored accent bars. */
    for (int x = 0; x < 128; x++) {
        pixels[8 * stride + x] = 0x00E0FF;
        pixels[151 * stride + x] = 0x00E0FF;
        guest_fb[8 * 128 + x] = 0x07FF;
        guest_fb[151 * 128 + x] = 0x07FF;
    }

    sl6801_lcd_text(srf, "SMARTLINK", 16, 30, 1, 0xFFFFFF);
    sl6801_lcd_text(srf, "SL6801", 20, 58, 2, 0x00E0FF);
    sl6801_lcd_text(srf, "EMULATOR", 19, 96, 1, 0x80A0C0);
    sl6801_lcd_text(srf, "WELCOME", 25, 118, 1, 0xC0D0E0);

    /* Mirror the text into guest RAM for the Rust/UI bridge. */
    for (int y = 0; y < 160; y++) {
        for (int x = 0; x < 128; x++) {
            uint32_t c = pixels[y * stride + x];
            uint32_t r = ((c >> 16) & 0xff) >> 3;
            uint32_t g = ((c >> 8) & 0xff) >> 2;
            uint32_t b = (c & 0xff) >> 3;
            guest_fb[y * 128 + x] = (r << 11) | (g << 5) | b;
        }
    }
}

static void sl6801_lcd_blank(SL6801MachineState *s)
{
    DisplaySurface *srf = s->lcd_surface;
    uint32_t *pixels;
    uint16_t *guest_fb;
    int stride;

    if (!srf) {
        return;
    }
    pixels = (uint32_t *)surface_data(srf);
    stride = surface_stride(srf) / 4;
    guest_fb = (uint16_t *)memory_region_get_ram_ptr(&s->fb);
    for (int y = 0; y < 160; y++) {
        for (int x = 0; x < 128; x++) {
            pixels[y * stride + x] = 0;
            guest_fb[y * 128 + x] = 0;
        }
    }
    dpy_gfx_update(s->lcd_con, 0, 0, 128, 160);
}

static void sl6801_lcd_gfx_update(void *opaque)
{
    SL6801MachineState *s = opaque;

    if (!s->lcd_con || !s->lcd_surface) {
        return;
    }
    dpy_gfx_update(s->lcd_con, 0, 0, surface_width(s->lcd_surface),
                   surface_height(s->lcd_surface));
}

static const GraphicHwOps sl6801_lcd_gfx_ops = {
    .gfx_update = sl6801_lcd_gfx_update,
};

/*
 * CPLD RTC periodic tick.  Bit 1 of +0x2C is the "one second elapsed"
 * interrupt: the stock dispatcher 0x80D524 calls callback[1], which is
 * sync_rtc (0xD401B0).  That keeps the software clock synced to the RTC
 * hardware independently of the CPU/SysTick frequency.
 */
static void sl6801_rtc_tick(void *opaque)
{
    SL6801MachineState *s = opaque;
    uint32_t status_add = 0x2; /* bit1: second tick */

    if (s->rtc_alarm0_en & 1) {
        if (s->rtc_alarm0 == 0) {
            status_add |= 1;              /* bit0: alarm0 */
            s->rtc_alarm0_en = 0;
        } else {
            s->rtc_alarm0--;
        }
    }
    /* Alarm1: packed wall-clock compare, mask in +0x24 (best effort). */
    if (s->rtc_alarm1_m & 1) {
        time_t now = time(NULL);
        struct tm tmv;

        if (localtime_r(&now, &tmv) != NULL) {
            uint32_t packed = ((uint32_t)(tmv.tm_hour & 0x1f) << 8) |
                              ((uint32_t)(tmv.tm_min & 0x3f) << 16) |
                              (uint32_t)(tmv.tm_sec & 0x3f);
            if (packed == (s->rtc_alarm1 & 0x1f3f3f)) {
                status_add |= 4;          /* bit2: alarm1 */
            }
        }
    }

    s->rtc_status |= status_add;
    if (s->rtc_status != 0) {
        qemu_set_irq(s->rtc_irq, 1);
    }
    timer_mod(s->rtc_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NSEC_PER_SEC);
}

static void sl6801_pmu_irq_release(void *opaque)
{
    SL6801MachineState *s = opaque;

    qemu_set_irq(s->pmu_irq, 0);
}

/*
 * The stock PMU driver installs its handler on NVIC IRQ 3 (see
 * func_0x00804dbc(3,7) in FUN_00d671e0).  Hold the line for one virtual
 * millisecond so the level-sensitive NVIC reliably latches it.
 */
static void sl6801_pmu_irq_pulse(SL6801MachineState *s)
{
    if (!s->pmu_irq || !s->pmu_irq_timer) {
        return;
    }
    qemu_set_irq(s->pmu_irq, 1);
    timer_mod(s->pmu_irq_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000ULL);
}

static void sl6801_pmu_defaults(SL6801MachineState *s)
{
    memset(s->pmu_reg, 0, sizeof(s->pmu_reg));

    /*
     * Values observed in the stock boot log:
     *   pon reason:3d-3d, poff reason:3d
     *   vbus sta:8d-1
     * Register 0x2e is the battery ADC code; 0x55 -> 4004 mV.
     */
    s->pmu_reg[0x2A] = 0x8D; /* bit2: vbus in, as reported by 0xCF9618 */
    s->pmu_reg[0x2E] = 0x55;

    /*
     * Interrupt-mask registers read back as 0xff in the stock boot log
     * ("pmu int mask:ff-ff-ff").  Keep them all-ones; writes only add
     * mask bits.
     */
    s->pmu_reg[0x19] = 0xFF;
    s->pmu_reg[0x1A] = 0xFF;
    s->pmu_reg[0x4B] = 0xFF;

    s->pmu_reg[0x27] = 0x3D;
    s->pmu_reg[0x28] = 0x3D;
    s->pmu_reg[0x29] = 0x3D;

    /* PMU event register 0x30 bit2: vbus present at boot. */
    s->pmu_reg[0x30] = 0x08;
}

/* --------------------------------------------------------------------------
 * ViewTask local-task patch, applied inside QEMU.
 *
 * The stock firmware creates ViewTask as a context-2 remote task.  There is
 * no usable context-2 scheduler in this emulation, so ViewTask is turned into
 * a regular CPU0 RTOS task and fed through a mailbox handle derived from the
 * context-2 path.  The exact byte-level patch set used to live in
 * scripts/m2_tasks_local.gdb; this is the in-QEMU equivalent.
 *
 * Three groups, in this order:
 *   1. static patches (code cave in the 0x00400000 bank + XIP writes).  They
 *      only need the loaded flash/XIP image, so they go in the machine reset
 *      handler before the guest executes anything;
 *   2. RAM patches at 0x0080xxxx.  The bootloader copies that code into SRAM
 *      during boot, so they must be applied only when the task is created;
 *   3. the ViewTask stack descriptor patch (type/entry/priority), which needs
 *      the live SP inside FUN_00cfb29c just before it calls FUN_00d6ca7c.
 *
 * (2) and (3) are applied from an internal breakpoint at 0x00CFB2D0.  QEMU
 * 8.2's cpu_breakpoint_insert() has no callback argument (unlike older
 * releases), so the breakpoint stops the VM in RUN_STATE_DEBUG and a VM state
 * change handler performs the writes and resumes through a bottom half.
 * -------------------------------------------------------------------------- */

#define SL6801_VIEWTASK_TYPE_OFF    0x00u
#define SL6801_VIEWTASK_ENTRY_OFF   0x10u
#define SL6801_VIEWTASK_LOCAL_ENTRY 0x0Cu
#define SL6801_VIEWTASK_PRIO_OFF    0x20u
#define SL6801_VIEWTASK_SEL_OFF     0x54u

/*
 * Firmware profiles.
 *
 * The stock builds are different compilations of the same platform, so the
 * patch sites cannot be shared by address.  A profile is selected at reset
 * by a 32-bit FNV-1a hash of a fixed 256-byte block of XIP code
 * (0x00C0F000) - a block that differs between the touch and the key-only
 * build.  Unknown images get no patches, exactly like custom firmware.
 */
#define SL6801_FW_FP_ADDR  0x00C0F000u
#define SL6801_FW_FP_LEN   256u

typedef struct {
    uint32_t addr;
    uint16_t value;
} SL6801Patch16;

static const SL6801Patch16 sl6801_viewtask_static_patches_touch[] = {
    /*
     * Hybrid code cave at 0x00400100 (unused context-2 bank RAM):
     *   ldr  r3, [r4, #0x54]   ; task selector
     *   cmp  r3, #3
     *   bne  1f
     *   str  r0, [r4, #4]      ; local context
     *   b.w  0xd6cb04          ; -> remote mailbox body
     * 1:
     *   str  r7, [r4, #16]     ; original local store (r7 == 0)
     *   str  r0, [r4, #4]
     *   b.w  0xd6cada          ; -> common tail
     */
    { 0x00400100, 0x6D63 },
    { 0x00400102, 0x2B03 },
    { 0x00400104, 0xD102 },
    { 0x00400106, 0x6060 },
    { 0x00400108, 0xF16C },
    { 0x0040010A, 0x9CFC },
    { 0x0040010C, 0x6127 },
    { 0x0040010E, 0x6060 },
    { 0x00400110, 0xF16C },
    { 0x00400112, 0x9CE3 },
    /* FUN_00d6ca7c local branch: jump to the cave after cfa9d4(). */
    { 0x00D6CAD6, 0xF693 },
    { 0x00D6CAD8, 0x9B13 },
    /* Remote body tail: entry stays in TCB[+0x0C], handle goes to TCB[+8]. */
    { 0x00D6CB2E, 0x6923 },   /* ldr r3, [r4, #16] */
    { 0x00D6CB30, 0x6123 },   /* str r3, [r4, #12] */
    { 0x00D6CB32, 0x60A0 },   /* str r0, [r4, #8] */
    /* FUN_00cfa5ec: skip the context-2 mailbox notify/ack wait. */
    { 0x00CFA680, 0xBF00 },
    { 0x00CFA682, 0xBF00 },
    { 0x00CFA684, 0xBF00 },
    { 0x00CFA686, 0xBF00 },
    { 0x00CFA6A0, 0xE7AC },   /* b.n 0xcfa5fc (return handle) */
    /* trans_send_to_view: deliver for a LOCAL (type 0) target too. */
    { 0x00D42280, 0x2B00 },   /* cmp r3, #0 */
};

/*
 * Key-only firmware (panel GC9106, ADC key ladder, no CST726 touch driver).
 *
 * Every site below was matched from the touch build by code signature (the
 * same function bodies are 0x1060/0x2B0 bytes apart); the runtime RAM
 * mailbox helpers at 0x0080D8xx are byte-identical in both builds, only the
 * XIP addresses and the queue-send target move.
 */
static const SL6801Patch16 sl6801_viewtask_static_patches_key[] = {
    /*
     * Hybrid code cave at 0x00400100:
     *   ldr  r3, [r4, #0x54]   ; task selector
     *   cmp  r3, #3
     *   bne  1f
     *   str  r0, [r4, #4]      ; local context
     *   b.w  0xd6c854          ; -> remote mailbox body
     * 1:
     *   str  r7, [r4, #16]     ; original local store (r7 == 0)
     *   str  r0, [r4, #4]
     *   b.w  0xd6c82a          ; -> common tail
     */
    { 0x00400100, 0x6D63 },
    { 0x00400102, 0x2B03 },
    { 0x00400104, 0xD102 },
    { 0x00400106, 0x6060 },
    { 0x00400108, 0xF16C },
    { 0x0040010A, 0x9BA4 },
    { 0x0040010C, 0x6127 },
    { 0x0040010E, 0x6060 },
    { 0x00400110, 0xF16C },
    { 0x00400112, 0x9B8B },
    /* FUN_00d6c7cc local branch: jump to the cave after cf9974(). */
    { 0x00D6C826, 0xF693 },
    { 0x00D6C828, 0x9C6B },
    /* Remote body tail: entry stays in TCB[+0x0C], handle goes to TCB[+8]. */
    { 0x00D6C87E, 0x6923 },   /* ldr r3, [r4, #16] */
    { 0x00D6C880, 0x6123 },   /* str r3, [r4, #12] */
    { 0x00D6C882, 0x60A0 },   /* str r0, [r4, #8] */
    /* FUN_00cf958c: skip the context-2 mailbox notify/ack wait. */
    { 0x00CF9620, 0xBF00 },
    { 0x00CF9622, 0xBF00 },
    { 0x00CF9624, 0xBF00 },
    { 0x00CF9626, 0xBF00 },
    { 0x00CF9640, 0xE7AC },   /* b.n 0xcf959c (return handle) */
    /* trans_send_to_view equivalent: deliver for LOCAL (type 0) too. */
    { 0x00D42420, 0x2B00 },   /* cmp r3, #0 */
};

/*
 * T90026 stock (yp3_2.0.43, GC9106, no touch, 2 KADC + 2 GPIO keys).
 * Same platform code as the T90158 key-only build, shifted by -0x1578
 * around the RTOS task creator, -0x1870 around the mailbox helpers,
 * -0x19D0 around trans_send_to_view and -0x19C0 around the audio media
 * helpers.  The RAM mailbox helpers at 0x0080D8xx keep the same addresses.
 */
static const SL6801Patch16 sl6801_viewtask_static_patches_t90026[] = {
    /* Hybrid code cave at 0x00400100 (same logic as key-only). */
    { 0x00400100, 0x6D63 },
    { 0x00400102, 0x2B03 },
    { 0x00400104, 0xD102 },
    { 0x00400106, 0x6060 },
    { 0x00400108, 0xF16B },
    { 0x0040010A, 0x98E8 },   /* b.w 0xd6b2dc (remote body) */
    { 0x0040010C, 0x6127 },
    { 0x0040010E, 0x6060 },
    { 0x00400110, 0xF16B },
    { 0x00400112, 0x98CF },   /* b.w 0xd6b2b2 (common tail) */
    /* rtos_task_create local branch at 0xd6b2ae -> cave. */
    { 0x00D6B2AE, 0xF694 },
    { 0x00D6B2B0, 0x9F27 },
    /* Remote body tail at 0xd6b306. */
    { 0x00D6B306, 0x6923 },
    { 0x00D6B308, 0x6123 },
    { 0x00D6B30A, 0x60A0 },
    /* rtos_ipc_open 0xcf7d1c: skip context-2 mailbox notify/ack wait. */
    { 0x00CF7DB0, 0xBF00 },
    { 0x00CF7DB2, 0xBF00 },
    { 0x00CF7DB4, 0xBF00 },
    { 0x00CF7DB6, 0xBF00 },
    { 0x00CF7DD0, 0xE7AC },   /* b.n 0xcf7d2c (return handle) */
    /* _trans_send_to_view at 0xd409f8: deliver for LOCAL target too. */
    { 0x00D40A50, 0x2B00 },   /* cmp r3, #0 */
};

static const SL6801Patch16 sl6801_viewtask_runtime_bl_t90026[] = {
    { 0x0080D8AA, 0xF0EA }, { 0x0080D8AC, 0xF390 }, /* bl 0xcf7fce */
    { 0x0080D990, 0xF0EA }, { 0x0080D992, 0xF31D }, /* bl 0xcf7fce */
};

static const SL6801Patch16 sl6801_viewtask_runtime_common[] = {
    /* Descriptor is patched from SP; these are the RAM mailbox helpers. */
    { 0x0080DA12, 0xBF00 },   /* drop cpu-id reject */
    { 0x0080D968, 0xBF00 },   /* drop consumer-id reject */
    { 0x0080D840, 0xBF00 },   /* no notify-ring retry */
    { 0x0080D864, 0xBF00 },   /* no notify-ring retry */
    { 0x0080D928, 0xBF00 },   /* nop cbz after core-id */
    { 0x0080D87C, 0x2600 },   /* movs r6, #0 */
    { 0x0080D87E, 0xBF00 },   /* was ldrb.w r6,[r4,#0x28] */
    /* Signal the ring events locally instead of via context 2. */
    { 0x0080D8A8, 0x4608 },   /* mov r0, r1 */
    { 0x0080D98E, 0x4608 },   /* mov r0, r1 */
};

/*
 * Key-only build: its view queue is created with the "remote notify" byte
 * (+0x29) set, so the enqueue/drain helpers take the skip branch and never
 * signal the local event.  NOP those checks.
 */
static const SL6801Patch16 sl6801_viewtask_runtime_key[] = {
    { 0x0080D8A2, 0xBF00 },   /* was cbnz r5, 0x80d8cc */
    { 0x0080D988, 0xBF00 },   /* was cbnz r5, 0x80d9b2 */
};

static const SL6801Patch16 sl6801_viewtask_runtime_bl_touch[] = {
    { 0x0080D8AA, 0xF0EC }, { 0x0080D8AC, 0xF7F8 }, /* bl 0xcfa89e */
    { 0x0080D990, 0xF0EC }, { 0x0080D992, 0xF785 }, /* bl 0xcfa89e */
};

static const SL6801Patch16 sl6801_viewtask_runtime_bl_key[] = {
    { 0x0080D8AA, 0xF0EB }, { 0x0080D8AC, 0xF7C8 }, /* bl 0xcf983e */
    { 0x0080D990, 0xF0EB }, { 0x0080D992, 0xF755 }, /* bl 0xcf983e */
};

typedef struct {
    const char *name;
    uint32_t    fp_hash;
    const SL6801Patch16 *static_patches;
    size_t      static_count;
    const SL6801Patch16 *runtime_bl;
    size_t      runtime_bl_count;
    const SL6801Patch16 *runtime_extra;
    size_t      runtime_extra_count;
    uint32_t    bp_pc;
    /* DSP write stubs are only patched when both addresses are non-zero. */
    uint32_t    dsp_stub_a;
    uint32_t    dsp_stub_b;
    /* Key-only panel DMA: byte-count chunks and per-chunk IRQ completion. */
    bool        lcd_dma_key;
    /* Key-only view init HLE (0 = profile does not need it). */
    bool        view_hle;
    uint32_t    view_hle_patch;
    uint32_t    view_hle_watch_init;
    uint32_t    view_hle_view_page;
    uint32_t    view_hle_helper;
    uint32_t    view_hle_loop;
} SL6801FwProfile;

static const SL6801FwProfile sl6801_fw_profiles[] = {
    {
        .name = "SL6801 stock, touch (CST726 + ST7735S)",
        .fp_hash = 0x0A083334u,
        .static_patches = sl6801_viewtask_static_patches_touch,
        .static_count = ARRAY_SIZE(sl6801_viewtask_static_patches_touch),
        .runtime_bl = sl6801_viewtask_runtime_bl_touch,
        .runtime_bl_count = ARRAY_SIZE(sl6801_viewtask_runtime_bl_touch),
        .runtime_extra = NULL,
        .runtime_extra_count = 0,
        .bp_pc = 0x00CFB2D0u,
        .dsp_stub_a = 0x00814F98u,
        .dsp_stub_b = 0x0081506Cu,
    },
    {
        .name = "SL6801 stock, keys only (GC9106, no touch)",
        .fp_hash = 0xC927403Au,
        .static_patches = sl6801_viewtask_static_patches_key,
        .static_count = ARRAY_SIZE(sl6801_viewtask_static_patches_key),
        .runtime_bl = sl6801_viewtask_runtime_bl_key,
        .runtime_bl_count = ARRAY_SIZE(sl6801_viewtask_runtime_bl_key),
        .runtime_extra = sl6801_viewtask_runtime_key,
        .runtime_extra_count = ARRAY_SIZE(sl6801_viewtask_runtime_key),
        .bp_pc = 0x00CFA268u,
        .dsp_stub_a = 0x00815008u,
        .dsp_stub_b = 0x008150DCu,
        .lcd_dma_key = true,
        .view_hle = true,
        .view_hle_patch = 0x00CFA13Au,
        .view_hle_watch_init = 0x00D262D4u,
        .view_hle_view_page = 0x00D25A4Cu,
        .view_hle_helper = 0x00D48B24u,
        .view_hle_loop = 0x00D005D0u,
    },
    {
        .name = "SL6801 stock, T90026 keys only (GC9106, no touch)",
        .fp_hash = 0x79FC7657u,
        .static_patches = sl6801_viewtask_static_patches_t90026,
        .static_count = ARRAY_SIZE(sl6801_viewtask_static_patches_t90026),
        .runtime_bl = sl6801_viewtask_runtime_bl_t90026,
        .runtime_bl_count = ARRAY_SIZE(sl6801_viewtask_runtime_bl_t90026),
        .runtime_extra = sl6801_viewtask_runtime_key,
        .runtime_extra_count = ARRAY_SIZE(sl6801_viewtask_runtime_key),
        .bp_pc = 0x00CF89E8u,
        .dsp_stub_a = 0x00815050u,
        .dsp_stub_b = 0x00815124u,
        .lcd_dma_key = true,
        .view_hle = true,
        .view_hle_patch = 0x00CF88BAu,
        .view_hle_watch_init = 0x00D24934u,
        .view_hle_view_page = 0x00D240ACu,
        .view_hle_helper = 0x00D47164u,
        .view_hle_loop = 0x00CFED24u,
    },
};

static bool sl6801_lcd_dma_key_enabled(void)
{
    return sl6801_fw_profile >= 0 &&
           (size_t)sl6801_fw_profile < ARRAY_SIZE(sl6801_fw_profiles) &&
           sl6801_fw_profiles[sl6801_fw_profile].lcd_dma_key;
}

/*
 * Key-only HLE: its stock boot never initialises the view context
 * (*0x81CE00 stays NULL), so view_page_create() refuses and the UI stays
 * black.  This cave runs once from the ViewTask loop (after the display
 * and indev were registered) and calls watch_view_init() + page 1.
 *
 *   0x00400120:
 *     push {r4, lr}
 *     ldr  r0, =0x004F0F10
 *     ldrb r1, [r0]
 *     cbnz r1, 1f
 *     movs r1, #1
 *     strb r1, [r0]
 *     bl   0xD262D4        ; watch_view_init
 *     movs r0, #1
 *     bl   0xD25A4C        ; view_page_create(1)
 *   1: bl  0xD005D0        ; original loop call
 *     pop  {r4, pc}
 */
static const uint8_t sl6801_key_view_hle[] = {
    0x10, 0xb5, 0x40, 0xf6, 0x10, 0x70, 0xc0, 0xf2, 0x4f, 0x00, 0x01, 0x78,
    0x00, 0x29, 0x06, 0xd1, 0x01, 0x21, 0x01, 0x70, 0x26, 0xf1, 0xce, 0xd8,
    0x01, 0x20, 0x25, 0xf1, 0x87, 0xdc, 0x38, 0x46, 0x48, 0xf1, 0xf0, 0xdc,
    0x00, 0xf1, 0x44, 0xda, 0x10, 0xbd,
};
static const uint8_t sl6801_key_view_hle_patch[] = {
    0x05, 0xf7, 0xf1, 0xdf, /* bl 0x00400120 */
};

static void sl6801_hle_put_bl(uint8_t *dst, uint32_t from, uint32_t to)
{
    int32_t delta = (int32_t)(to - (from + 4u));
    uint32_t d = (uint32_t)delta;
    uint32_t s = (d >> 24) & 1u;
    uint32_t i1 = (d >> 23) & 1u;
    uint32_t i2 = (d >> 22) & 1u;
    uint32_t j1 = (~(i1 ^ s)) & 1u;
    uint32_t j2 = (~(i2 ^ s)) & 1u;
    uint16_t h1 = (uint16_t)(0xF000u | (s << 10) | ((d >> 12) & 0x3FFu));
    uint16_t h2 = (uint16_t)(0xD000u | (j1 << 13) | (j2 << 11) |
                             ((d >> 1) & 0x7FFu));

    dst[0] = (uint8_t)h1;
    dst[1] = (uint8_t)(h1 >> 8);
    dst[2] = (uint8_t)h2;
    dst[3] = (uint8_t)(h2 >> 8);
}

static void sl6801_key_view_hle_apply(SL6801MachineState *s,
                                      const SL6801FwProfile *p)
{
    uint8_t *xip = (uint8_t *)memory_region_get_ram_ptr(&s->xip);
    uint8_t *bank4 = (uint8_t *)memory_region_get_ram_ptr(&s->bank004_ram);
    uint8_t zero = 0;
    uint8_t cave[sizeof(sl6801_key_view_hle)];
    uint8_t patch[sizeof(sl6801_key_view_hle_patch)];

    if (!xip || !bank4 || !p->view_hle) {
        return;
    }
    if (getenv("SL6801_NO_VIEW_HLE")) {
        fprintf(stderr, "sl6801: key-only view HLE disabled by env\n");
        return;
    }
    memcpy(cave, sl6801_key_view_hle, sizeof(cave));
    sl6801_hle_put_bl(cave + (0x134u - 0x120u), 0x00400134u,
                      p->view_hle_watch_init);
    sl6801_hle_put_bl(cave + (0x13Au - 0x120u), 0x0040013Au,
                      p->view_hle_view_page);
    sl6801_hle_put_bl(cave + (0x140u - 0x120u), 0x00400140u,
                      p->view_hle_helper);
    sl6801_hle_put_bl(cave + (0x144u - 0x120u), 0x00400144u,
                      p->view_hle_loop);
    sl6801_hle_put_bl(patch, p->view_hle_patch, 0x00400120u);

    memcpy(bank4 + 0x120, cave, sizeof(cave));
    memcpy(xip + (p->view_hle_patch - SL6801_XIP_BASE), patch,
           sizeof(patch));
    /* clear the one-shot flag */
    cpu_physical_memory_write(0x004F0F10u, &zero, sizeof(zero));
    fprintf(stderr, "sl6801: key-only view HLE applied (%s)\n", p->name);
}

/*
 * Custom firmware built on top of the stock dump keeps the stock
 * fingerprint block intact, so the fingerprint alone would select a stock
 * profile and patch stock code addresses that now hold custom XIP code.
 * Every custom image embeds the boot banner in its placed XIP/asset area;
 * skip all stock ViewTask/HLE patches when it is present.
 */
static bool sl6801_is_custom_firmware(void)
{
    static const char marker[] = "=== Smartlink SL6801 Firmware Starting ===";
    enum { CHUNK = 4096, MLEN = sizeof(marker) - 1 };
    uint8_t buf[CHUNK];
    uint32_t off = 0;

    while (off < SL6801_XIP_SIZE) {
        uint32_t len = SL6801_XIP_SIZE - off;
        uint32_t i;

        if (len > CHUNK) {
            len = CHUNK;
        }
        cpu_physical_memory_read(SL6801_XIP_BASE + off, buf, len);
        for (i = 0; i + MLEN <= len; i++) {
            if (memcmp(buf + i, marker, MLEN) == 0) {
                return true;
            }
        }
        if (len < CHUNK) {
            break;
        }
        /* Overlap the next chunk so a marker across the boundary is found. */
        off += CHUNK - (MLEN - 1);
    }
    return false;
}

static uint32_t sl6801_fw_fingerprint(void)
{
    uint8_t buf[SL6801_FW_FP_LEN];
    uint32_t h = 0x811C9DC5u;
    size_t i;

    cpu_physical_memory_read(SL6801_FW_FP_ADDR, buf, sizeof(buf));
    for (i = 0; i < sizeof(buf); i++) {
        h = (h ^ buf[i]) * 0x01000193u;
    }
    return h;
}

static const SL6801FwProfile *sl6801_fw_select(void)
{
    uint32_t h;
    size_t i;

    if (sl6801_is_custom_firmware()) {
        sl6801_fw_profile = -1;
        fprintf(stderr, "sl6801: custom firmware image detected; "
                "skipping stock ViewTask/HLE patches\n");
        return NULL;
    }
    h = sl6801_fw_fingerprint();
    for (i = 0; i < ARRAY_SIZE(sl6801_fw_profiles); i++) {
        if (sl6801_fw_profiles[i].fp_hash == h) {
            sl6801_fw_profile = (int)i;
            return &sl6801_fw_profiles[i];
        }
    }
    sl6801_fw_profile = -1;
    fprintf(stderr, "sl6801: no stock-firmware profile for fp=%08x\n", h);
    return NULL;
}

static void sl6801_viewtask_write16(uint32_t addr, uint16_t value)
{
    uint16_t le = cpu_to_le16(value);

    cpu_physical_memory_write(addr, &le, sizeof(le));
}

/*
 * Temporary UI-time HLE (M6 workaround, documented in
 * docs/mp3-playback-plan.md).  The stock audio progress callback is not
 * delivered in this emulation, so the player time stays at 0.  This
 * cave is called from the ViewTask idle loop; once per wall-clock second
 * it advances app_state.time from the 1 ms system tick and redraws the
 * page4 time label.  It does not touch the audio path.
 */
static const uint8_t sl6801_time_hle_cave[] = {
    0x0f, 0xb5, 0x38, 0x46, 0x58, 0xf7, 0x96, 0xfc, 0x15, 0x48, 0x00, 0x68,
    0x40, 0xf2, 0xe8, 0x31, 0xb0, 0xfb, 0xf1, 0xf0, 0x13, 0x4a, 0x11, 0x68,
    0x88, 0x42, 0x1f, 0xd0, 0x10, 0x60, 0x12, 0x4b, 0x1b, 0x78, 0x01, 0x2b,
    0x04, 0xd0, 0x11, 0x4a, 0x4f, 0xf0, 0xff, 0x31, 0x11, 0x60, 0x15, 0xe0,
    0x0e, 0x4a, 0x11, 0x68, 0x4f, 0xf0, 0xff, 0x33, 0x99, 0x42, 0x01, 0xd1,
    0x10, 0x60, 0x0d, 0xe0, 0x40, 0x1a, 0x0b, 0x4b, 0x19, 0x68, 0x11, 0xb1,
    0x88, 0x42, 0x00, 0xd9, 0x08, 0x46, 0x09, 0x4b, 0x1b, 0x68, 0x1b, 0xb1,
    0x08, 0x4b, 0x18, 0x60, 0x1c, 0xf7, 0x6e, 0xfa, 0x0f, 0xbd, 0x00, 0x00,
    0x2c, 0xcd, 0x81, 0x00, 0x00, 0x0f, 0x4f, 0x00, 0xe4, 0xcc, 0x81, 0x00,
    0x04, 0x0f, 0x4f, 0x00, 0xf8, 0xbb, 0x81, 0x00, 0xfc, 0xc9, 0xd0, 0x00,
    0xf4, 0xbb, 0x81, 0x00,
};
static const uint8_t sl6801_time_hle_patch[4] = {
    0xf4, 0xf0, 0x22, 0xff, /* bl 0x00DF0000 */
};

static void sl6801_time_hle_apply(SL6801MachineState *s)
{
    uint8_t *xip = (uint8_t *)memory_region_get_ram_ptr(&s->xip);
    uint8_t *bank4 = (uint8_t *)memory_region_get_ram_ptr(&s->bank004_ram);
    uint32_t scratch = 0xffffffffu;

    if (!xip || !bank4) {
        return;
    }
    memcpy(xip + (0x00DF0000u - SL6801_XIP_BASE),
           sl6801_time_hle_cave, sizeof(sl6801_time_hle_cave));
    /*
     * The UI-time HLE is no longer needed: once the DSP write stubs are
     * fixed the firmware's own status-6 progress callback reaches the
     * player and the time ticks natively.  The cave used to run from the
     * ViewTask idle loop and killed ViewTask (-task 1 (ViewTask)is dead)
     * when audio was streaming, so keep it strictly opt-in for debugging.
     */
    if (getenv("SL6801_TIME_HLE")) {
        memcpy(xip + (0x00CFB1B8u - SL6801_XIP_BASE),
               sl6801_time_hle_patch, sizeof(sl6801_time_hle_patch));
        fprintf(stderr, "sl6801: UI-time HLE applied (opt-in)\n");
    }
    /* Scratch: last reported second / playback base second. */
    stl_le_p(bank4 + (0x004F0F00u - SL6801_BANK004_BASE), scratch);
    stl_le_p(bank4 + (0x004F0F04u - SL6801_BANK004_BASE), scratch);

    /*
     * Temporary media-open HLE (opt-in with SL6801_MEDIA_OPEN_HLE=1).
     *
     * FUN_00D6AA60 submits the stream to the media child and then blocks
     * in FUN_00D805D0(handle, 3, -1).  Under this emulation the child
     * only signals event 1 after its first decode period (~20 s), so the
     * player, the decoder reader and the PCM sink are serialised: the
     * file data is not read until the wait times out.  Skipping just
     * this wait ("movs r0,#0; nop" at 0x00D6ABA4) lets the player start,
     * which in turn lets the reader run and the decoder produce PCM.
     * It does not touch the decoder or the audio DMA.
     */
    if (getenv("SL6801_MEDIA_OPEN_HLE")) {
        static const uint8_t skip_wait[4] = { 0x00, 0x20, 0x00, 0xbf };
        memcpy(xip + (0x00D6ABA4u - SL6801_XIP_BASE),
               skip_wait, sizeof(skip_wait));
        fprintf(stderr, "sl6801: media-open wait HLE applied\n");
    }
}


/* --------------------------------------------------------------------------
 * Bluetooth HLE bridge.
 *
 * The stock Spark host stack talks HCI over an internal SRAM ring/queue.
 * This bridge attaches a virtual headset at the HCI/ACL boundary:
 *   - internal breakpoints at hci_send_cmd() (0x81799A) and
 *     hci_acl_send() (0xD80F18) capture host commands and ACL frames;
 *   - captured frames are exchanged with an external protocol stack over
 *     a TCP socket using a small line protocol (HCI/ACL/POLL + END);
 *   - returned H4 events/ACL frames are injected into the stock host ring
 *     by calling btc_send_to_bt_host() (0xD92820) from a guest call
 *     trampoline, then the original CPU state is restored.
 *
 * Guest calls run on a scratch stack in bank 4 with PRIMASK=1, BASEPRI
 * masking interrupts and uxCriticalNesting elevated, so the FreeRTOS
 * scheduler cannot context-switch while the trampoline is active.  The
 * original CPU state is restored at the return sentinel.
 *
 * Unsolicited headset frames (AVRCP PassThrough button presses) are
 * fetched by a periodic POLL and injected from a thread-mode ViewTask
 * breakpoint (0xCFED24).  The poll timer arms that breakpoint through
 * async_run_on_cpu() so the CPU breakpoint list is only touched from the
 * vCPU thread.
 * -------------------------------------------------------------------------- */

#define SL6801_BT_RESUME_NONE       0
#define SL6801_BT_RESUME_HCI_CMD    1
#define SL6801_BT_RESUME_ACL_BYPASS 2
#define SL6801_BT_RESUME_TRIGGER    3

static void sl6801_bt_resume(void *opaque)
{
    (void)opaque;
    vm_start();
}

static void sl6801_bt_bp_insert(SL6801MachineState *s, uint32_t pc, bool *armed)
{
    if (*armed || !s->armv7m.cpu) {
        return;
    }
    if (cpu_breakpoint_insert(CPU(s->armv7m.cpu), pc, BP_GDB, NULL) == 0) {
        *armed = true;
    }
}

static void sl6801_bt_bp_remove(SL6801MachineState *s, uint32_t pc, bool *armed)
{
    if (!*armed || !s->armv7m.cpu) {
        return;
    }
    cpu_breakpoint_remove(CPU(s->armv7m.cpu), pc, BP_GDB);
    *armed = false;
}

static uint32_t sl6801_bt_read_u32(uint32_t addr)
{
    uint8_t buf[4];
    cpu_physical_memory_read(addr, buf, sizeof(buf));
    return ldl_le_p(buf);
}

static void sl6801_bt_write_u32(uint32_t addr, uint32_t val)
{
    uint8_t buf[4];
    stl_le_p(buf, val);
    cpu_physical_memory_write(addr, buf, sizeof(buf));
}

static void sl6801_bt_hex_append(GString *out, const uint8_t *data, size_t len)
{
    size_t i;

    for (i = 0; i < len; i++) {
        g_string_append_printf(out, "%02x", data[i]);
    }
}

static int sl6801_bt_hex_decode(const char *hex, uint8_t *out, size_t out_cap)
{
    size_t n = strlen(hex), i;

    if ((n & 1) || n / 2 > out_cap) {
        return -1;
    }
    for (i = 0; i < n / 2; i++) {
        int hi = g_ascii_xdigit_value(hex[2 * i]);
        int lo = g_ascii_xdigit_value(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return -1;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return (int)(n / 2);
}

static bool sl6801_bt_write_all(int fd, const uint8_t *buf, size_t len)
{
    size_t off = 0;

    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        off += (size_t)n;
    }
    return true;
}

static bool sl6801_bt_read_line(SL6801MachineState *s, char *line, size_t cap)
{
    size_t n = 0;

    while (1) {
        if (s->bt_rxpos < s->bt_rxlen) {
            char c = (char)s->bt_rxbuf[s->bt_rxpos++];
            if (c == '\n') {
                line[n] = 0;
                return true;
            }
            if (c != '\r' && n + 1 < cap) {
                line[n++] = c;
            }
            continue;
        }
        ssize_t r = recv(s->bt_sock, s->bt_rxbuf, sizeof(s->bt_rxbuf), 0);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (r == 0) {
            return false;
        }
        s->bt_rxpos = 0;
        s->bt_rxlen = (size_t)r;
    }
}

static int sl6801_bt_request(SL6801MachineState *s, const char *line)
{
    GString *msg;
    bool ok;
    int added = 0;
    char rbuf[8192];

    g_mutex_lock(&s->bt_lock);
    if (s->bt_sock < 0) {
        g_mutex_unlock(&s->bt_lock);
        return -1;
    }
    msg = g_string_new(line);
    g_string_append(msg, "\nEND\n");
    ok = sl6801_bt_write_all(s->bt_sock, (const uint8_t *)msg->str, msg->len);
    g_string_free(msg, true);

    while (ok) {
        const char *hex;
        size_t hlen, flen;
        uint8_t *tmp;
        SL6801BtFrame *f;

        if (!sl6801_bt_read_line(s, rbuf, sizeof(rbuf))) {
            ok = false;
            break;
        }
        if (!strcmp(rbuf, "END")) {
            break;
        }
        if (g_str_has_prefix(rbuf, "EVT ")) {
            hex = rbuf + 4;
        } else if (g_str_has_prefix(rbuf, "ACL ")) {
            hex = rbuf + 4;
        } else {
            if (s->bt_trace) {
                fprintf(stderr, "sl6801-bt: headset line '%s'\n", rbuf);
            }
            continue;
        }
        hlen = strlen(hex);
        flen = hlen / 2;
        if ((hlen & 1) || flen == 0 || flen > SL6801_BT_HLE_MAX_FRAME) {
            continue;
        }
        tmp = g_malloc(flen);
        if (sl6801_bt_hex_decode(hex, tmp, flen) != (int)flen) {
            g_free(tmp);
            continue;
        }
        f = g_malloc0(sizeof(*f) + flen);
        f->len = (uint16_t)flen;
        memcpy(f->data, tmp, flen);
        g_free(tmp);
        g_queue_push_tail(s->bt_txq, f);
        added++;
    }
    g_mutex_unlock(&s->bt_lock);
    if (!ok) {
        fprintf(stderr, "sl6801-bt: headset socket error\n");
    }
    return ok ? added : -1;
}

static int sl6801_bt_connect_socket(const char *addr)
{
    char *dup = g_strdup(addr);
    char *colon = strrchr(dup, ':');
    struct addrinfo hints, *res = NULL;
    int fd = -1;

    if (!colon) {
        g_free(dup);
        return -1;
    }
    *colon = 0;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(dup, colon + 1, &hints, &res) == 0) {
        for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
            fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            if (fd < 0) {
                continue;
            }
            if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
                break;
            }
            close(fd);
            fd = -1;
        }
        freeaddrinfo(res);
    }
    g_free(dup);
    if (fd >= 0) {
        int one = 1;
        struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
    return fd;
}

static void sl6801_bt_save_cpu(SL6801MachineState *s, ARMCPU *cpu)
{
    CPUARMState *env = &cpu->env;
    int i;

    for (i = 0; i < 16; i++) {
        s->bt_saved.regs[i] = env->regs[i];
    }
    s->bt_saved.xpsr = xpsr_read(env);
    s->bt_saved.exception = env->v7m.exception;
    s->bt_saved.primask = env->v7m.primask[M_REG_NS];
    s->bt_saved.basepri = env->v7m.basepri[M_REG_NS];
    s->bt_saved.faultmask = env->v7m.faultmask[M_REG_NS];
    s->bt_saved.crit_nesting = sl6801_bt_read_u32(SL6801_BT_HLE_CRIT_NEST);
}

static void sl6801_bt_restore_cpu(SL6801MachineState *s, ARMCPU *cpu)
{
    CPUARMState *env = &cpu->env;
    int i;

    for (i = 0; i < 16; i++) {
        env->regs[i] = s->bt_saved.regs[i];
    }
    xpsr_write(env, s->bt_saved.xpsr,
               XPSR_NZCV | XPSR_Q | XPSR_GE | XPSR_T |
               XPSR_IT_0_1 | XPSR_IT_2_7);
    env->v7m.exception = s->bt_saved.exception;
    env->v7m.primask[M_REG_NS] = s->bt_saved.primask;
    env->v7m.basepri[M_REG_NS] = s->bt_saved.basepri;
    env->v7m.faultmask[M_REG_NS] = s->bt_saved.faultmask;
    sl6801_bt_write_u32(SL6801_BT_HLE_CRIT_NEST, s->bt_saved.crit_nesting);
}

static void sl6801_bt_setup_call(SL6801MachineState *s, ARMCPU *cpu,
                                 const SL6801BtFrame *f)
{
    CPUARMState *env = &cpu->env;

    cpu_physical_memory_write(SL6801_BT_HLE_SCRATCH, f->data, f->len);
    env->v7m.primask[M_REG_NS] = 1;
    env->v7m.basepri[M_REG_NS] = 0x50;
    sl6801_bt_write_u32(SL6801_BT_HLE_CRIT_NEST, 0x10);
    env->regs[0] = SL6801_BT_HLE_SCRATCH;
    env->regs[1] = f->len;
    env->regs[13] = SL6801_BT_HLE_STACK_TOP;
    env->regs[14] = SL6801_BT_HLE_SENTINEL | 1u;
    env->regs[15] = s->bt_rx_pc;
    env->thumb = 1;
    env->v7m.exception = 0;
}

static void sl6801_bt_schedule_resume(SL6801MachineState *s)
{
    if (s->bt_resume_bh) {
        qemu_bh_schedule(s->bt_resume_bh);
    }
}

static bool sl6801_bt_queue_empty(SL6801MachineState *s)
{
    bool empty;

    g_mutex_lock(&s->bt_lock);
    empty = !s->bt_txq || g_queue_is_empty(s->bt_txq);
    g_mutex_unlock(&s->bt_lock);
    return empty;
}

/* Arm the ViewTask-loop trigger from the vCPU thread (VM is stopped). */
static void sl6801_bt_arm_trigger_now(SL6801MachineState *s)
{
    if (sl6801_bt_queue_empty(s)) {
        return;
    }
    g_atomic_int_set(&s->bt_trigger_wanted, 1);
    sl6801_bt_bp_insert(s, s->bt_trigger_pc,
                        &s->bt_bp_trigger_armed);
}

static void sl6801_bt_next_call_or_finish(SL6801MachineState *s, ARMCPU *cpu)
{
    SL6801BtFrame *f = NULL;

    g_mutex_lock(&s->bt_lock);
    if (s->bt_txq && !g_queue_is_empty(s->bt_txq)) {
        f = g_queue_pop_head(s->bt_txq);
    }
    g_mutex_unlock(&s->bt_lock);

    if (f) {
        sl6801_bt_setup_call(s, cpu, f);
        g_free(f);
        s->bt_call_active = true;
        sl6801_bt_schedule_resume(s);
        return;
    }

    s->bt_call_active = false;
    sl6801_bt_restore_cpu(s, cpu);
    switch (s->bt_resume_kind) {
    case SL6801_BT_RESUME_HCI_CMD:
        sl6801_bt_bp_remove(s, s->bt_cmd_pc, &s->bt_bp_cmd_armed);
        cpu->env.v7m.primask[M_REG_NS] = 1;
        cpu->env.v7m.basepri[M_REG_NS] = 0x50;
        cpu_single_step(CPU(cpu), 1);
        s->bt_step_active = true;
        break;
    case SL6801_BT_RESUME_ACL_BYPASS:
        cpu->env.regs[0] = 1;
        cpu->env.regs[15] = s->bt_saved.regs[14] & ~1u;
        break;
    case SL6801_BT_RESUME_TRIGGER:
    default:
        break;
    }
    s->bt_resume_kind = SL6801_BT_RESUME_NONE;
    sl6801_bt_schedule_resume(s);
}

static void sl6801_bt_handle_hci_cmd(SL6801MachineState *s, ARMCPU *cpu)
{
    uint32_t opcode = cpu->env.regs[0] & 0xffffu;
    uint32_t len = cpu->env.regs[1];
    uint32_t ptr = cpu->env.regs[2];
    uint8_t *payload = NULL;
    GString *line;

    if (len > 0 && len <= 4096) {
        payload = g_malloc(len);
        cpu_physical_memory_read(ptr, payload, len);
    }
    line = g_string_new(NULL);
    g_string_append_printf(line, "HCI %04x", opcode);
    if (len > 0 && payload) {
        g_string_append_c(line, ' ');
        sl6801_bt_hex_append(line, payload, len);
    }
    if (s->bt_trace) {
        fprintf(stderr, "sl6801-bt: %s\n", line->str);
    }
    sl6801_bt_save_cpu(s, cpu);
    sl6801_bt_request(s, line->str);
    g_string_free(line, true);
    g_free(payload);
    /*
     * Do not inject the response before the command has run: the stock
     * firmware also has an internal controller task that answers the
     * command (for example Command Complete for Inquiry), and the host
     * stack expects our Inquiry Result/Complete after that event.  Queue
     * the frames and let the ViewTask-loop trigger inject them later.
     */
    sl6801_bt_restore_cpu(s, cpu);
    sl6801_bt_bp_remove(s, s->bt_cmd_pc, &s->bt_bp_cmd_armed);
    cpu->env.v7m.primask[M_REG_NS] = 1;
    cpu->env.v7m.basepri[M_REG_NS] = 0x50;
    cpu_single_step(CPU(cpu), 1);
    s->bt_step_active = true;
    s->bt_resume_kind = SL6801_BT_RESUME_NONE;
    sl6801_bt_arm_trigger_now(s);
    sl6801_bt_schedule_resume(s);
}

static void sl6801_bt_handle_acl_send(SL6801MachineState *s, ARMCPU *cpu)
{
    uint32_t handle = cpu->env.regs[0] & 0xffffu;
    uint32_t len = cpu->env.regs[1];
    uint32_t ptr = cpu->env.regs[2];
    uint8_t *payload = NULL;
    GString *line;

    if (len > 0 && len <= 8192) {
        payload = g_malloc(len);
        cpu_physical_memory_read(ptr, payload, len);
    }
    line = g_string_new(NULL);
    g_string_append_printf(line, "ACL %04x", handle);
    if (len > 0 && payload) {
        g_string_append_c(line, ' ');
        sl6801_bt_hex_append(line, payload, len);
    }
    if (s->bt_trace) {
        fprintf(stderr, "sl6801-bt: %s\n", line->str);
    }
    sl6801_bt_save_cpu(s, cpu);
    sl6801_bt_request(s, line->str);
    g_string_free(line, true);
    g_free(payload);
    sl6801_bt_restore_cpu(s, cpu);
    cpu->env.regs[0] = 1;
    cpu->env.regs[15] = s->bt_saved.regs[14] & ~1u;
    s->bt_resume_kind = SL6801_BT_RESUME_NONE;
    sl6801_bt_arm_trigger_now(s);
    sl6801_bt_schedule_resume(s);
}

static void sl6801_bt_handle_trigger(SL6801MachineState *s, ARMCPU *cpu)
{
    sl6801_bt_bp_remove(s, s->bt_trigger_pc, &s->bt_bp_trigger_armed);
    g_atomic_int_set(&s->bt_trigger_wanted, 0);
    sl6801_bt_save_cpu(s, cpu);
    s->bt_resume_kind = SL6801_BT_RESUME_TRIGGER;
    sl6801_bt_next_call_or_finish(s, cpu);
}

static void sl6801_bt_vm_state(void *opaque, bool running, RunState state)
{
    SL6801MachineState *s = opaque;
    ARMCPU *cpu = s->armv7m.cpu;
    uint32_t pc;

    if (running || state != RUN_STATE_DEBUG || !s->bt_hle ||
        !s->bt_txq || !cpu) {
        return;
    }
    pc = cpu->env.regs[15] & ~1u;

    if (s->bt_call_active) {
        if (pc == SL6801_BT_HLE_SENTINEL) {
            sl6801_bt_next_call_or_finish(s, cpu);
        } else {
            if (s->bt_trace) {
                fprintf(stderr, "sl6801-bt: stop during guest call at %08x\n",
                        pc);
            }
            sl6801_bt_schedule_resume(s);
        }
        return;
    }
    if (s->bt_step_active) {
        s->bt_step_active = false;
        cpu_single_step(CPU(cpu), 0);
        cpu->env.v7m.primask[M_REG_NS] = s->bt_saved.primask;
        cpu->env.v7m.basepri[M_REG_NS] = s->bt_saved.basepri;
        cpu->env.v7m.faultmask[M_REG_NS] = s->bt_saved.faultmask;
        sl6801_bt_bp_insert(s, s->bt_cmd_pc, &s->bt_bp_cmd_armed);
        sl6801_bt_schedule_resume(s);
        return;
    }
    if (pc == s->bt_cmd_pc && s->bt_bp_cmd_armed) {
        sl6801_bt_handle_hci_cmd(s, cpu);
    } else if (pc == s->bt_acl_pc && s->bt_bp_acl_armed) {
        sl6801_bt_handle_acl_send(s, cpu);
    } else if (pc == s->bt_trigger_pc && s->bt_bp_trigger_armed) {
        sl6801_bt_handle_trigger(s, cpu);
    }
}

static void sl6801_bt_arm_trigger_cb(CPUState *cs, run_on_cpu_data data)
{
    SL6801MachineState *s = data.host_ptr;

    if (!s->bt_hle || s->bt_sock < 0) {
        return;
    }
    if (!g_atomic_int_get(&s->bt_trigger_wanted)) {
        return;
    }
    if (!s->bt_bp_trigger_armed) {
        if (cpu_breakpoint_insert(cs, s->bt_trigger_pc, BP_GDB,
                                  NULL) == 0) {
            s->bt_bp_trigger_armed = true;
        }
    }
}

static void sl6801_bt_poll(void *opaque)
{
    SL6801MachineState *s = opaque;

    if (s->bt_hle && s->bt_sock >= 0 && runstate_is_running()) {
        int n = sl6801_bt_request(s, "POLL");
        if (n > 0) {
            g_atomic_int_set(&s->bt_trigger_wanted, 1);
            async_run_on_cpu(CPU(s->armv7m.cpu), sl6801_bt_arm_trigger_cb,
                             RUN_ON_CPU_HOST_PTR(s));
        }
    }
    if (s->bt_poll_timer) {
        timer_mod(s->bt_poll_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                  SL6801_BT_HLE_POLL_MS);
    }
}

static void sl6801_bt_marker_write(SL6801MachineState *s)
{
    sl6801_bt_write_u32(SL6801_BT_HLE_MARKER_ADDR,
                        SL6801_BT_HLE_MARKER_MAGIC);
    sl6801_bt_write_u32(SL6801_BT_HLE_MARKER_ADDR + 4,
                        SL6801_BT_HLE_MARKER_NOT);
}

static void sl6801_bt_reset(void *opaque)
{
    SL6801MachineState *s = opaque;
    SL6801BtFrame *f;

    if (!s->bt_hle || !s->armv7m.cpu) {
        return;
    }
    if (s->bt_sock >= 0) {
        sl6801_bt_marker_write(s);
    }
    s->bt_call_active = false;
    s->bt_step_active = false;
    s->bt_resume_kind = SL6801_BT_RESUME_NONE;
    cpu_single_step(CPU(s->armv7m.cpu), 0);
    g_atomic_int_set(&s->bt_trigger_wanted, 0);
    if (s->bt_txq) {
        g_mutex_lock(&s->bt_lock);
        while ((f = g_queue_pop_head(s->bt_txq)) != NULL) {
            g_free(f);
        }
        g_mutex_unlock(&s->bt_lock);
    }
    sl6801_bt_bp_remove(s, s->bt_cmd_pc, &s->bt_bp_cmd_armed);
    sl6801_bt_bp_remove(s, s->bt_acl_pc, &s->bt_bp_acl_armed);
    sl6801_bt_bp_remove(s, s->bt_trigger_pc,
                        &s->bt_bp_trigger_armed);
    sl6801_bt_bp_remove(s, SL6801_BT_HLE_SENTINEL,
                        &s->bt_bp_sentinel_armed);
    sl6801_bt_bp_insert(s, s->bt_cmd_pc, &s->bt_bp_cmd_armed);
    sl6801_bt_bp_insert(s, s->bt_acl_pc, &s->bt_bp_acl_armed);
    sl6801_bt_bp_insert(s, SL6801_BT_HLE_SENTINEL,
                        &s->bt_bp_sentinel_armed);
}

static uint32_t sl6801_bt_env_pc(const char *name, uint32_t dflt)
{
    const char *e = getenv(name);
    char *end = NULL;
    unsigned long v;

    if (!e || !*e) {
        return dflt;
    }
    v = strtoul(e, &end, 0);
    if (end == e || v == 0 || v > 0xffffffffUL) {
        fprintf(stderr, "sl6801-bt: bad %s='%s', using 0x%08x\n",
                name, e, dflt);
        return dflt;
    }
    return (uint32_t)v;
}

static void sl6801_bt_start(SL6801MachineState *s)
{
    int i;

    if (!s->bt_hle) {
        return;
    }
    s->bt_cmd_pc = sl6801_bt_env_pc("SL6801_BT_HLE_CMD_PC",
                                    SL6801_BT_HLE_CMD_PC);
    s->bt_acl_pc = sl6801_bt_env_pc("SL6801_BT_HLE_ACL_PC",
                                    SL6801_BT_HLE_ACL_PC);
    s->bt_trigger_pc = sl6801_bt_env_pc("SL6801_BT_HLE_TRIGGER_PC",
                                        SL6801_BT_HLE_TRIGGER_PC);
    s->bt_rx_pc = sl6801_bt_env_pc("SL6801_BT_HLE_RX_PC",
                                   SL6801_BT_HLE_SEND_EVENT);
    fprintf(stderr,
            "sl6801-bt: HLE hooks cmd=0x%08x acl=0x%08x trig=0x%08x rx=0x%08x\n",
            s->bt_cmd_pc, s->bt_acl_pc, s->bt_trigger_pc, s->bt_rx_pc);
    g_mutex_init(&s->bt_lock);
    s->bt_txq = g_queue_new();
    s->bt_sock = -1;
    s->bt_trace = getenv("SL6801_BT_HLE_TRACE") != NULL;
    if (!s->bt_hle_addr || !s->bt_hle_addr[0]) {
        fprintf(stderr, "sl6801-bt: bt-hle-addr not set; BT HLE disabled\n");
        s->bt_hle = false;
        return;
    }
    for (i = 0; i < 100; i++) {
        s->bt_sock = sl6801_bt_connect_socket(s->bt_hle_addr);
        if (s->bt_sock >= 0) {
            break;
        }
        g_usleep(20000);
    }
    if (s->bt_sock < 0) {
        fprintf(stderr, "sl6801-bt: cannot connect to %s\n", s->bt_hle_addr);
        s->bt_hle = false;
        return;
    }
    fprintf(stderr, "sl6801-bt: connected to virtual headset at %s\n",
            s->bt_hle_addr);
    sl6801_bt_marker_write(s);
    s->bt_resume_bh = qemu_bh_new(sl6801_bt_resume, s);
    qemu_add_vm_change_state_handler(sl6801_bt_vm_state, s);
    qemu_register_reset(sl6801_bt_reset, s);
    s->bt_poll_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, sl6801_bt_poll, s);
    timer_mod(s->bt_poll_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + SL6801_BT_HLE_POLL_MS);
}

static void sl6801_viewtask_apply_static(SL6801MachineState *s)
{
    const SL6801FwProfile *p = sl6801_fw_select();
    size_t i;

    (void)s;
    if (!p) {
        return;
    }
    for (i = 0; i < p->static_count; i++) {
        sl6801_viewtask_write16(p->static_patches[i].addr,
                                p->static_patches[i].value);
    }
    fprintf(stderr, "sl6801: VIEWTASK static patches applied (%zu halfwords, %s)\n",
            p->static_count, p->name);
    if (p->view_hle) {
        sl6801_key_view_hle_apply(s, p);
    }
}

/*
 * Runtime group: RAM copies of the mailbox helpers and the descriptor that
 * FUN_00cfb29c has just built on the stack.  SP points at the descriptor
 * when the guest reaches the call at 0x00CFB2D0.
 */
static void sl6801_viewtask_apply_runtime(SL6801MachineState *s, ARMCPU *cpu)
{
    uint32_t sp = cpu->env.regs[13];
    uint8_t type_before, pri_before, sel_before;
    uint8_t zero = 0;
    uint32_t entry_le, entry;
    const SL6801FwProfile *p;
    size_t i;

    if (sl6801_fw_profile < 0 ||
        (size_t)sl6801_fw_profile >= ARRAY_SIZE(sl6801_fw_profiles)) {
        return;
    }
    p = &sl6801_fw_profiles[sl6801_fw_profile];

    if (sp < SL6801_SRAM_BASE ||
        sp + SL6801_VIEWTASK_SEL_OFF + 1 >
            SL6801_SRAM_BASE + SL6801_SRAM_SIZE) {
        fprintf(stderr,
                "sl6801: VIEWTASK unexpected SP 0x%08x; patch skipped\n", sp);
        return;
    }

    cpu_physical_memory_read(sp + SL6801_VIEWTASK_TYPE_OFF,
                             &type_before, sizeof(type_before));
    cpu_physical_memory_read(sp + SL6801_VIEWTASK_PRIO_OFF,
                             &pri_before, sizeof(pri_before));
    cpu_physical_memory_read(sp + SL6801_VIEWTASK_SEL_OFF,
                             &sel_before, sizeof(sel_before));
    cpu_physical_memory_read(sp + SL6801_VIEWTASK_ENTRY_OFF,
                             &entry_le, sizeof(entry_le));
    entry = le32_to_cpu(entry_le);

    /* type 1 (remote) -> 0 (local). */
    cpu_physical_memory_write(sp + SL6801_VIEWTASK_TYPE_OFF, &zero, 1);
    /* Copy the entry pointer into the local task layout. */
    entry_le = cpu_to_le32(entry);
    cpu_physical_memory_write(sp + SL6801_VIEWTASK_LOCAL_ENTRY,
                              &entry_le, sizeof(entry_le));
    /* Priority 0 is below MainTask and does not starve it. */
    cpu_physical_memory_write(sp + SL6801_VIEWTASK_PRIO_OFF, &zero, 1);

    /*
     * RAM patches (mailbox helpers).  These addresses only contain the code
     * after the early XIP->SRAM copy, hence they are applied here and not at
     * reset.  Both stock builds share this small RTOS code byte for byte.
     */
    for (i = 0; i < ARRAY_SIZE(sl6801_viewtask_runtime_common); i++) {
        sl6801_viewtask_write16(sl6801_viewtask_runtime_common[i].addr,
                                sl6801_viewtask_runtime_common[i].value);
    }

    /*
     * Page-message queue (object 0x832050, reached through TCB[+8]+0x0c) is
     * created for context 2 and carries xCoreID=1 at +0x28.  ViewTask runs
     * on CPU0 here, where (*0x4000000c)&1 == 0, so page_msg_post ->
     * FUN_0080d91c rejects the send before it reaches the queue.
     *
     * FUN_0080d91c:
     *   80d924  bl  0x804edc        ; core-id helper
     *   80d928  cbz r0, fail        ; <- drop this test
     * FUN_0080d870 (actual enqueue):
     *   80d87c  ldrb.w r6,[r4,#0x28] ; queue->xCoreID
     *   80d880  cmp r6,r0
     *   80d882  bne fail
     *   80d8b4  cbnz r6, remote_notify
     * Forcing xCoreID to 0 makes the equality pass on CPU0 and selects the
     * LOCAL semaphore/notify path used by a CPU0 task.
     */

    /*
     * Wake the page-pump task on CPU0.
     *
     * After enqueueing, FUN_0080d870 (queue+0x29 == 0) calls
     * FUN_0080d84c(1, queue+0x1c).  That is an IPC message to the global
     * context-2 queue 0x81ab18; its consumer (FUN_0080d7d8) is registered as
     * a context-2 interrupt callback and never runs while CPU1 is parked, so
     * the receive event was never signalled and the page pump slept forever.
     *
     * FUN_0080d84c(1, event) is exactly what the missing consumer does:
     *   ldr r0, [msg+4]; bl FUN_00cfa89e(event)
     * Call FUN_00cfa89e(queue+0x1c) directly.  r1 already holds the event
     * address, so the original "movs r0, #1" becomes "mov r0, r1" and the
     * BL target changes from 0x80d84c to 0xcfa89e.
     */

    /*
     * Space-available notify for the same context-2 rings.
     *
     * The receive path FUN_0080d956 (pcm_ring_drain, used for both the
     * page queue at mailbox+0x0C and the ViewTask inbox at +0x10) has the
     * mirror call:
     *   80d98a  add.w r1, r4, #24   ; event = ring+0x18
     *   80d98e  movs  r0, #1
     *   80d990  bl    0x80d84c      ; rtos_ipc_notify(1, event)
     * That IPC record is consumed by context 2, which calls
     * FUN_00cfa89e(event) -> rtos_queue_send(*event).  CPU1 is parked in
     * this profile, so a producer waiting for space (rtos_queue_enqueue's
     * 80d8b8 branch, infinite timeout) is never woken even after the
     * consumer drains the ring.  That is a real deadlock:
     *
     *   PreTask  -> rtos_queue_send_timeout(TransmitTask queue)  (full)
     *   Transmit -> rtos_queue_enqueue(ViewTask inbox)          (wait)
     *   ViewTask -> drained the inbox, but the wake went to CPU1
     *
     * The first symptom is that PreTask (sel 11) never runs its receive
     * loop again, so page_msg_send(4,5,...) is never dispatched and the
     * player buttons do nothing.  Signal the event locally, exactly as
     * the CPU1 IPC consumer would.
     */
    for (i = 0; i < p->runtime_bl_count; i++) {
        sl6801_viewtask_write16(p->runtime_bl[i].addr,
                                p->runtime_bl[i].value);
    }
    for (i = 0; i < p->runtime_extra_count; i++) {
        sl6801_viewtask_write16(p->runtime_extra[i].addr,
                                p->runtime_extra[i].value);
    }

    /*
     * DSP write stubs.
     *
     * FUN_008132FA (called from audio_dsp_config) writes one DSP block and
     * then expects FUN_00814F98/FUN_0081506C to return the byte count it
     * passed in r2.  The ROM overlay stubs those two functions as "bx lr"
     * (return 0), so the caller retries up to 0x2710 (10000) times with a
     * 1-tick wait after every attempt.  With a ~0.33 ms tick that is 3.3 s
     * per DSP parameter, which throttles the whole audio stream to one
     * 128-frame period per 3.3 s and keeps the spectrum silent.
     *
     * The DSP is not emulated; make the stubs report "everything written"
     * by returning r2 ("mov r0, r2; bx lr").  The MP3 decoder itself is
     * software (FUN_00819120) and is unaffected.
     *
     * The key-only build has its own copy of these RAM helpers at different
     * addresses, so the profile carries them (0 = not known yet, skip).
     */
    if (p->dsp_stub_a && p->dsp_stub_b) {
        sl6801_viewtask_write16(p->dsp_stub_a, 0x4610);     /* mov r0, r2 */
        sl6801_viewtask_write16(p->dsp_stub_a + 2, 0x4770); /* bx lr */
        sl6801_viewtask_write16(p->dsp_stub_b, 0x4610);     /* mov r0, r2 */
        sl6801_viewtask_write16(p->dsp_stub_b + 2, 0x4770); /* bx lr */
    }

    fprintf(stderr,
            "sl6801: VIEWTASK patched (qemu-side, %s) sp=0x%08x "
            "type=%u->0 pri=%u->0 sel=%u entry=0x%08x\n",
            p->name, sp, type_before, pri_before, sel_before, entry);
}

static void sl6801_viewtask_resume(void *opaque)
{
    (void)opaque;
    vm_start();
}

static void sl6801_viewtask_vm_state(void *opaque, bool running,
                                     RunState state)
{
    SL6801MachineState *s = opaque;
    ARMCPU *cpu = s->armv7m.cpu;
    uint32_t bp;

    if (running || state != RUN_STATE_DEBUG || !s->viewtask_bp_armed ||
        cpu == NULL || sl6801_fw_profile < 0) {
        return;
    }
    bp = sl6801_fw_profiles[sl6801_fw_profile].bp_pc;
    /* Only claim our own breakpoint; leave any other debug stop alone. */
    if ((cpu->env.regs[15] & ~1u) != bp) {
        return;
    }

    sl6801_viewtask_apply_runtime(s, cpu);
    cpu_breakpoint_remove(CPU(cpu), bp, BP_GDB);
    s->viewtask_bp_armed = false;
    s->viewtask_patched = true;
    qemu_bh_schedule(s->viewtask_resume_bh);
}

static void sl6801_viewtask_arm(SL6801MachineState *s)
{
    uint32_t bp;

    if (!s->viewtask_local || s->viewtask_bp_armed || s->viewtask_patched ||
        s->armv7m.cpu == NULL || sl6801_fw_profile < 0) {
        return;
    }
    bp = sl6801_fw_profiles[sl6801_fw_profile].bp_pc;
    if (cpu_breakpoint_insert(CPU(s->armv7m.cpu), bp,
                              BP_GDB, NULL) == 0) {
        s->viewtask_bp_armed = true;
    }
}

/*
 * Reset runs after the flash/XIP image has been loaded and before the vCPUs
 * execute guest code.  Re-apply the static group and re-arm the breakpoint so
 * a guest reset starts from the same state as the first boot.
 */
static void sl6801_viewtask_reset(void *opaque)
{
    SL6801MachineState *s = opaque;

    if (!s->viewtask_local) {
        return;
    }
    sl6801_viewtask_apply_static(s);
    s->viewtask_patched = false;
    sl6801_viewtask_arm(s);
}

static void sl6801_machine_instance_init(Object *obj)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    unsigned i;

    s->hang_detect = true;
    s->hang_ms = SL6801_HANG_DEFAULT_MS;
    s->hang_action = SL6801_HANG_ACTION_NONE;
    s->viewtask_local = true;
    s->dma_sram_limit = 0x00848000u;
    s->dma_stalled = false;
    qemu_mutex_init(&s->sram_lock);
    s->sram_trace = false;
    s->sram_conflict_stop = false;
    s->usb_rx = g_string_new(NULL);

    for (i = 0; i < SL6801_KADC_CHANNELS; i++) {
        s->kadc_raw[i] = SL6801_KADC_IDLE;
        s->kadc_raw_valid[i] = true;
    }
    sl6801_pmu_defaults(s);
}

static void sl6801_wake_fallback(void *opaque);

static void sl6801_init(MachineState *machine)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(machine);
    MemoryRegion *system_memory = get_system_memory();
    DeviceState *armv7m;
    bool real_rom = s->rom_path && s->rom_path[0];
    size_t i;

    /*
     * Fixed 24 MHz core clock for now.  The real chip may run the core
     * from a PLL at ~192 MHz (unconfirmed); the RCC block below is a stub
     * that reports the PLLs as off, so firmware consistently sees 24 MHz.
     */
    s->sysclk = clock_new(OBJECT(machine), "SYSCLK");
    clock_set_hz(s->sysclk, SL6801_SYSCLK_HZ);
    /*
     * SysTick is configured with CLKSOURCE=0 (external reference) and
     * LOAD=999, i.e. the firmware expects a 1 MHz reference for a 1 ms
     * tick.  Feeding it the 24 MHz core clock made every OS/UI timer run
     * 24x too fast.
     */
    s->refclk = clock_new(OBJECT(machine), "REFCLK");
    /*
     * SysTick uses CLKSOURCE=0 (external STCLK) with LOAD=999.  The stock
     * 1-second RTC update is derived from it, so 1 MHz (1 ms tick) is the
     * value that keeps the clock exact.  Override with
     * -M smartlink-sl6801,refclk-hz=...
     */
    clock_set_hz(s->refclk, s->refclk_hz ? s->refclk_hz
                                         : SL6801_REFCLK_HZ);

    memory_region_init_ram(&s->sram, NULL, "sl6801.sram",
                           SL6801_SRAM_SIZE, &error_fatal);
    memory_region_add_subregion(system_memory, SL6801_SRAM_BASE, &s->sram);

    sl6801_active_machine = s;
    sl6801_sram_register_qmp();
    s->sram_backing = memory_region_get_ram_ptr(&s->sram);
    {
        const char *sram_spec = s->sram_regions_arg && s->sram_regions_arg[0]
                                ? s->sram_regions_arg
                                : getenv("SL6801_SRAM_REGIONS");

        if (sram_spec && sram_spec[0]) {
            Error *err = NULL;

            qemu_mutex_lock(&s->sram_lock);
            if (!sl6801_sram_parse_config(s, sram_spec, &err)) {
                qemu_mutex_unlock(&s->sram_lock);
                error_report_err(err);
                exit(1);
            }
            qemu_mutex_unlock(&s->sram_lock);
        }
    }

    /*
     * Dedicated 128x160 RGB565 framebuffer for the UI bridge.  The stock
     * firmware does not use this window; QMP pmemsave can read it directly.
     */
    memory_region_init_ram(&s->fb, NULL, "sl6801.fb", 0x10000,
                           &error_fatal);
    memory_region_add_subregion_overlap(system_memory, 0x50000000,
                                        &s->fb, 2);

    /*
     * The SPI NOR is visible through the XIP window.  The low alias is
     * under the mask ROM; addresses above 0x5C000 (e.g. FIRM at 0xE000)
     * therefore read flash, while low ROM API calls hit the ROM.
     */
    memory_region_init_ram(&s->xip, NULL, "sl6801.xip",
                           SL6801_XIP_SIZE, &error_fatal);
    memory_region_add_subregion(system_memory, SL6801_XIP_BASE, &s->xip);

    memory_region_init_alias(&s->xip_alias, NULL, "sl6801.flash_alias",
                             &s->xip, 0, SL6801_XIP_SIZE);
    memory_region_add_subregion(system_memory, 0x00000000, &s->xip_alias);

    /*
     * The FIRM is also visible at 0x01000000 + flash_offset.  Stock code
     * calls library functions through this alias (e.g. 0x01102D4C maps to
     * flash 0x102D4C / XIP 0xD02D4C).  This is a remap of the same SPI NOR,
     * not a separate high ROM.
     */
    memory_region_init_alias(&s->flash_high, NULL, "sl6801.flash_high",
                             &s->xip, 0, SL6801_XIP_SIZE);
    memory_region_add_subregion(system_memory, 0x01000000,
                                &s->flash_high);

    /*
     * The 0x00400000 window is the code bank used by board_power_init,
     * clock_init and display init.  A dump taken before the stock boot is
     * all zeroes, which suggests this is a RAM/PSRAM overlay populated by
     * the firmware rather than a second mask ROM.  Expose RAM here; if the
     * loader copies the bank in, we can read it back and compare it with
     * the flash image.
     */
    memory_region_init_ram(&s->bank004_ram, NULL, "sl6801.bank004_ram",
                           SL6801_BANK004_SIZE, &error_fatal);
    memory_region_add_subregion(system_memory, SL6801_BANK004_BASE,
                                &s->bank004_ram);
    sl6801_bank004_init(s);

    /*
     * CPU1 bring-up vector table + stub.  CPU0 keeps the synthetic reset
     * stub at 0x10000000; CPU1 starts from its own vector table at
     * 0x20000000 so the two contexts can boot independently.
     */
    memory_region_init_ram(&s->cpu1_boot, NULL, "sl6801.cpu1_boot",
                           SL6801_CPU1_BOOT_SIZE, &error_fatal);
    {
        uint8_t *p = (uint8_t *)memory_region_get_ram_ptr(&s->cpu1_boot);

        memset(p, 0, SL6801_CPU1_BOOT_SIZE);
        *(uint32_t *)(p + 0x00) = SL6801_CPU1_STACK_TOP;
        *(uint32_t *)(p + 0x04) = SL6801_CPU1_BOOT_BASE + 0x301;
        /* CPU1 is parked in a spin loop until the port starts using it. */
        /* Catch faults in a spin loop instead of QEMU lockup. */
        for (int vi = 2; vi < 16; vi++) {
            *(uint32_t *)(p + 4 * vi) = SL6801_CPU1_BOOT_BASE + 0x301;
        }
        /*
         * Park CPU1 in WFI, not a tight branch-to-self.  The single-core
         * profile never releases context 2; a spinning vCPU wastes a whole
         * host core.  wfi + branch back keeps it halted and still lets a
         * future IRQ wake it.
         */
        *(uint16_t *)(p + 0x300) = 0xbf30; /* wfi */
        *(uint16_t *)(p + 0x302) = 0xe7fd; /* b 0x20000300 */
        memcpy(p + 0x200, sl6801_cpu1_stub, sizeof(sl6801_cpu1_stub));
    }
    memory_region_add_subregion(system_memory, SL6801_CPU1_BOOT_BASE,
                                &s->cpu1_boot);

    /*
     * Context-2 control block consumed by the FIRM entry at 0xCF8A60:
     *   +0x00 reset vector
     *   +0x04 stack pointer
     *   +0x08 entry point (the CPU1 scheduler at 0x80DAE0)
     */
    memory_region_init_ram(&s->ctx2_regs, NULL, "sl6801.ctx2_regs",
                           0x10, &error_fatal);
    {
        uint8_t *p = (uint8_t *)memory_region_get_ram_ptr(&s->ctx2_regs);

        memset(p, 0, 0x10);
        *(uint32_t *)(p + 0x00) = 0x00CF8A61;
        *(uint32_t *)(p + 0x04) = 0x0087EB00;
        *(uint32_t *)(p + 0x08) = 0x00C0EB07;
    }
    memory_region_add_subregion_overlap(system_memory, 0x30000600,
                                        &s->ctx2_regs, 3);

    memory_region_init_io(&s->io_ctx2, NULL, &sl6801_ctx2_ops, s,
                          "sl6801.io_ctx2", 4);
    memory_region_add_subregion_overlap(system_memory, 0x40000060,
                                        &s->io_ctx2, 2);

    if (real_rom) {
        /*
         * Real mask ROM: 0x0..0x5BFFF has priority over the flash alias.
         * The flash alias remains visible above 0x5C000, so FIRM/data
         * reads at 0xE000/0xE430 still hit SPI NOR.
         */
        memory_region_init_ram(&s->rom, NULL, "sl6801.rom",
                               SL6801_ROM_SIZE, &error_fatal);
        memory_region_add_subregion_overlap(system_memory, SL6801_ROM_BASE,
                                            &s->rom, 1);
        if (load_image_targphys(s->rom_path, SL6801_ROM_BASE,
                                SL6801_ROM_SIZE) < 0) {
            error_report("Could not load mask ROM '%s'", s->rom_path);
            exit(1);
        }
    }

    if (s->rom_stub_path && s->rom_stub_path[0]) {
        /*
         * Synthetic reset stub.  It copies the bootloader into SRAM and
         * jumps to 0x820001.  With a real ROM overlay this gives us the
         * M2 "bootloader" profile: reset is synthetic, ROM APIs are real.
         */
        memory_region_init_ram(&s->rom_stub, NULL, "sl6801.rom_stub",
                               SL6801_ROM_STUB_SIZE, &error_fatal);
        memory_region_add_subregion(system_memory, SL6801_ROM_STUB_BASE,
                                    &s->rom_stub);
        fill_with_bx_lr(&s->rom_stub);

        if (load_image_targphys(s->rom_stub_path, SL6801_ROM_STUB_BASE,
                                SL6801_ROM_STUB_SIZE) < 0) {
            error_report("Could not load ROM stub '%s'", s->rom_stub_path);
            exit(1);
        }

        if (!real_rom) {
            if (s->trampolines_path) {
                if (load_image_targphys(s->trampolines_path, 0x0086C000,
                                        0x00001000) < 0) {
                    error_report("Could not load trampolines '%s'",
                                 s->trampolines_path);
                    exit(1);
                }
            }

            /*
             * M1 fallback: small high-priority aliases of the ROM stub over
             * the flash alias.  Not used when the real ROM is present.
             */
            for (i = 0; i < ARRAY_SIZE(sl6801_rom_apis); i++) {
                char *name = g_strdup_printf("sl6801.rom_api_%zu", i);
                memory_region_init_alias(&s->api[i], NULL, name,
                                         &s->rom_stub,
                                         sl6801_rom_apis[i].offset,
                                         sl6801_rom_apis[i].size);
                memory_region_add_subregion_overlap(system_memory,
                                                    sl6801_rom_apis[i].addr,
                                                    &s->api[i], 1);
            }
        }
    }

    /*
     * Some ROM entry points are called through the 0xFFxxxxxx alias.
     * Keep them as returning stubs for now; the real ROM can be mapped
     * here later once the alias base is confirmed.
     */
    memory_region_init_ram(&s->highrom, NULL, "sl6801.highrom",
                           SL6801_HIGHROM_SIZE, &error_fatal);
    memory_region_add_subregion(system_memory, SL6801_HIGHROM_BASE,
                                &s->highrom);
    fill_with_bx_lr(&s->highrom);

    /*
     * Unknown peripherals must not fault.  create_unimplemented_device()
     * logs accesses and returns zero for reads.
     */
    create_unimplemented_device("sl6801-peripherals",
                                SL6801_PERIPH_BASE, SL6801_PERIPH_SIZE);

    /* ROM printf -> UART-like console at 0x4000F000. */
    memory_region_init_io(&s->console, NULL, &sl6801_console_ops, s,
                          "sl6801.console", 0x1000);
    memory_region_add_subregion_overlap(system_memory, 0x4000F000,
                                        &s->console, 3);

    memory_region_init_io(&s->io_cpld, NULL, &sl6801_cpld_ops, s,
                          "sl6801.io_cpld", 0x1000);
    memory_region_add_subregion_overlap(system_memory, 0x40085000,
                                        &s->io_cpld, 2);

    /*
     * PWM controller (six channels, channel 3 = display backlight).
     * Registers are readable so the guest sees its own values.
     */
    memory_region_init_io(&s->io_pwm, NULL, &sl6801_pwm_ops, s,
                          "sl6801.io_pwm", SL6801_PWM_SIZE);
    memory_region_add_subregion_overlap(system_memory, SL6801_PWM_BASE,
                                        &s->io_pwm, 2);

    memory_region_init_io(&s->io_rcc, NULL, &sl6801_rcc_ops, s,
                          "sl6801.io_rcc", 0x1000);
    memory_region_add_subregion_overlap(system_memory, 0x400D0000,
                                        &s->io_rcc, 2);

    memory_region_init_io(&s->io_adc, NULL, &sl6801_adc_ops, s,
                          "sl6801.io_adc", 0x1000);
    memory_region_add_subregion_overlap(system_memory, 0x400A0000,
                                        &s->io_adc, 2);

    /* 10-channel key ADC: /dev/kadc_ch0..9 (results read directly). */
    memory_region_init_io(&s->io_kadc, NULL, &sl6801_kadc_ops, s,
                          "sl6801.kadc", 0x1000);
    memory_region_add_subregion_overlap(system_memory, 0x40096000,
                                        &s->io_kadc, 2);

    /*
     * Bluetooth on-die RF/baseband windows.  The legacy 0x40011000 inert
     * stub is replaced by the RF register model; 0x40010000/0x40011000 are
     * 4 KiB banks, the baseband control block is 64 KiB and the baseband
     * channel/state RAM is 32 KiB (0x40033000 stays covered by the audio
     * wave region at priority 4 when the audio device is attached).
     */
    memory_region_init_io(&s->io_rf0, NULL, &sl6801_rf0_ops, s,
                          "sl6801.io_rf0", SL6801_RF_SIZE);
    memory_region_add_subregion_overlap(system_memory, SL6801_RF0_BASE,
                                        &s->io_rf0, 2);
    memory_region_init_io(&s->io_rf1, NULL, &sl6801_rf1_ops, s,
                          "sl6801.io_rf1", SL6801_RF_SIZE);
    memory_region_add_subregion_overlap(system_memory, SL6801_RF1_BASE,
                                        &s->io_rf1, 2);
    memory_region_init_io(&s->io_bb, NULL, &sl6801_bb_ops, s,
                          "sl6801.io_bb", SL6801_BB_SIZE);
    memory_region_add_subregion_overlap(system_memory, SL6801_BB_BASE,
                                        &s->io_bb, 2);
    memory_region_init_io(&s->io_bbr, NULL, &sl6801_bbr_ops, s,
                          "sl6801.io_bbr", SL6801_BBR_SIZE);
    memory_region_add_subregion_overlap(system_memory, SL6801_BBR_BASE,
                                        &s->io_bbr, 2);

    memory_region_init_io(&s->io_usb4, NULL, &sl6801_usb4_ops, s,
                          "sl6801.io_usb4", 0x1000);
    memory_region_add_subregion_overlap(system_memory, 0x40040000,
                                        &s->io_usb4, 2);

    /*
     * ST7735S panel controller.  Without it st7735s_lcd_init() spins on
     * the done bit and the LVGL display registration never runs.
     */
    memory_region_init_io(&s->io_lcd2, NULL, &sl6801_lcd2_ops, s,
                          "sl6801.io_lcd2", 0x1000);
    memory_region_add_subregion_overlap(system_memory, 0x40095000,
                                        &s->io_lcd2, 2);

    /*
     * Panel DMA channel.  The descriptor lives at 0x40001040 and the LVGL
     * flush pushes each band from RAM to the panel data port there.
     */
    memory_region_init_io(&s->io_lcddma, NULL, &sl6801_lcddma_ops, s,
                          "sl6801.io_lcddma", 0x1000);
    memory_region_add_subregion_overlap(system_memory, 0x40001000,
                                        &s->io_lcddma, 2);

    /*
     * I2C master for the CST816D touch controller (bus 0, addr 0x15).
     */
    memory_region_init_io(&s->io_i2c, NULL, &sl6801_i2c_ops, s,
                          "sl6801.io_i2c", 0x1000);
    memory_region_add_subregion_overlap(system_memory, 0x40089000,
                                        &s->io_i2c, 2);


    /*
     * 0x4000000C is the core/context id read by the mask ROM reset path
     * and by the RTOS scheduler selection.  CPU0 must see 0.
     */
    memory_region_init_io(&s->io_core, NULL, &sl6801_core_ops, s,
                          "sl6801.io_core", 4);
    memory_region_add_subregion_overlap(system_memory, 0x4000000C,
                                        &s->io_core, 3);

    /*
     * Hardware mailbox between context 0 and context 2.  The RTOS uses
     * (coreid + 2) << 5 as the slot offset, so a small shared RAM window
     * is enough.  Context 2 is not started yet, but keeping the window as
     * RAM lets the firmware read/write it without faults.
     */
    memory_region_init_ram(&s->mailbox, NULL, "sl6801.mailbox", 0x1000,
                           &error_fatal);
    memory_region_add_subregion_overlap(system_memory, 0x40070000,
                                        &s->mailbox, 2);

    if (real_rom && s->rom_stub_path && s->rom_stub_path[0]) {
        /*
         * Intercept the real ROM's putc helper at 0x264.  It is called with
         * r1 = character; the stub writes the character to the console.
         */
        memory_region_init_alias(&s->putc_alias, NULL, "sl6801.putc_log",
                                 &s->rom_stub, 0x300, 0x10);
        memory_region_add_subregion_overlap(system_memory, 0x264,
                                            &s->putc_alias, 2);

        /*
         * The stock bootloader uses ROM 0x83B4 for its fast copy path.
         * On real hardware that is a DMA-assisted memcpy; until the DMA
         * model exists, use the simple ROM HLE memcpy at 0xB2A.
         */
        /* Only the flash-copy function 0x83B4..0x83DF (0x2C bytes) is
         * replaced; the old 0x40 length also covered the next ROM function
         * at 0x83E0 (SPI NOR WREN), turning it into a bx lr stub and
         * breaking stock firmware writes on the real-latch flash model. */
        memory_region_init_alias(&s->memcpy_alias, NULL,
                                 "sl6801.flash_memcpy_hle", &s->rom_stub,
                                 0x340, 0x2c);
        memory_region_add_subregion_overlap(system_memory, 0x83B4,
                                            &s->memcpy_alias, 2);

        /*
         * The 0x04xxxxxx bank is not part of the FIRM/flash/ROM dumps.
         * It may be a companion/BT-core bank.  Bring-up HLE: map the
         * memset/memcpy/critical-section entry points reached by
         * display_init to local stubs.
         */
        if (s->high_rom_hle) {
        memory_region_init_alias(&s->high_rom_memset, NULL,
                                 "sl6801.high_rom_memset", &s->rom_stub,
                                 0xBAA, 0x100);
        memory_region_add_subregion_overlap(system_memory, 0x40A3DA,
                                            &s->high_rom_memset, 2);

        /*
         * More high-ROM C library entry points used by display_init:
         * 0x411BE4 = memcpy, 0x414D44/0x414D64 = critical-section
         * enter/exit.  The critical section is a no-op on a single core;
         * route it to the stub's bx lr at 0x9E3C.
         */
        memory_region_init_alias(&s->high_rom_memcpy, NULL,
                                 "sl6801.high_rom_memcpy", &s->rom_stub,
                                 0xB2A, 0x80);
        memory_region_add_subregion_overlap(system_memory, 0x411BE4,
                                            &s->high_rom_memcpy, 2);

        memory_region_init_alias(&s->high_rom_lock, NULL,
                                 "sl6801.high_rom_lock", &s->rom_stub,
                                 0x9E3C, 4);
        memory_region_add_subregion_overlap(system_memory, 0x414D44,
                                            &s->high_rom_lock, 2);

        memory_region_init_alias(&s->high_rom_unlock, NULL,
                                 "sl6801.high_rom_unlock", &s->rom_stub,
                                 0x9E3C, 4);
        memory_region_add_subregion_overlap(system_memory, 0x414D64,
                                            &s->high_rom_unlock, 2);

        /*
         * The 0x004xxxxx bank is still unaccounted for (possibly a second
         * ROM bank / companion).  All observed calls are in
         * 0x00409FDC..0x00455844, i.e. within a ~0x5C000-sized window.
         * Until it is dumped, expose a bx-lr-filled bank so display
         * bring-up can proceed; the specific aliases above override it at
         * higher priority.
         */
        memory_region_init_ram(&s->high_rom2_nop, NULL,
                               "sl6801.bank004_nop", 0x100000,
                               &error_fatal);
        fill_with_bx_lr(&s->high_rom2_nop);
        memory_region_add_subregion_overlap(system_memory, 0x00400000,
                                            &s->high_rom2_nop, 1);
        }
    }

    if (real_rom) {
        /*
         * The ROM's early clock/pinmux init polls a ready bit in the
         * 0x40080000 block.  Until the real RCC/GPIO model is in, report
         * "everything ready" for this small window.  This is M2 bring-up
         * scaffolding, not a device model.
         */
        memset(s->clk_reg, 0, sizeof(s->clk_reg));
        memory_region_init_io(&s->io_clk, NULL, &sl6801_clk_ops, s,
                              "sl6801.io_clk", 0x1000);
        memory_region_add_subregion_overlap(system_memory, 0x40080000,
                                            &s->io_clk, 2);

        memory_region_init_io(&s->io_timer, NULL, &sl6801_timer_ops, s,
                              "sl6801.io_timer", 0x1000);
        memory_region_add_subregion_overlap(system_memory, 0x40082100,
                                            &s->io_timer, 2);

        /* Four-channel hardware timer: /dev/timer, IRQ 8..11. */
        memory_region_init_io(&s->io_timer4, NULL, &sl6801_timer4_ops, s,
                              "sl6801.timer4", 0x100);
        memory_region_add_subregion_overlap(system_memory, SL6801_TIMER_BASE,
                                            &s->io_timer4, 3);
        for (int ch = 0; ch < SL6801_TIMER_CHANS; ch++) {
            s->tmr_ch[ch].s = s;
            s->tmr_ch[ch].ch = ch;
            memset(s->tmr_reg[ch], 0, sizeof(s->tmr_reg[ch]));
            s->tmr[ch] = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                      sl6801_timer_expire, &s->tmr_ch[ch]);
        }

        memory_region_init_io(&s->io_spi, NULL, &sl6801_all_ones_ops, s,
                              "sl6801.io_spi", 0x1000);
        memory_region_add_subregion_overlap(system_memory, 0x40081000,
                                            &s->io_spi, 2);

        /* GPIO ports at 0x40081000 (higher priority than the SPI stub).
         * Opt-in: the same page is the bootloader SPI/LCD path. */
        if (s->gpio_model) {
            memory_region_init_io(&s->io_gpio, NULL, &sl6801_gpio_ops, s,
                                  "sl6801.io_gpio", 0x1000);
            memory_region_add_subregion_overlap(system_memory, 0x40081000,
                                                &s->io_gpio, 3);
        }

        memory_region_init_io(&s->io_lcd, NULL, &sl6801_lcd_ops, s,
                              "sl6801.io_lcd", 0x1000);
        memory_region_add_subregion_overlap(system_memory, 0x30000000,
                                            &s->io_lcd, 2);

        memory_region_init_io(&s->io_dma, NULL, &sl6801_io_dma_ops, s,
                              "sl6801.io_dma", 0x1000);
        memory_region_add_subregion_overlap(system_memory, 0x40092000,
                                            &s->io_dma, 2);
    }

    object_initialize_child(OBJECT(machine), "armv7m", &s->armv7m,
                            TYPE_ARMV7M);
    armv7m = DEVICE(&s->armv7m);
    qdev_prop_set_uint32(armv7m, "num-irq", SL6801_NUM_IRQ);
    qdev_prop_set_string(armv7m, "cpu-type", ARM_CPU_TYPE_NAME("cortex-m4"));
    qdev_prop_set_bit(armv7m, "enable-bitband", false);
    /* SL6801 vector fetch ORs the 4*exception offset into VTOR. */
    qdev_prop_set_bit(armv7m, "v7m-vtor-or", true);
    if (s->rom_stub_path && s->rom_stub_path[0]) {
        qdev_prop_set_uint32(armv7m, "init-svtor", SL6801_ROM_STUB_BASE);
        qdev_prop_set_uint32(armv7m, "init-nsvtor", SL6801_ROM_STUB_BASE);
    }
    object_property_set_link(OBJECT(&s->armv7m), "memory",
                             OBJECT(system_memory), &error_abort);
    qdev_connect_clock_in(armv7m, "cpuclk", s->sysclk);
    qdev_connect_clock_in(armv7m, "refclk", s->refclk);
    sysbus_realize(SYS_BUS_DEVICE(armv7m), &error_fatal);

    /* Hardware timer channels 0..3 raise NVIC IRQ 8..11. */
    for (int ch = 0; ch < SL6801_TIMER_CHANS; ch++) {
        s->tmr_irq[ch] = qdev_get_gpio_in(armv7m, 8 + ch);
    }

    /* Generic DMA channels 0..3 raise NVIC IRQ 60..63 (the model has 64). */
    s->audio_wave_pos = 0;
    for (int ch = 0; ch < 8; ch++) {
        s->dma_ch[ch].s = s;
        s->dma_ch[ch].ch = ch;
        memset(s->dma_reg[ch], 0, sizeof(s->dma_reg[ch]));
        s->dma_done_bit[ch] = 0x2;
        s->dma_timer[ch] = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                        sl6801_dma_done, &s->dma_ch[ch]);
        if (60 + ch < SL6801_NUM_IRQ) {
            s->dma_irq[ch] = qdev_get_gpio_in(armv7m, 60 + ch);
        } else {
            s->dma_irq[ch] = NULL;
        }
    }
    /* Shared DMA status summary is IRQ 36 (status at 0x400D000C). */
    s->dma_summary_irq = qdev_get_gpio_in(armv7m, 36);

    /*
     * SD/MMC host at 0x40003000 with an optional virtual card image.
     * The 0x30000000..0x5fffffff space is covered by the unimplemented
     * device, so the real controller has to win on overlap priority.
     */
    if (s->sd_image_path && s->sd_image_path[0]) {
        DeviceState *sd = qdev_new("sl6801-sdio");

        qdev_prop_set_string(sd, "sd-image", s->sd_image_path);
        qdev_prop_set_uint32(sd, "card-type", 1);
        /*
         * Debug hook for the normal-UI storage path: the FIRM /dev/sd
         * driver writes a FAT sector during its first mount.  Allow a
         * read-only run to isolate write-path side effects without
         * touching the GUI switch.
         */
        qdev_prop_set_bit(sd, "read-only",
                          getenv("SL6801_SD_READ_ONLY") != NULL);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(sd), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(sd), 0, 0x40003000, 4);
        sysbus_connect_irq(SYS_BUS_DEVICE(sd), 0,
                           qdev_get_gpio_in(armv7m, 44));

        /*
         * Normal UI boot (boot-decision 0) never probes the SD host by
         * itself.  The stock firmware only starts HAL_sd_disk_init after
         * it sees the sd_detect key event (raw 0x38) on KADC channel 1.
         * Emulate the card-socket wire for one short pulse once the guest
         * has had time to install the key scanner.  boot-decision=6
         * already owns the card through the bootloader path and must not
         * receive a second, synthetic detect event.
         */
        if (s->boot_decision != 6 && !s->kadc_raw_user[1]) {
            s->kadc_raw[1] = SL6801_KADC_SD_DETECT;
            s->sd_detect_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                              sl6801_sd_detect_hold, s);
            /*
             * Re-assert the card-detect level once the key scanner is
             * installed.  It must stay below the 0xF50 threshold for the
             * rest of the session: returning it to idle makes the FIRM
             * unmount the card and the file manager shows "No Memory
             * Device Detected".
             */
            timer_mod(s->sd_detect_timer,
                      qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 2500);
        }
    }

    /* CPLD RTC alarm/second interrupt: NVIC IRQ 47. */
    s->rtc_irq = qdev_get_gpio_in(armv7m, 47);
    s->rtc_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sl6801_rtc_tick, s);
    timer_mod(s->rtc_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NSEC_PER_SEC);

    /* PMU event interrupt: the stock /dev/pmu driver requests IRQ 3. */
    s->pmu_irq = qdev_get_gpio_in(armv7m, SL6801_PMU_IRQ);
    s->pmu_irq_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                    sl6801_pmu_irq_release, s);

    /* Bluetooth baseband IRQ26 and its timer/event sources. */
    s->bt_irq = qdev_get_gpio_in(armv7m, SL6801_BT_IRQ);
    s->bb_compare_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                       sl6801_bb_compare_expire, s);
    s->bt_ready_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                     sl6801_bt_ready_expire, s);

    /* USB device controller interrupts: ROM USB stack uses IRQ 41/42,
     * the FIRM /dev/usbd glue uses IRQ 43. */
    s->usb4_irq[0] = qdev_get_gpio_in(armv7m, 41);
    s->usb4_irq[1] = qdev_get_gpio_in(armv7m, 42);
    s->usb4_irq[2] = qdev_get_gpio_in(armv7m, 43);
    s->usb4_host_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                      sl6801_usb_host_tick, s);
    s->usb4_sof_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                     sl6801_usb_host_sof_tick, s);
    timer_mod(s->usb4_host_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000ULL);
    timer_mod(s->usb4_sof_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000ULL);

    /*
     * Second Cortex-M4 (context 2 / CPU1).  It shares the board memory
     * and peripherals but has its own NVIC/SysTick and starts from the
     * private vector table at 0x20000000.
     */
    {
        DeviceState *armv7m2;

        object_initialize_child(OBJECT(machine), "armv7m2", &s->armv7m2,
                                TYPE_ARMV7M);
        armv7m2 = DEVICE(&s->armv7m2);
        qdev_prop_set_uint32(armv7m2, "num-irq", SL6801_NUM_IRQ);
        qdev_prop_set_string(armv7m2, "cpu-type",
                             ARM_CPU_TYPE_NAME("cortex-m4"));
        qdev_prop_set_bit(armv7m2, "enable-bitband", false);
        qdev_prop_set_uint32(armv7m2, "init-svtor", SL6801_CPU1_BOOT_BASE);
        qdev_prop_set_uint32(armv7m2, "init-nsvtor", SL6801_CPU1_BOOT_BASE);
        /*
         * Each armv7m container owns the board memory it is given, and
         * the same MemoryRegion cannot be a subregion of two containers.
         * Give CPU1 an alias of system_memory.
         */
        memory_region_init_alias(&s->sysmem2, NULL, "sl6801.sysmem2",
                                 system_memory, 0, 0x100000000ULL);
        object_property_set_link(OBJECT(&s->armv7m2), "memory",
                                 OBJECT(&s->sysmem2), &error_abort);
        qdev_connect_clock_in(armv7m2, "cpuclk", s->sysclk);
        qdev_connect_clock_in(armv7m2, "refclk", s->refclk);
        sysbus_realize(SYS_BUS_DEVICE(armv7m2), &error_fatal);

        /*
         * Per-CPU view of 0x4000000C.  This region lives only in CPU1's
         * private container, so CPU0 keeps reading 0 from system_memory.
         */
        memory_region_init_io(&s->io_core1, NULL, &sl6801_core1_ops, s,
                              "sl6801.io_core1", 4);
        memory_region_add_subregion_overlap(&s->armv7m2.container,
                                            0x4000000C, &s->io_core1, 3);

        /*
         * The context-2 control block must be visible in CPU1's private
         * container as well.  Keep it as an alias of the CPU0 copy: the
         * real hardware has one shared block, and a port that installs
         * its own CPU1 entry point writes it from CPU0.
         */
        memory_region_init_alias(&s->ctx2_regs1, NULL, "sl6801.ctx2_regs1",
                                 &s->ctx2_regs, 0, 0x10);
        memory_region_add_subregion_overlap(&s->armv7m2.container,
                                            0x30000600, &s->ctx2_regs1, 3);

        /* The baseband IRQ line is visible to both cores' NVICs; each
         * core only takes it if it enabled IRQ26 in its own NVIC. */
        s->bt_irq2 = qdev_get_gpio_in(armv7m2, SL6801_BT_IRQ);

        armv7m_load_kernel(ARM_CPU(s->armv7m2.cpu), NULL,
                           SL6801_CPU1_BOOT_BASE, SL6801_CPU1_BOOT_SIZE);
    }

    /* Research release for a port-provided CPU1 entry (see the callback). */
    s->cpu1_release_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                         sl6801_cpu1_release_tick, s);
    timer_mod(s->cpu1_release_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 10);

    /* Periodic PC sampler: catches tight hangs without false WFI reports. */
    s->hang_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sl6801_hang_tick, s);
    timer_mod(s->hang_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100 * 1000 * 1000);

    /*
     * Keep the view-event bit alive after storage init on the single-core
     * profile (see sl6801_touch_rekick).  The timer is harmless without an
     * SD image because the callback then does nothing.
     */
    s->touch_rekick_timer = timer_new_ns(QEMU_CLOCK_REALTIME,
                                         sl6801_touch_rekick, s);
    timer_mod(s->touch_rekick_timer,
              qemu_clock_get_ns(QEMU_CLOCK_REALTIME) +
              SL6801_TOUCH_REKICK_MS * 1000000ULL);
    s->wake_fallback_timer = timer_new_ms(QEMU_CLOCK_REALTIME,
                                          sl6801_wake_fallback, s);

    /*
     * Create a small LCD console immediately so the GUI can attach before
     * the stock UI reaches its first flush.  The image is a synthetic
     * bring-up welcome screen; the real LCD model will replace it.
     */
    sl6801_panel_config(s);
    s->lcd_con = graphic_console_init(DEVICE(armv7m), 0,
                                      &sl6801_lcd_gfx_ops, s);
    if (s->lcd_con) {
        s->lcd_surface = qemu_create_displaysurface(128, 160);
        if (s->lcd_surface) {
            dpy_gfx_replace_surface(s->lcd_con, s->lcd_surface);
            if (s->panel_welcome) {
                sl6801_lcd_welcome(s);
                dpy_gfx_update(s->lcd_con, 0, 0, 128, 160);
            } else {
                /* Match the hardware: the glass stays dark until the
                 * guest releases reset and initializes the panel. */
                sl6801_lcd_blank(s);
            }
        }
    }

    /* DWT must sit above QEMU's default PPB region. */
    memory_region_init_io(&s->dwt, NULL, &sl6801_dwt_ops, s, "sl6801.dwt",
                          SL6801_DWT_SIZE);
    memory_region_add_subregion_overlap(&s->armv7m.container, SL6801_DWT_BASE,
                                        &s->dwt, 1);

    /*
     * Load the SPI dump into the XIP RAM region directly.  QEMU's usual
     * armv7m_load_kernel() path registers the image as a deferred ROM blob,
     * which is only copied in on the first reset; that would overwrite the
     * mutable NV image we load below.  We still call it (with a NULL image)
     * because every M-profile board must register the CPU reset handler.
     */
    if (s->flash_path && s->flash_path[0]) {
        uint8_t *base = (uint8_t *)memory_region_get_ram_ptr(&s->xip);
        FILE *f = fopen(s->flash_path, "rb");
        size_t n;

        if (!f) {
            error_report("Could not open flash image '%s'", s->flash_path);
            exit(1);
        }
        n = fread(base, 1, SL6801_XIP_SIZE, f);
        if (n < SL6801_XIP_SIZE) {
            memset(base + n, 0xff, SL6801_XIP_SIZE - n);
        }
        fclose(f);
    }
    armv7m_load_kernel(ARM_CPU(first_cpu), NULL,
                       SL6801_XIP_BASE, SL6801_XIP_SIZE);

    /*
     * Optional persistent NOR image.  The stock PSMP key/value store lives
     * at flash 0x1FC000 and is programmed through the SPI controller; keep
     * those updates in a mutable copy of the SPI dump so settings survive
     * across runs.
     */
    sl6801_flash_nv_init(s);
    sl6801_time_hle_apply(s);

    /*
     * M1 fallback: preserve the boot context that the mask ROM normally
     * prepares.  The M2 real-ROM path uses a GDB fixup at 0x820470 until
     * the real ROM boot context protocol is reproduced.
     */
    if (!real_rom) {
        memory_region_init_ram(&s->boot_ctx, NULL, "sl6801.boot_ctx", 0x140,
                               &error_fatal);
        {
            uint8_t *ctx = (uint8_t *)memory_region_get_ram_ptr(&s->boot_ctx);
            uint8_t *flash = (uint8_t *)memory_region_get_ram_ptr(&s->xip);
            uint32_t firm_off = 0xE000;

            memset(ctx, 0, 0x140);
            *(uint32_t *)(ctx + 0x00) = firm_off;
            memcpy(ctx + 0xEC, flash + firm_off, 0x30);
            if (s->flash_path && s->flash_path[0]) {
                FILE *f = fopen(s->flash_path, "rb");
                if (f) {
                    if (fseek(f, firm_off, SEEK_SET) == 0) {
                        if (fread(ctx + 0xEC, 1, 0x30, f) != 0x30) {
                            memset(ctx + 0xEC, 0, 0x30);
                        }
                    }
                    fclose(f);
                }
            }
        }
        memory_region_set_readonly(&s->boot_ctx, true);
        memory_region_add_subregion_overlap(system_memory, 0x82C940,
                                            &s->boot_ctx, 2);
    }

    /*
     * In-QEMU ViewTask patch.  The reset hook applies the static cave/XIP
     * writes once the flash image is loaded and re-arms the internal
     * breakpoint.  The VM state hook owns the breakpoint stop: it patches
     * the live descriptor and the RAM copies, then resumes the VM through a
     * bottom half so we never call vm_start() from inside vm_state_notify().
     *
     * With -S the guest is parked for an external debugger, which applies
     * the same patch set itself; stay out of its way (the GDB fallback in
     * the GUI passes viewtask-local=off explicitly).
     */
    if ((s->viewtask_local || s->bt_hle) && autostart) {
        /*
         * QEMU 8.2's cpu_handle_guest_debug() unconditionally calls into the
         * gdbstub bookkeeping (gdb_set_stop_cpu()).  Initialise that state
         * without opening a socket or chardev: "none" keeps the stub
         * RS_INACTIVE, so no external GDB can attach, but the debug stop is
         * safe.  This is not a GDB connection.
         */
        if (gdbserver_start("none") < 0) {
            warn_report("sl6801: cannot initialise debug-stop state; "
                        "viewtask-local and bt-hle disabled");
            s->bt_hle = false;
        } else {
            if (s->viewtask_local) {
                s->viewtask_resume_bh =
                    qemu_bh_new(sl6801_viewtask_resume, s);
                qemu_add_vm_change_state_handler(sl6801_viewtask_vm_state,
                                                 s);
                qemu_register_reset(sl6801_viewtask_reset, s);
            }
            if (s->bt_hle) {
                sl6801_bt_start(s);
            }
        }
    } else if (s->viewtask_local) {
        fprintf(stderr,
                "sl6801: viewtask-local disabled for a parked CPU (-S); "
                "use the GDB patch or start without -S\n");
    }
    if (s->bt_hle && !autostart) {
        fprintf(stderr,
                "sl6801-bt: bt-hle disabled for a parked CPU (-S)\n");
        s->bt_hle = false;
    }

    qemu_register_reset(sl6801_clk_reset, s);
    qemu_register_reset(sl6801_cpld_reset, s);
    qemu_register_reset(sl6801_lcd_reset, s);
    qemu_register_reset(sl6801_dma_reset, s);
    qemu_register_reset(sl6801_bb_reset, s);
}

static char *sl6801_get_rom(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    return g_strdup(s->rom_path ? s->rom_path : "");
}

static char *sl6801_get_sd_image(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    return g_strdup(s->sd_image_path);
}

static void sl6801_set_sd_image(Object *obj, const char *value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    g_free(s->sd_image_path);
    s->sd_image_path = g_strdup(value);
}

static char *sl6801_get_usb_host_chardev(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    return g_strdup(s->usb_host_chardev ? s->usb_host_chardev : "");
}

static void sl6801_set_usb_host_chardev(Object *obj, const char *value,
                                        Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    g_free(s->usb_host_chardev);
    s->usb_host_chardev = g_strdup(value);
}

static void sl6801_set_rom(Object *obj, const char *value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    g_free(s->rom_path);
    s->rom_path = g_strdup(value);
}

static char *sl6801_get_rom_stub(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    return g_strdup(s->rom_stub_path ? s->rom_stub_path : "");
}

static void sl6801_set_rom_stub(Object *obj, const char *value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    g_free(s->rom_stub_path);
    s->rom_stub_path = g_strdup(value);
}

static char *sl6801_get_trampolines(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    return g_strdup(s->trampolines_path ? s->trampolines_path : "");
}

static void sl6801_set_trampolines(Object *obj, const char *value,
                                   Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    g_free(s->trampolines_path);
    s->trampolines_path = g_strdup(value);
}

static char *sl6801_get_flash(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    return g_strdup(s->flash_path ? s->flash_path : "");
}

static void sl6801_set_flash(Object *obj, const char *value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    g_free(s->flash_path);
    s->flash_path = g_strdup(value);
}

static char *sl6801_get_flash_nv(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    return g_strdup(s->flash_nv_path ? s->flash_nv_path : "");
}

static void sl6801_set_flash_nv(Object *obj, const char *value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    g_free(s->flash_nv_path);
    s->flash_nv_path = g_strdup(value);
}

static char *sl6801_get_bank004(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    return g_strdup(s->bank004_path ? s->bank004_path : "");
}

static void sl6801_set_bank004(Object *obj, const char *value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    g_free(s->bank004_path);
    s->bank004_path = g_strdup(value);
}

static void sl6801_get_refclk_hz(Object *obj, Visitor *v, const char *name,
                                  void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value = s->refclk_hz ? s->refclk_hz : (uint32_t)SL6801_REFCLK_HZ;
    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_set_refclk_hz(Object *obj, Visitor *v, const char *name,
                                  void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    s->refclk_hz = value;
}

static bool sl6801_get_rtc_override(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    return s->rtc_override;
}

static void sl6801_set_rtc_override(Object *obj, bool value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    if (value && !s->rtc_override) {
        s->rtc_base_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    s->rtc_override = value;
}

static void sl6801_get_rtc_epoch(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value = s->rtc_epoch;
    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_set_rtc_epoch(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    s->rtc_epoch = value;
    s->rtc_base_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static bool sl6801_get_usb_host(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    return s->usb_host;
}

static void sl6801_set_usb_host(Object *obj, bool value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    s->usb_host = value;
}

static bool sl6801_get_trace_mmio(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    return s->trace_mmio;
}

static void sl6801_set_trace_mmio(Object *obj, bool value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    s->trace_mmio = value;
}

static bool sl6801_get_high_rom_hle(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    return s->high_rom_hle;
}

static void sl6801_set_high_rom_hle(Object *obj, bool value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    s->high_rom_hle = value;
}

static bool sl6801_get_viewtask_local(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    return s->viewtask_local;
}

static void sl6801_set_viewtask_local(Object *obj, bool value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    s->viewtask_local = value;
}

/* ------------------------------------------------------------------ */
/* Generic DMA SRAM-window property                                    */
/* ------------------------------------------------------------------ */

static void sl6801_get_dma_sram_limit(Object *obj, Visitor *v,
                                      const char *name, void *opaque,
                                      Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value = s->dma_sram_limit;

    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_set_dma_sram_limit(Object *obj, Visitor *v,
                                      const char *name, void *opaque,
                                      Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    s->dma_sram_limit = value;
}

/* ------------------------------------------------------------------ */
/* Hang detector properties                                            */
/* ------------------------------------------------------------------ */

static bool sl6801_get_hang_detect(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    return s->hang_detect;
}

static void sl6801_set_hang_detect(Object *obj, bool value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    s->hang_detect = value;
}

static void sl6801_get_hang_ms(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value = s->hang_ms;

    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_set_hang_ms(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (value == 0) {
        value = SL6801_HANG_PERIOD_MS;
    }
    s->hang_ms = value;
}

static char *sl6801_get_hang_action(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    switch (s->hang_action) {
    case SL6801_HANG_ACTION_PAUSE:
        return g_strdup("pause");
    case SL6801_HANG_ACTION_EXIT:
        return g_strdup("exit");
    case SL6801_HANG_ACTION_NONE:
    default:
        return g_strdup("none");
    }
}

static void sl6801_set_hang_action(Object *obj, const char *value,
                                   Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    if (!strcmp(value, "none")) {
        s->hang_action = SL6801_HANG_ACTION_NONE;
    } else if (!strcmp(value, "pause")) {
        s->hang_action = SL6801_HANG_ACTION_PAUSE;
    } else if (!strcmp(value, "exit")) {
        s->hang_action = SL6801_HANG_ACTION_EXIT;
    } else {
        error_setg(errp, "invalid hang-action '%s' "
                   "(expected none, pause or exit)", value);
    }
}

/* --------------------------------------------------------------------- *
 * Key ADC raw-value properties.
 *
 *   kadc-raw-ch0 .. kadc-raw-ch9   per-channel 12-bit value
 *   kadc-raw                       alias for channel 1 (front-panel key)
 *
 * Idle is 0x0fff.  A value below the flash threshold table produces the
 * keycode from emulator/docs/adc.md.
 * --------------------------------------------------------------------- */

static int sl6801_kadc_prop_channel(const char *name)
{
    int ch;

    if (!strcmp(name, "kadc-raw")) {
        return 1;
    }
    if (sscanf(name, "kadc-raw-ch%d", &ch) == 1 &&
        ch >= 0 && ch < SL6801_KADC_CHANNELS) {
        return ch;
    }
    return -1;
}

static void sl6801_get_kadc_raw(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    int ch = sl6801_kadc_prop_channel(name);
    uint32_t value = ch >= 0 ? s->kadc_raw[ch] : SL6801_KADC_IDLE;

    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_set_kadc_raw(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    int ch = sl6801_kadc_prop_channel(name);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (ch < 0) {
        return;
    }
    s->kadc_raw[ch] = value & 0xFFF;
    s->kadc_raw_valid[ch] = true;
    s->kadc_raw_user[ch] = true;
}

/* ------------------------------------------------------------------ */
/* PMU properties                                                      */
/* ------------------------------------------------------------------ */

static void sl6801_get_boot_decision(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value = s->boot_decision;

    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_set_boot_decision(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    /*
     * Bootloader 0x8204EC / FUN_0xC08930:
     *   flag = ((pmu[0x23] >> 6) << 1) | (pmu[0x00] & 1)
     * pmu[0x23] bits 7:6 must both be set to make the high part 3,
     * therefore flag 6/7 needs 0xC0 in register 0x23:
     *   7 = USB/PC update (plus pmu[0x00] bit0)
     *   6 = SD update      (no pmu[0x00] bit0)
     *   0 = normal firmware boot
     */
    s->boot_decision = value;
    s->pmu_reg[0x00] = (s->pmu_reg[0x00] & ~1u) | (value & 1);
    s->pmu_reg[0x23] =
        (s->pmu_reg[0x23] & ~0xC0u) | ((value & 2) ? 0xC0 : 0);
}

static bool sl6801_get_pmu_vbus(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    return (s->pmu_reg[0x2A] & 0x04) != 0;
}

static void sl6801_set_pmu_vbus(Object *obj, bool value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    bool old = (s->pmu_reg[0x2A] & 0x04) != 0;

    if (value) {
        s->pmu_reg[0x2A] |= 0x04;
    } else {
        s->pmu_reg[0x2A] &= ~0x04u;
    }

    /*
     * The stock PMU driver caches the vbus/charger state and only
     * re-reads PMU register 0x2A when a vbus event arrives (see
     * FUN_00cf9618 / FUN_00d47470).  Change the event flags in
     * register 0x30 and pulse IRQ 3, exactly like the real PMU does:
     *
     *   0x30 bit 3 (0x08) - vbus in
     *   0x30 bit 4 (0x10) - vbus out
     *
     * Only the latest level is kept (the opposite pending bit is
     * cleared), so a property set before boot cannot leave a stale
     * "vbus in" event next to a fresh "vbus out".
     *
     * Without this the cached "+0x1a" stays at 1 (charger present) and
     * battery display/timer stay in charging mode even when the GUI
     * switch is off.
     */
    if (old != value) {
        if (value) {
            s->pmu_reg[0x30] |= 0x08;       /* vbus in */
            s->pmu_reg[0x30] &= ~0x10u;     /* drop stale vbus out */
        } else {
            s->pmu_reg[0x30] |= 0x10;       /* vbus out */
            s->pmu_reg[0x30] &= ~0x08u;     /* drop stale vbus in */
        }
        sl6801_pmu_irq_pulse(s);
    }
}

static bool sl6801_get_jack_present(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    return s->jack_present;
}

static void sl6801_set_jack_present(Object *obj, bool value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    s->jack_present = value;
    if (value) {
        s->cpld_status |= SL6801_CPLD_JACK_PRESENT;
    } else {
        s->cpld_status &= ~SL6801_CPLD_JACK_PRESENT;
    }
}

static void sl6801_get_battery_code(Object *obj, Visitor *v,
                                    const char *name, void *opaque,
                                    Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value = s->pmu_reg[0x2E] & 0xFF;

    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_set_battery_code(Object *obj, Visitor *v,
                                    const char *name, void *opaque,
                                    Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    s->pmu_reg[0x2E] = value & 0xFF;
}

static void sl6801_wake_fallback(void *opaque)
{
    SL6801MachineState *s = opaque;

    /*
     * The timeout/deep-sleep path can mask the PMU IRQ, so the POWER press
     * is never seen by the guest.  If the firmware has not re-enabled the
     * backlight within the grace period, reboot the board as the real PMU
     * would after a power-key wake from a powered-down state.
     */
    if (!s->sleeping) {
        return;
    }
    s->sleeping = false;
    qemu_system_reset_request(SHUTDOWN_CAUSE_HOST_QMP_SYSTEM_RESET);
}

static char *sl6801_get_power_button(Object *obj, Error **errp)
{
    return g_strdup("none");
}

static void sl6801_set_power_button(Object *obj, const char *value,
                                    Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    /*
     * PMU event register 0x31 (decoded by FUN_00cf9618):
     *   0x40 = power key press
     *   0x10 = power key release
     *   0x20 = power key long press
     */
    if (!strcmp(value, "press")) {
        s->pmu_reg[0x31] |= 0x40;
        if (s->sleeping && s->wake_fallback_timer) {
            timer_mod(s->wake_fallback_timer,
                      qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1500);
        }
    } else if (!strcmp(value, "release")) {
        s->pmu_reg[0x31] |= 0x10;
    } else if (!strcmp(value, "long")) {
        s->pmu_reg[0x31] |= 0x20;
    } else if (!strcmp(value, "none")) {
        s->pmu_reg[0x31] = 0;
    } else {
        error_setg(errp, "invalid power-button '%s' "
                   "(expected press, release, long or none)", value);
        return;
    }
    sl6801_pmu_irq_pulse(s);
}

static void sl6801_get_pmu_event(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value = s->pmu_reg[0x31] & 0xFF;

    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_set_pmu_event(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    s->pmu_reg[0x31] |= value & 0xFF;
    sl6801_pmu_irq_pulse(s);
}

/* ------------------------------------------------------------------ */
/* CST816D touch injection properties                                  */
/* ------------------------------------------------------------------ */

static void sl6801_get_touch_x(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value = s->touch_x;

    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_set_touch_x(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    /*
     * The stock driver accepts x <= 128 (0x80).  A value of 128 is useful
     * because it mirrors to screen x=0 through tp_hor - x.
     */
    if (value > SL6801_TOUCH_X_MAX) {
        value = SL6801_TOUCH_X_MAX;
    }
    if (s->touch_pressed && value != s->touch_x) {
        s->touch_moved = true;
    }
    s->touch_x = value;
}

static void sl6801_get_touch_y(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value = s->touch_y;

    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_set_touch_y(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (value > SL6801_TOUCH_Y_MAX) {
        value = SL6801_TOUCH_Y_MAX;
    }
    if (s->touch_pressed && value != s->touch_y) {
        s->touch_moved = true;
    }
    s->touch_y = value;
}

static bool sl6801_get_touch_pressed(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    return s->touch_pressed;
}

static void sl6801_set_touch_pressed(Object *obj, bool value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    if (value && !s->touch_pressed) {
        s->touch_moved = false;
    }
    s->touch_pressed = value;
}

static void sl6801_get_touch_gesture(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value = s->touch_gesture;

    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_set_touch_gesture(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    s->touch_gesture = value & 0xFF;
}

static bool sl6801_get_backlight_on(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    return s->backlight_on;
}

static void sl6801_set_backlight_on(Object *obj, bool value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    if (value && s->backlight_level == 0) {
        s->backlight_level = SL6801_BACKLIGHT_DEFAULT;
    }
    sl6801_backlight_program(s, value);
}

static void sl6801_get_backlight_level(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value = s->backlight_level;

    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_set_backlight_level(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (value > 100) {
        value = 100;
    }
    s->backlight_level = value;
    sl6801_backlight_program(s, value > 0);
}

/* ------------------------------------------------------------------ */
/* Panel protocol state (debug)                                        */
/* ------------------------------------------------------------------ */

static bool sl6801_get_panel_sleep(Object *obj, Error **errp)
{
    return SMARTLINK_SL6801_MACHINE(obj)->dcs_sleep;
}

static void sl6801_set_panel_sleep(Object *obj, bool value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    s->dcs_sleep = value;
    s->dcs_dirty = true;
}

static bool sl6801_get_panel_display_on(Object *obj, Error **errp)
{
    return SMARTLINK_SL6801_MACHINE(obj)->dcs_display_on;
}

static void sl6801_set_panel_display_on(Object *obj, bool value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    s->dcs_display_on = value;
    s->dcs_dirty = true;
}

static bool sl6801_get_panel_powered(Object *obj, Error **errp)
{
    return SMARTLINK_SL6801_MACHINE(obj)->dcs_powered;
}

static void sl6801_set_panel_powered(Object *obj, bool value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    s->dcs_powered = value;
    s->dcs_dirty = true;
}

static bool sl6801_get_panel_visible(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    return !s->dcs_sleep && s->dcs_display_on &&
           (!s->panel_needs_power_cmd || s->dcs_powered) &&
           s->backlight_on && s->backlight_level > 0;
}

static bool sl6801_get_panel_ramwr(Object *obj, Error **errp)
{
    return SMARTLINK_SL6801_MACHINE(obj)->dcs_ramwr;
}

static bool sl6801_get_panel_dma_order_ok(Object *obj, Error **errp)
{
    return !SMARTLINK_SL6801_MACHINE(obj)->panel_before_dma;
}

static bool sl6801_get_lcd_dma_configured(Object *obj, Error **errp)
{
    return SMARTLINK_SL6801_MACHINE(obj)->lcddma_configured;
}

static bool sl6801_get_lcd_dma_started(Object *obj, Error **errp)
{
    return SMARTLINK_SL6801_MACHINE(obj)->lcddma_started;
}

static bool sl6801_get_panel_trace(Object *obj, Error **errp)
{
    return SMARTLINK_SL6801_MACHINE(obj)->panel_trace;
}

static void sl6801_set_panel_ro_bool(Object *obj, bool value, Error **errp)
{
    (void)obj;
    (void)value;
}

static void sl6801_set_panel_trace(Object *obj, bool value, Error **errp)
{
    SMARTLINK_SL6801_MACHINE(obj)->panel_trace = value;
}

static bool sl6801_get_panel_welcome(Object *obj, Error **errp)
{
    return SMARTLINK_SL6801_MACHINE(obj)->panel_welcome;
}

static void sl6801_set_panel_welcome(Object *obj, bool value, Error **errp)
{
    SMARTLINK_SL6801_MACHINE(obj)->panel_welcome = value;
}

static void sl6801_get_panel_u32(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value;

    if (!strcmp(name, "panel-power")) {
        value = s->dcs_power;
    } else if (!strcmp(name, "panel-last-command")) {
        value = s->dcs_last_cmd;
    } else if (!strcmp(name, "panel-command-count")) {
        value = s->dcs_cmd_count;
    } else if (!strcmp(name, "panel-dma-dropped")) {
        value = s->panel_dma_dropped;
    } else if (!strcmp(name, "panel-x0")) {
        value = s->dcs_x0;
    } else if (!strcmp(name, "panel-x1")) {
        value = s->dcs_x1;
    } else if (!strcmp(name, "panel-y0")) {
        value = s->dcs_y0;
    } else if (!strcmp(name, "panel-y1")) {
        value = s->dcs_y1;
    } else {
        value = 0;
    }
    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_set_panel_u32(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (!strcmp(name, "panel-power")) {
        s->dcs_power = value & 0xff;
        s->dcs_powered = (s->dcs_power & 1) != 0;
        s->dcs_dirty = true;
    } else if (!strcmp(name, "panel-x0")) {
        s->dcs_x0 = value & 0xffff;
        s->dcs_dirty = true;
    } else if (!strcmp(name, "panel-x1")) {
        s->dcs_x1 = value & 0xffff;
        s->dcs_dirty = true;
    } else if (!strcmp(name, "panel-y0")) {
        s->dcs_y0 = value & 0xffff;
        s->dcs_dirty = true;
    } else if (!strcmp(name, "panel-y1")) {
        s->dcs_y1 = value & 0xffff;
        s->dcs_dirty = true;
    }
    /* last-command / command-count are read-only in practice. */
}

/* GPIO debug properties: output latch per port + write tracing. */
static bool sl6801_get_gpio_model(Object *obj, Error **errp)
{
    return SMARTLINK_SL6801_MACHINE(obj)->gpio_model;
}

static void sl6801_set_gpio_model(Object *obj, bool value, Error **errp)
{
    SMARTLINK_SL6801_MACHINE(obj)->gpio_model = value;
}

static bool sl6801_get_gpio_trace(Object *obj, Error **errp)
{
    return SMARTLINK_SL6801_MACHINE(obj)->gpio_trace;
}

static void sl6801_set_gpio_trace(Object *obj, bool value, Error **errp)
{
    SMARTLINK_SL6801_MACHINE(obj)->gpio_trace = value;
}

static void sl6801_get_gpio_out(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    int port = 0;
    uint32_t value;

    (void)sscanf(name, "gpio-out%d", &port);
    if (port < 0 || port > 3) {
        port = 0;
    }
    value = s->gpio_out[port];
    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_get_gpio_in_mask(Object *obj, Visitor *v,
                                    const char *name, void *opaque,
                                    Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    int port = 0;
    uint32_t value;

    (void)sscanf(name, "gpio-in-mask%d", &port);
    if (port < 0 || port > 3) {
        port = 0;
    }
    value = s->gpio_in_mask[port];
    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_set_gpio_in_mask(Object *obj, Visitor *v,
                                    const char *name, void *opaque,
                                    Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    int port = 0;
    uint32_t value;

    (void)sscanf(name, "gpio-in-mask%d", &port);
    if (port < 0 || port > 3) {
        port = 0;
    }
    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    s->gpio_in_mask[port] = value;
}

static void sl6801_get_gpio_in_value(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    int port = 0;
    uint32_t value;

    (void)sscanf(name, "gpio-in-value%d", &port);
    if (port < 0 || port > 3) {
        port = 0;
    }
    value = s->gpio_in_value[port];
    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_set_gpio_in_value(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    int port = 0;
    uint32_t value;

    (void)sscanf(name, "gpio-in-value%d", &port);
    if (port < 0 || port > 3) {
        port = 0;
    }
    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    s->gpio_in_value[port] = value;
}

static char *sl6801_get_sram_regions(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    return g_strdup(s->sram_regions_arg ? s->sram_regions_arg : "");
}

static void sl6801_set_sram_regions(Object *obj, const char *value,
                                    Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    g_free(s->sram_regions_arg);
    s->sram_regions_arg = g_strdup(value ? value : "");
}

static bool sl6801_get_sram_trace(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    return s->sram_trace;
}

static void sl6801_set_sram_trace(Object *obj, bool value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    s->sram_trace = value;
}

static bool sl6801_get_sram_conflict_stop(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    return s->sram_conflict_stop;
}

static void sl6801_set_sram_conflict_stop(Object *obj, bool value,
                                          Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);

    s->sram_conflict_stop = value;
    if (!value) {
        s->sram_stop_pending = false;
    }
}

static bool sl6801_get_bt_hle(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    return s->bt_hle;
}

static void sl6801_set_bt_hle(Object *obj, bool value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    s->bt_hle = value;
}

static char *sl6801_get_bt_hle_addr(Object *obj, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    return g_strdup(s->bt_hle_addr ? s->bt_hle_addr : "");
}

static void sl6801_set_bt_hle_addr(Object *obj, const char *value, Error **errp)
{
    SL6801MachineState *s = SMARTLINK_SL6801_MACHINE(obj);
    g_free(s->bt_hle_addr);
    s->bt_hle_addr = g_strdup(value);
}

static void sl6801_machine_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char *const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("cortex-m4"),
        NULL,
    };

    mc->desc = "Smartlink SL6801 (Cortex-M4F)";
    mc->init = sl6801_init;
    mc->min_cpus = 1;
    mc->max_cpus = 2;
    mc->default_cpus = 2;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m4");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 0;
    mc->ignore_memory_transaction_failures = true;

    object_class_property_add_str(oc, "rom",
                                  sl6801_get_rom, sl6801_set_rom);
    object_class_property_add_str(oc, "rom-stub",
                                  sl6801_get_rom_stub, sl6801_set_rom_stub);
    object_class_property_add_str(oc, "flash",
                                  sl6801_get_flash, sl6801_set_flash);
    object_class_property_add_str(oc, "flash-nv",
                                  sl6801_get_flash_nv, sl6801_set_flash_nv);
    object_class_property_add_str(oc, "bank004",
                                  sl6801_get_bank004, sl6801_set_bank004);
    object_class_property_add_str(oc, "sd-image",
                                  sl6801_get_sd_image, sl6801_set_sd_image);
    object_class_property_add_str(oc, "usb-host-chardev",
                                  sl6801_get_usb_host_chardev,
                                  sl6801_set_usb_host_chardev);
    object_class_property_add_str(oc, "trampolines",
                                  sl6801_get_trampolines,
                                  sl6801_set_trampolines);
    object_class_property_add_bool(oc, "high-rom-hle",
                                   sl6801_get_high_rom_hle,
                                   sl6801_set_high_rom_hle);
    object_class_property_add_bool(oc, "bt-hle",
                                   sl6801_get_bt_hle,
                                   sl6801_set_bt_hle);
    object_class_property_add_str(oc, "bt-hle-addr",
                                  sl6801_get_bt_hle_addr,
                                  sl6801_set_bt_hle_addr);
    object_class_property_add_bool(oc, "viewtask-local",
                                   sl6801_get_viewtask_local,
                                   sl6801_set_viewtask_local);
    object_class_property_add(oc, "refclk-hz", "uint32",
                              sl6801_get_refclk_hz, sl6801_set_refclk_hz,
                              NULL, NULL);
    object_class_property_add_bool(oc, "rtc-override",
                                   sl6801_get_rtc_override,
                                   sl6801_set_rtc_override);
    object_class_property_add(oc, "rtc-epoch", "uint32",
                              sl6801_get_rtc_epoch, sl6801_set_rtc_epoch,
                              NULL, NULL);
    object_class_property_add_bool(oc, "trace-mmio",
                                   sl6801_get_trace_mmio,
                                   sl6801_set_trace_mmio);
    object_class_property_add_str(oc, "sram-regions",
                                  sl6801_get_sram_regions,
                                  sl6801_set_sram_regions);
    object_class_property_add_bool(oc, "sram-trace",
                                   sl6801_get_sram_trace,
                                   sl6801_set_sram_trace);
    object_class_property_add_bool(oc, "sram-conflict-stop",
                                   sl6801_get_sram_conflict_stop,
                                   sl6801_set_sram_conflict_stop);

    object_class_property_add(oc, "dma-sram-limit", "uint32",
                              sl6801_get_dma_sram_limit,
                              sl6801_set_dma_sram_limit, NULL, NULL);

    object_class_property_add_bool(oc, "hang-detect",
                                   sl6801_get_hang_detect,
                                   sl6801_set_hang_detect);
    object_class_property_add(oc, "hang-ms", "uint32",
                              sl6801_get_hang_ms, sl6801_set_hang_ms,
                              NULL, NULL);
    object_class_property_add_str(oc, "hang-action",
                                  sl6801_get_hang_action,
                                  sl6801_set_hang_action);

    for (int i = 0; i < SL6801_KADC_CHANNELS; i++) {
        char *name = g_strdup_printf("kadc-raw-ch%d", i);
        object_class_property_add(oc, name, "uint32",
                                  sl6801_get_kadc_raw,
                                  sl6801_set_kadc_raw, NULL, NULL);
        g_free(name);
    }
    object_class_property_add(oc, "kadc-raw", "uint32",
                              sl6801_get_kadc_raw, sl6801_set_kadc_raw,
                              NULL, NULL);

    object_class_property_add(oc, "boot-decision", "uint32",
                              sl6801_get_boot_decision,
                              sl6801_set_boot_decision, NULL, NULL);
    object_class_property_add_bool(oc, "pmu-vbus",
                                   sl6801_get_pmu_vbus,
                                   sl6801_set_pmu_vbus);
    object_class_property_add_bool(oc, "usb-host",
                                   sl6801_get_usb_host,
                                   sl6801_set_usb_host);
    object_class_property_add_bool(oc, "jack-present",
                                   sl6801_get_jack_present,
                                   sl6801_set_jack_present);
    object_class_property_add_bool(oc, "backlight-on",
                                   sl6801_get_backlight_on,
                                   sl6801_set_backlight_on);
    object_class_property_add(oc, "backlight-level", "uint32",
                              sl6801_get_backlight_level,
                              sl6801_set_backlight_level, NULL, NULL);
    object_class_property_add_bool(oc, "panel-sleep",
                                   sl6801_get_panel_sleep,
                                   sl6801_set_panel_sleep);
    object_class_property_add_bool(oc, "panel-display-on",
                                   sl6801_get_panel_display_on,
                                   sl6801_set_panel_display_on);
    object_class_property_add_bool(oc, "panel-powered",
                                   sl6801_get_panel_powered,
                                   sl6801_set_panel_powered);
    object_class_property_add_bool(oc, "panel-ramwr",
                                   sl6801_get_panel_ramwr,
                                   sl6801_set_panel_ro_bool);
    object_class_property_add_bool(oc, "panel-dma-order-ok",
                                   sl6801_get_panel_dma_order_ok,
                                   sl6801_set_panel_ro_bool);
    object_class_property_add_bool(oc, "lcd-dma-configured",
                                   sl6801_get_lcd_dma_configured,
                                   sl6801_set_panel_ro_bool);
    object_class_property_add_bool(oc, "lcd-dma-started",
                                   sl6801_get_lcd_dma_started,
                                   sl6801_set_panel_ro_bool);
    object_class_property_add(oc, "panel-dma-dropped", "uint32",
                              sl6801_get_panel_u32,
                              sl6801_set_panel_u32, NULL, NULL);
    object_class_property_add_bool(oc, "panel-visible",
                                   sl6801_get_panel_visible,
                                   sl6801_set_panel_ro_bool);
    object_class_property_add_bool(oc, "panel-trace",
                                   sl6801_get_panel_trace,
                                   sl6801_set_panel_trace);
    object_class_property_add_bool(oc, "panel-welcome",
                                   sl6801_get_panel_welcome,
                                   sl6801_set_panel_welcome);
    object_class_property_add(oc, "panel-power", "uint32",
                              sl6801_get_panel_u32,
                              sl6801_set_panel_u32, NULL, NULL);
    object_class_property_add(oc, "panel-last-command", "uint32",
                              sl6801_get_panel_u32,
                              sl6801_set_panel_u32, NULL, NULL);
    object_class_property_add(oc, "panel-command-count", "uint32",
                              sl6801_get_panel_u32,
                              sl6801_set_panel_u32, NULL, NULL);
    object_class_property_add(oc, "panel-x0", "uint32",
                              sl6801_get_panel_u32,
                              sl6801_set_panel_u32, NULL, NULL);
    object_class_property_add(oc, "panel-x1", "uint32",
                              sl6801_get_panel_u32,
                              sl6801_set_panel_u32, NULL, NULL);
    object_class_property_add(oc, "panel-y0", "uint32",
                              sl6801_get_panel_u32,
                              sl6801_set_panel_u32, NULL, NULL);
    object_class_property_add(oc, "panel-y1", "uint32",
                              sl6801_get_panel_u32,
                              sl6801_set_panel_u32, NULL, NULL);
    object_class_property_add_bool(oc, "gpio-model",
                                   sl6801_get_gpio_model,
                                   sl6801_set_gpio_model);
    object_class_property_add_bool(oc, "gpio-trace",
                                   sl6801_get_gpio_trace,
                                   sl6801_set_gpio_trace);
    for (int i = 0; i < 4; i++) {
        char name[16];

        snprintf(name, sizeof(name), "gpio-out%d", i);
        object_class_property_add(oc, name, "uint32",
                                  sl6801_get_gpio_out, NULL, NULL, NULL);
        snprintf(name, sizeof(name), "gpio-in-mask%d", i);
        object_class_property_add(oc, name, "uint32",
                                  sl6801_get_gpio_in_mask,
                                  sl6801_set_gpio_in_mask, NULL, NULL);
        snprintf(name, sizeof(name), "gpio-in-value%d", i);
        object_class_property_add(oc, name, "uint32",
                                  sl6801_get_gpio_in_value,
                                  sl6801_set_gpio_in_value, NULL, NULL);
    }
    object_class_property_add(oc, "touch-x", "uint32",
                              sl6801_get_touch_x, sl6801_set_touch_x,
                              NULL, NULL);
    object_class_property_add(oc, "touch-y", "uint32",
                              sl6801_get_touch_y, sl6801_set_touch_y,
                              NULL, NULL);
    object_class_property_add_bool(oc, "touch-pressed",
                                   sl6801_get_touch_pressed,
                                   sl6801_set_touch_pressed);
    object_class_property_add(oc, "touch-gesture", "uint32",
                              sl6801_get_touch_gesture,
                              sl6801_set_touch_gesture, NULL, NULL);

    object_class_property_add(oc, "pmu-battery-code", "uint32",
                              sl6801_get_battery_code,
                              sl6801_set_battery_code, NULL, NULL);
    object_class_property_add_str(oc, "power-button",
                                  sl6801_get_power_button,
                                  sl6801_set_power_button);
    object_class_property_add(oc, "pmu-event", "uint32",
                              sl6801_get_pmu_event,
                              sl6801_set_pmu_event, NULL, NULL);
}

static const TypeInfo sl6801_machine_info = {
    .name = TYPE_SMARTLINK_SL6801_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(SL6801MachineState),
    .instance_init = sl6801_machine_instance_init,
    .class_init = sl6801_machine_class_init,
};

static void sl6801_machine_register_types(void)
{
    type_register_static(&sl6801_machine_info);
}

type_init(sl6801_machine_register_types)
