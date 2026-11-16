/*
 * SL6801 audio output model — PROPOSAL, NOT COMPILED.
 *
 * This file is a design sketch for emulator/qemu/smartlink_sl6801.c.
 * It is intentionally not part of the build.  It documents the minimum
 * register model needed to get the stock firmware from boot to a real
 * PCM stream, plus a WAV/ALSA sink and a spectrum-analyzer tap.
 *
 * Evidence and confidence markers are in docs/audio.md.
 *
 * Summary of the hardware:
 *   0x40009000  4 KiB  music/voice codec registers (control only)
 *   0x40009400  512 B  codec internal table/coefficient RAM (cleared at boot)
 *   0x40001000  4 KiB  8-channel generic DMA, 0x40 bytes per channel
 *   0x40092000  4 KiB  low-level audio DMA engine
 *   0x40099000  4 KiB  auxiliary ADC / jack codec
 *   0x40030000  0x200+  PCM capture window, 16-bit L/R
 *   0x40033000  4 KiB  PCM playback wave RAM, 16-bit L/R
 *
 * Format: signed 16-bit little-endian, 2 channels, interleaved L,R.
 * Rate:   0x40009200[11:8]; default code 7 = 48000.
 *
 * Copyright (c) 2026
 * GPLv2 or later.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/boards.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/core/cpu.h"
#include "exec/address-spaces.h"
#include "audio/audio.h"
#include "qom/object.h"

/* ------------------------------------------------------------------ */
/* Constants                                                          */
/* ------------------------------------------------------------------ */

#define SL6801_AUDIO_BASE        0x40009000
#define SL6801_AUDIO_SIZE        0x1000
#define SL6801_AUDIO_INT_RAM     0x40009400
#define SL6801_AUDIO_INT_RAM_SZ  0x200

#define SL6801_AUDIO_CAP_BASE    0x40030000
#define SL6801_AUDIO_CAP_SIZE    0x1000
#define SL6801_AUDIO_PLAY_BASE   0x40033000
#define SL6801_AUDIO_PLAY_SIZE   0x1000

#define SL6801_DMA_BASE          0x40001000
#define SL6801_DMA_SIZE          0x1000
#define SL6801_DMA_CHANS         8
#define SL6801_DMA_CH_STRIDE     0x40

#define SL6801_AUDIO_DMA_BASE    0x40092000
#define SL6801_AUDIO_DMA_SIZE    0x1000

#define SL6801_AUX_ADC_BASE      0x40099000
#define SL6801_AUX_ADC_SIZE      0x1000

/* Analyzer tap: 32 KiB = 8192 stereo frames. */
#define SL6801_TAP_FRAMES        8192
#define SL6801_TAP_BYTES         (SL6801_TAP_FRAMES * 4)

/* Host output ring: half a second at 48 kHz stereo. */
#define SL6801_OUT_FRAMES        24000
#define SL6801_OUT_BYTES         (SL6801_OUT_FRAMES * 4)

/* Register offsets inside 0x40009000. */
#define A_GLOBAL_CTRL   0x000
#define A_DMA_ROUTE     0x008
#define SL6801_AUDIO_DMA_ROUTE_SHIFT  24
#define SL6801_AUDIO_DMA_CH_MASK      0x1f

#define SL6801_RATE_CODE_SHIFT  8
#define SL6801_RATE_MASK        0xf00

/* ------------------------------------------------------------------ */
/* State                                                              */
/* ------------------------------------------------------------------ */

typedef struct Sl6801AudioState {
    /* back-pointer to the machine, used for guest-RAM volume reads */
    struct SL6801MachineState *machine;

    /* MMIO regions */
    MemoryRegion iomem;       /* 0x40009000 */
    MemoryRegion cap;         /* 0x40030000 */
    MemoryRegion play;        /* 0x40033000 */
    MemoryRegion dma01000;    /* 0x40001000, 8 channels */
    MemoryRegion dma92000;    /* 0x40092000 */
    MemoryRegion aux_adc;     /* 0x40099000 */

    /* codec registers */
    uint32_t reg[SL6801_AUDIO_SIZE / 4];
    uint32_t int_ram[SL6801_AUDIO_INT_RAM_SZ / 4];

    /* generic DMA channels: 8 * 0x40 */
    uint32_t dma_reg[SL6801_DMA_SIZE / 4];
    bool dma_done[SL6801_DMA_CHANS];

    /* 0x40092000 block */
    uint32_t dma2_reg[SL6801_AUDIO_DMA_SIZE / 4];

    /* auxiliary ADC */
    uint32_t aux_reg[SL6801_AUX_ADC_SIZE / 4];

    /* host audio */
    QEMUSoundCard card;
    SWVoiceOut *voice;
    QEMUTimer *out_timer;
    uint32_t rate;
    uint32_t host_rate;         /* rate the voice was opened with */
    bool running;
    bool host_mute;
    uint32_t host_volume;       /* 0..255 for AUD_set_volume_out */

    /* PCM staging: direct CPU writes to 0x40033000 arrive as 16-bit
     * halfwords (L then R). */
    uint16_t play_lo;
    bool play_have_lo;
    uint8_t play_stage[4];
    unsigned play_pos;

    /* host output ring (SPSC: guest/model writes, timer reads) */
    uint8_t out_ring[SL6801_OUT_BYTES];
    uint32_t out_head;                  /* byte index */
    uint32_t out_tail;

    /* analyzer tap: always written, before host volume/mute */
    MemoryRegion tap_mr;                /* RAM, mapped at 0x50010000 */
    uint8_t *tap;
    uint32_t tap_head;                  /* frame counter, monotonic */
} Sl6801AudioState;

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static const uint16_t sl6801_rate_code[16] = {
    0,      /* 0: invalid */
    12000,  /* 1 */
    11025,  /* 2 */
    16000,  /* 3 */
    24000,  /* 4 */
    22050,  /* 5 */
    32000,  /* 6 */
    48000,  /* 7: default */
    44100,  /* 8 */
    96000,  /* 9 */
    88200,  /* 10 */
    176400, /* 11 */
    192000, /* 12 */
    0,
    0,
    0,
};

static uint32_t sl6801_audio_rate_from_reg(uint32_t v)
{
    unsigned code = (v & SL6801_RATE_MASK) >> SL6801_RATE_CODE_SHIFT;

    if (code >= ARRAY_SIZE(sl6801_rate_code) || !sl6801_rate_code[code]) {
        return 48000;
    }
    return sl6801_rate_code[code];
}

/* Open/reopen the host voice at the current guest rate. */
static void sl6801_audio_reopen(Sl6801AudioState *s)
{
    Error *err = NULL;
    struct audsettings as = {
        .freq = s->rate ?: 48000,
        .nchannels = 2,
        .fmt = AUDIO_FORMAT_S16,
        .endianness = 0, /* little-endian */
    };

    if (s->voice) {
        AUD_close_out(&s->card, s->voice);
        s->voice = NULL;
    }
    if (!s->card.state) {
        return;
    }
    s->voice = AUD_open_out(&s->card, NULL, "sl6801.out",
                            s, NULL, &as);
    if (!s->voice) {
        error_report("sl6801-audio: cannot open host voice at %u Hz",
                     as.freq);
        return;
    }
    s->host_rate = as.freq;
    AUD_set_active_out(s->voice, 1);
}

/*
 * Reset/status policy.
 *
 * The firmware polls these bits and must never see all-ones:
 *   0x40009114 bit1   codec ready/busy  -> always 0
 *   0x40009214 bit1   DAC ready/busy    -> always 0
 *   0x40009000 bit31  block enable      -> read back, not all-ones
 *   0x40092010 bit31  DMA busy          -> always 0
 *
 * All other bits are plain read-after-write storage.
 */
static uint64_t sl6801_audio_read(void *opaque, hwaddr off, unsigned size)
{
    Sl6801AudioState *s = opaque;
    uint32_t v;

    if (off + size > SL6801_AUDIO_SIZE) {
        return 0;
    }
    off &= ~3u;
    if (off >= 0x400 && off < 0x600) {
        return s->int_ram[(off - 0x400) / 4];
    }
    v = s->reg[off / 4];
    switch (off) {
    case 0x114:
        v &= ~2u;             /* ready */
        break;
    case 0x214:
        v &= ~2u;
        break;
    default:
        break;
    }
    return v;
}

static void sl6801_audio_write(void *opaque, hwaddr off, uint64_t value,
                               unsigned size)
{
    Sl6801AudioState *s = opaque;

    if (off + size > SL6801_AUDIO_SIZE) {
        return;
    }
    off &= ~3u;
    value = (uint32_t)value;

    if (off >= 0x400 && off < 0x600) {
        s->int_ram[(off - 0x400) / 4] = value;
        return;
    }
    s->reg[off / 4] = value;

    switch (off) {
    case 0x000:
        s->running = !!(value & 0x80000000u);
        break;
    case 0x200: /* DAC rate / enable */
        s->rate = sl6801_audio_rate_from_reg(value);
        if (s->voice && s->rate != s->host_rate) {
            sl6801_audio_reopen(s);
        }
        break;
    case 0x100: /* capture rate; not used by the output sink */
        break;
    default:
        break;
    }
}

static const MemoryRegionOps sl6801_audio_ops = {
    .read = sl6801_audio_read,
    .write = sl6801_audio_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* PCM sink + analyzer tap                                            */
/* ------------------------------------------------------------------ */

/*
 * Push one stereo frame (4 bytes, S16 L/R).  Called from the direct
 * 0x40033000 path and from the DMA path.
 *
 * The tap is written first and unconditionally: it must keep working
 * with -audiodev none, host mute or zero host volume.
 */
static void sl6801_audio_put_frame(Sl6801AudioState *s,
                                   const uint8_t frame[4])
{
    uint32_t next;

    /* analyzer tap: ring of 8192 frames, head is a monotonic frame count */
    memcpy(s->tap + (s->tap_head % SL6801_TAP_FRAMES) * 4, frame, 4);
    s->tap_head++;

    if (!s->running || s->host_mute) {
        return;
    }
    next = (s->out_head + 4) % sizeof(s->out_ring);
    if (next == s->out_tail) {
        return; /* host ring full: drop, never block the vCPU */
    }
    memcpy(s->out_ring + s->out_head, frame, 4);
    s->out_head = next;
}

/* Direct CPU writes to the playback window: 16-bit L then R. */
static void sl6801_audio_play_write(void *opaque, hwaddr off,
                                    uint64_t value, unsigned size)
{
    Sl6801AudioState *s = opaque;
    uint8_t frame[4];

    if (size == 4) {
        /* a full 32-bit frame: L in low half, R in high half */
        frame[0] = value & 0xff;
        frame[1] = (value >> 8) & 0xff;
        frame[2] = (value >> 16) & 0xff;
        frame[3] = (value >> 24) & 0xff;
        sl6801_audio_put_frame(s, frame);
        return;
    }
    if (size != 2) {
        return; /* byte writes are not used by the firmware */
    }
    if (!s->play_have_lo) {
        s->play_lo = (uint16_t)value;
        s->play_have_lo = true;
        return;
    }
    frame[0] = s->play_lo & 0xff;
    frame[1] = s->play_lo >> 8;
    frame[2] = (uint16_t)value & 0xff;
    frame[3] = (uint16_t)value >> 8;
    s->play_have_lo = false;
    sl6801_audio_put_frame(s, frame);
}

/*
 * Capture window: the firmware reads 16-bit L/R here after starting the
 * capture engine at 0x40011010.  Return silence by default; return the
 * last pushed frame if loopback is enabled (useful for the boot
 * self-test).
 */
static uint64_t sl6801_audio_cap_read(void *opaque, hwaddr off,
                                      unsigned size)
{
    Sl6801AudioState *s = opaque;
    uint32_t idx;

    if (!s->tap_head) {
        return 0;
    }
    if (size == 2) {
        idx = (s->tap_head - 1) % SL6801_TAP_FRAMES;
        return (off & 2) ? ((uint16_t *)s->tap)[idx * 2 + 1]
                         : ((uint16_t *)s->tap)[idx * 2];
    }
    return 0;
}

static const MemoryRegionOps sl6801_audio_play_ops = {
    .read = NULL,
    .write = sl6801_audio_play_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static const MemoryRegionOps sl6801_audio_cap_ops = {
    .read = sl6801_audio_cap_read,
    .write = NULL,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* Host timer: drain out_ring to AUD_write                            */
/* ------------------------------------------------------------------ */

static void sl6801_audio_out_timer(void *opaque)
{
    Sl6801AudioState *s = opaque;
    uint32_t avail, chunk;
    int64_t now;

    if (!s->voice || !s->rate) {
        goto rearm;
    }
    if (s->out_head >= s->out_tail) {
        avail = s->out_head - s->out_tail;
    } else {
        avail = sizeof(s->out_ring) - s->out_tail + s->out_head;
    }
    while (avail) {
        size_t wrote;

        chunk = MIN(avail, (uint32_t)(s->rate / 100 * 4)); /* 10 ms */
        if (!chunk) {
            break;
        }
        wrote = AUD_write(s->voice, s->out_ring + s->out_tail, chunk);
        if (!wrote) {
            break; /* host is full: keep the data for the next tick */
        }
        s->out_tail = (s->out_tail + wrote) % sizeof(s->out_ring);
        avail -= wrote;
    }
rearm:
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    timer_mod(s->out_timer, now + NANOSECONDS_PER_SECOND / 100);
}

/* ------------------------------------------------------------------ */
/* Generic DMA 0x40001000                                             */
/* ------------------------------------------------------------------ */

/*
 * Channel layout (observed on the LCD channel at +0x40):
 *   +0x00 control (start bit 30/31; audio stream uses +0x20 too)
 *   +0x04 source address
 *   +0x08 destination address
 *   +0x0C length
 *
 * The exact audio descriptor fields are not yet proven (see docs/audio.md
 * §6).  This model logs src/dst/len and completes immediately, which is
 * enough for the firmware's stream callbacks to run.  If a channel's
 * destination falls into 0x40033000, the copied bytes are also fed to
 * the PCM sink.
 */
static void sl6801_dma_run_channel(Sl6801AudioState *s, unsigned ch)
{
    uint32_t base = ch * SL6801_DMA_CH_STRIDE;
    uint32_t ctrl = s->dma_reg[(base + 0x00) / 4];
    uint32_t src  = s->dma_reg[(base + 0x04) / 4];
    uint32_t dst  = s->dma_reg[(base + 0x08) / 4];
    uint32_t len  = s->dma_reg[(base + 0x0C) / 4];

    if (!(ctrl & 0xC0000000u) || !len) {
        return;
    }
    if (ch == 1) {
        /* Channel 1 is the existing LCD panel DMA; keep its model. */
        return;
    }
    if (src && dst && len <= 0x100000) {
        uint8_t *tmp = g_malloc(len);

        address_space_read(&address_space_memory, src,
                           MEMTXATTRS_UNSPECIFIED, tmp, len);
        address_space_write(&address_space_memory, dst,
                            MEMTXATTRS_UNSPECIFIED, tmp, len);
        if (dst >= SL6801_AUDIO_PLAY_BASE &&
            dst < SL6801_AUDIO_PLAY_BASE + SL6801_AUDIO_PLAY_SIZE &&
            (len & 3) == 0) {
            for (uint32_t i = 0; i < len; i += 4) {
                sl6801_audio_put_frame(s, tmp + i);
            }
        }
        g_free(tmp);
    }
    s->dma_done[ch] = true;
    s->dma_reg[(base + 0x00) / 4] = ctrl & ~0xC0000000u;
    /* TODO: raise the real NVIC IRQ here; number is still unknown. */
}

static uint64_t sl6801_dma01000_read(void *opaque, hwaddr off, unsigned size)
{
    Sl6801AudioState *s = opaque;
    unsigned ch = off / SL6801_DMA_CH_STRIDE;

    if (ch < SL6801_DMA_CHANS && (off % SL6801_DMA_CH_STRIDE) == 0x10) {
        return s->dma_done[ch] ? 1 : 0;
    }
    return 0;
}

static void sl6801_dma01000_write(void *opaque, hwaddr off,
                                  uint64_t value, unsigned size)
{
    Sl6801AudioState *s = opaque;
    unsigned ch = off / SL6801_DMA_CH_STRIDE;
    unsigned reg = (off % SL6801_DMA_CH_STRIDE) / 4;

    if (off + size > SL6801_DMA_SIZE) {
        return;
    }
    s->dma_reg[off / 4] = (uint32_t)value;
    if (ch < SL6801_DMA_CHANS && reg == 0 && (value & 0xC0000000u)) {
        sl6801_dma_run_channel(s, ch);
    }
}

static const MemoryRegionOps sl6801_dma01000_ops = {
    .read = sl6801_dma01000_read,
    .write = sl6801_dma01000_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* Low-level audio DMA 0x40092000                                     */
/* ------------------------------------------------------------------ */

/* FUN_00d7fddc writes +0x10 |= 0xB0 and +0x14 |= 3.  FUN_00d7fdb4
 * polls bit31 after starting.  Return 0 for bit31 so the poll exits. */
static uint64_t sl6801_audio_dma_read(void *opaque, hwaddr off,
                                      unsigned size)
{
    Sl6801AudioState *s = opaque;

    if (off + size > SL6801_AUDIO_DMA_SIZE) {
        return 0;
    }
    if (off == 0x10 || off == 0x14) {
        return s->dma2_reg[off / 4] & ~0x80000000u;
    }
    return s->dma2_reg[off / 4];
}

static void sl6801_audio_dma_write(void *opaque, hwaddr off,
                                   uint64_t value, unsigned size)
{
    Sl6801AudioState *s = opaque;

    if (off + size > SL6801_AUDIO_DMA_SIZE) {
        return;
    }
    s->dma2_reg[off / 4] = (uint32_t)value;
    if (off == 0x14 && (value & 3)) {
        /* Complete immediately; the descriptor at 0x81E140 is filled by
         * FUN_00d7fddc.  A real model would use desc[0x90]/[0x94]/[0x8C]. */
        s->dma2_reg[0x14 / 4] &= ~3u;
    }
}

static const MemoryRegionOps sl6801_audio_dma_ops = {
    .read = sl6801_audio_dma_read,
    .write = sl6801_audio_dma_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* Aux ADC 0x40099000                                                 */
/* ------------------------------------------------------------------ */

static uint64_t sl6801_aux_adc_read(void *opaque, hwaddr off, unsigned size)
{
    Sl6801AudioState *s = opaque;

    if (off == 0x28 || off == 0x2C) {
        return 0; /* codec id / status; boot does not branch on it */
    }
    if (off + size <= SL6801_AUX_ADC_SIZE) {
        return s->aux_reg[off / 4];
    }
    return 0;
}

static void sl6801_aux_adc_write(void *opaque, hwaddr off,
                                 uint64_t value, unsigned size)
{
    Sl6801AudioState *s = opaque;

    if (off + size <= SL6801_AUX_ADC_SIZE) {
        s->aux_reg[off / 4] = (uint32_t)value;
    }
}

static const MemoryRegionOps sl6801_aux_adc_ops = {
    .read = sl6801_aux_adc_read,
    .write = sl6801_aux_adc_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ------------------------------------------------------------------ */
/* Volume: guest RAM at *(0x81CB5C)+0x7AB0, 0..100                     */
/* ------------------------------------------------------------------ */

#define SL6801_AUDIO_PATH_PTR   0x0081CB5C
#define SL6801_AUDIO_VOL_OFF    0x7AB0
#define SL6801_VOL_MANAGER      0x0081BBA8
#define SL6801_VOL_MAIN_OFF     0x2C
#define SL6801_VOL_BT_OFF       0x30
#define SL6801_VOL_FM_OFF       0x38

static uint32_t sl6801_audio_get_guest_volume(Sl6801AudioState *s)
{
    uint32_t base = 0, vol = 0;

    address_space_read(&address_space_memory, SL6801_AUDIO_PATH_PTR,
                       MEMTXATTRS_UNSPECIFIED, &base, 4);
    if (base) {
        address_space_read(&address_space_memory,
                           base + SL6801_AUDIO_VOL_OFF,
                           MEMTXATTRS_UNSPECIFIED, &vol, 1);
        return MIN(vol, 100u);
    }
    address_space_read(&address_space_memory,
                       SL6801_VOL_MANAGER + SL6801_VOL_MAIN_OFF,
                       MEMTXATTRS_UNSPECIFIED, &vol, 4);
    return MIN(vol, 100);
}

/*
 * QOM getter/setter (add to sl6801_machine_class_init):
 *
 *   object_class_property_add(oc, "audio-volume", "uint32",
 *                             get_audio_volume, set_audio_volume, ...);
 *
 * Setter writes the byte at audio_path+0x7AB0 and the main context at
 * 0x81BBA8+0x2C, rounded to 5.  It does not touch any codec register:
 * the stock volume is software gain.
 */
static void sl6801_audio_set_volume(Sl6801AudioState *s, uint32_t vol)
{
    uint32_t base = 0;

    vol = MIN(vol, 100u);
    vol = (vol / 5) * 5;
    address_space_read(&address_space_memory, SL6801_AUDIO_PATH_PTR,
                       MEMTXATTRS_UNSPECIFIED, &base, 4);
    if (base) {
        uint8_t b = vol;
        address_space_write(&address_space_memory,
                            base + SL6801_AUDIO_VOL_OFF,
                            MEMTXATTRS_UNSPECIFIED, &b, 1);
    }
    address_space_write(&address_space_memory,
                        SL6801_VOL_MANAGER + SL6801_VOL_MAIN_OFF,
                        MEMTXATTRS_UNSPECIFIED, &vol, 4);

    /* host-side scaling is optional; the guest DSP already scaled PCM */
    s->host_volume = (vol * 255) / 100;
    if (s->voice) {
        AUD_set_volume_out(s->voice, s->host_mute, s->host_volume,
                           s->host_volume);
    }
}

/* ------------------------------------------------------------------ */
/* Realize / insertion points                                         */
/* ------------------------------------------------------------------ */

/*
 * Call from sl6801_init(), after the machine has a MachineState and
 * after system_memory exists:
 *
 *   static void sl6801_audio_realize(SL6801MachineState *s)
 *
 * The function below is generic; in the real file, replace the
 * "SL6801MachineState *s" parameter with the real machine state and
 * place the regions into the existing s-> fields.
 */
static void sl6801_audio_realize(void *opaque, MachineState *machine)
{
    Sl6801AudioState *s = opaque;
    Error *err = NULL;

    memset(s, 0, sizeof(*s));
    s->rate = 48000;
    s->running = false;
    s->host_volume = 255;

    /* 0x40009000 */
    memory_region_init_io(&s->iomem, NULL, &sl6801_audio_ops, s,
                          "sl6801.audio", SL6801_AUDIO_SIZE);
    memory_region_add_subregion_overlap(system_memory,
                                        SL6801_AUDIO_BASE, &s->iomem, 2);

    /* 0x40030000 capture */
    memory_region_init_io(&s->cap, NULL, &sl6801_audio_cap_ops, s,
                          "sl6801.audio.cap", SL6801_AUDIO_CAP_SIZE);
    memory_region_add_subregion_overlap(system_memory,
                                        SL6801_AUDIO_CAP_BASE, &s->cap, 2);

    /* 0x40033000 playback */
    memory_region_init_io(&s->play, NULL, &sl6801_audio_play_ops, s,
                          "sl6801.audio.play", SL6801_AUDIO_PLAY_SIZE);
    memory_region_add_subregion_overlap(system_memory,
                                        SL6801_AUDIO_PLAY_BASE, &s->play, 2);

    /* 0x40001000: replace/extend sl6801_lcddma_ops with the generic
     * 8-channel model.  Keep channel 1 for the LCD panel. */
    memory_region_init_io(&s->dma01000, NULL, &sl6801_dma01000_ops, s,
                          "sl6801.dma8", SL6801_DMA_SIZE);
    memory_region_add_subregion_overlap(system_memory,
                                        SL6801_DMA_BASE, &s->dma01000, 2);

    /* 0x40092000: replace the all-ones stub. */
    memory_region_init_io(&s->dma92000, NULL, &sl6801_audio_dma_ops, s,
                          "sl6801.audio.dma92000",
                          SL6801_AUDIO_DMA_SIZE);
    memory_region_add_subregion_overlap(system_memory,
                                        SL6801_AUDIO_DMA_BASE,
                                        &s->dma92000, 2);

    /* 0x40099000: aux ADC */
    memory_region_init_io(&s->aux_adc, NULL, &sl6801_aux_adc_ops, s,
                          "sl6801.aux_adc", SL6801_AUX_ADC_SIZE);
    memory_region_add_subregion_overlap(system_memory,
                                        SL6801_AUX_ADC_BASE,
                                        &s->aux_adc, 2);

    /* Analyzer tap: RAM region readable from QMP pmemsave. */
    memory_region_init_ram(&s->tap_mr, NULL, "sl6801.audio.tap",
                           SL6801_TAP_BYTES, &error_fatal);
    s->tap = memory_region_get_ram_ptr(&s->tap_mr);
    memory_region_add_subregion_overlap(system_memory, 0x50010000,
                                        &s->tap_mr, 2);

    /* Host audio: pick the -audiodev selected by the machine property. */
    if (machine->audiodev) {
        s->card.state = audio_state_by_name(machine->audiodev, &err);
        if (!s->card.state) {
            warn_report("sl6801-audio: audiodev '%s' not found: %s",
                        machine->audiodev, error_get_pretty(err));
            error_free(err);
            err = NULL;
        }
    }
    if (!AUD_register_card("sl6801-audio", &s->card, &err)) {
        error_report("sl6801-audio: AUD_register_card: %s",
                     error_get_pretty(err));
        error_free(err);
    } else {
        sl6801_audio_reopen(s);
    }

    s->out_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                sl6801_audio_out_timer, s);
    timer_mod(s->out_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              NANOSECONDS_PER_SECOND / 100);
}

/*
 * Machine class:
 *
 *   machine_add_audiodev_property(mc);
 *   object_class_property_add(oc, "audio-volume", "uint32",
 *                             sl6801_get_audio_volume,
 *                             sl6801_set_audio_volume, NULL, NULL);
 *   object_class_property_add(oc, "audio-tap-head", "uint32",
 *                             sl6801_get_audio_tap_head, NULL, NULL, NULL);
 *
 * HA note: for the GUI spectrum analyzer, map the tap region at
 * 0x50010000 and read SL6801_TAP_BYTES with QMP pmemsave.  The fmt is
 * S16_LE, 2ch, interleaved; the rate is the QOM property
 * "audio-rate" (default 48000).
 */

/*
 * Known TODOs / next traces:
 *
 * 1. 0x40001000 channel descriptor: confirm src/dst/len field offsets
 *    and the NVIC IRQ number.  Current model copies +0x04/+0x08/+0x0C
 *    when ctrl bit31/30 is set and completes immediately.
 * 2. 0x40009000 codec FIFO: confirm whether the DMA destination is
 *    0x40009400, 0x40033000, or another register.  Current model only
 *    sinks 0x40033000.
 * 3. 0x40092000 descriptor at 0x81E140: read desc[0x90]/[0x94]/[0x8C]
 *    on 0x40092014 start and use them instead of completing blindly.
 * 4. PA: add a `pa-enabled` property updated by the ROM/pinmux HLE;
 *    mute the host voice when the jack is present (speaker PA off).
 */
