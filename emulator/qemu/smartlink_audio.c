/*
 * SL6801 audio: music/voice codec registers, playback wave RAM and a
 * host PCM tap.
 *
 * Reverse-engineering: docs/audio.md.  Two windows are modelled here:
 *
 *   0x40009000 .. 0x400095FF  codec registers (control, clocks, 9-bit
 *                              volumes, 512-byte internal table)
 *   0x40033000 .. 0x40033FFF  playback wave RAM, 4 KiB = 1024 stereo
 *                              frames (16-bit L/R, little endian)
 *
 * The stock firmware fills the wave RAM with a test sine during boot and
 * later streams music through the generic DMA controller (0x40001000),
 * which is not modelled yet.  Any completed 4 KiB wave buffer is played
 * out over the chardev at 48 kHz so the GUI can visualise and record it.
 *
 * The chardev receives raw S16LE stereo preceded by
 *   SL6801-AUDIO 1 48000 2 16\n
 * See emulator/docs/audio-output.md.
 */

#include "qemu/osdep.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/sysbus.h"
#include "exec/memory.h"
#include "exec/memattrs.h"
#include "exec/address-spaces.h"

#define TYPE_SL6801_AUDIO "sl6801-audio"
OBJECT_DECLARE_SIMPLE_TYPE(SL6801AudioState, SL6801_AUDIO)

#define AUDIO_REGS_BASE   0x40009000u
#define AUDIO_REGS_SIZE   0x600u
#define AUDIO_WAVE_BASE   0x40033000u
#define AUDIO_WAVE_SIZE   0x1000u

#define AUDIO_REG_GLOBAL     0x000u
#define AUDIO_REG_DMA_ROUTE  0x008u
#define AUDIO_REG_PA_POWER   0x020u
#define AUDIO_REG_CAP_RATE   0x100u
#define AUDIO_REG_CAP_MODE   0x108u
#define AUDIO_REG_STATUS     0x114u
#define AUDIO_REG_CH0_EN     0x130u
#define AUDIO_REG_CH1_EN     0x150u
#define AUDIO_REG_CH2_EN     0x170u
#define AUDIO_REG_DAC_RATE   0x200u
#define AUDIO_REG_DAC_MODE   0x208u
#define AUDIO_REG_DAC_READY  0x214u
#define AUDIO_REG_DSP_CFG0   0x40Cu

#define AUDIO_DSP_RUN        (1u << 31)
#define AUDIO_PA_CH0_MASK    0x0000000Du
#define AUDIO_PA_CH1_MASK    0x00000D00u
#define AUDIO_PA_CH2_MASK    0x00D0000u

/* Implemented in smartlink_sl6801.c: codec clock gate 0x25 + clock id 0x13. */
bool sl6801_audio_clock_enabled(void);
bool sl6801_audio_dma_channel_routed(unsigned ch);

#define AUDIO_RATE        48000
#define AUDIO_CHANNELS    2
#define AUDIO_FRAME_BYTES (AUDIO_CHANNELS * 2)
#define AUDIO_BLOCK_MS    8
#define AUDIO_BLOCK_BYTES (AUDIO_RATE * AUDIO_BLOCK_MS / 1000 * AUDIO_FRAME_BYTES)

/* The codec runs at 48 kHz stereo S16 (the stock firmware resamples every
 * source to it), so 192000 bytes pass through the DMA per second.  The
 * earlier 176500 figure (44.1 kHz) made every 4 KiB block underrun by ~8 %
 * and inserted a silence gap at each block boundary. */
#define AUDIO_DMA_BYTES_PER_SEC 192000u


struct SL6801AudioState {
    DeviceState parent_obj;

    MemoryRegion regs;
    MemoryRegion wave;

    CharBackend chr;
    bool chr_open;

    uint32_t reg[AUDIO_REGS_SIZE / 4];
    uint8_t wave_data[AUDIO_WAVE_SIZE];

    QEMUTimer *timer;
    uint32_t play_pos;
    uint32_t play_left;

    bool header_sent;
    bool dsp_started;
    uint32_t fallback_volume;
};

static SL6801AudioState *s_audio_instance;

/* ------------------------------------------------------------------ */
/* Volume: firmware software gain in guest RAM                         */
/* ------------------------------------------------------------------ */

/*
 * The player does not use a codec volume register: FUN_00d17054 reads the
 * byte at *(0x0081CB5C) + 0x7AB0 before writing each PCM chunk.  The QOM
 * property therefore reads/writes that guest byte, which makes the GUI
 * slider follow the player and lets a GUI change take effect immediately.
 */
#define AUDIO_PATH_PTR    0x0081CB5Cu
#define AUDIO_VOL_OFFSET  0x7AB0u

static bool audio_guest_path(SL6801AudioState *s, uint32_t *path)
{
    uint8_t raw[4];

    if (address_space_read(&address_space_memory, AUDIO_PATH_PTR,
                           MEMTXATTRS_UNSPECIFIED, raw, sizeof(raw)) != MEMTX_OK) {
        return false;
    }
    *path = ldl_le_p(raw);
    return *path != 0;
}

static bool audio_read_guest_volume(SL6801AudioState *s, uint8_t *value)
{
    uint32_t path;

    if (!audio_guest_path(s, &path)) {
        return false;
    }
    return address_space_read(&address_space_memory,
                              (hwaddr)path + AUDIO_VOL_OFFSET,
                              MEMTXATTRS_UNSPECIFIED, value, 1) == MEMTX_OK;
}

static void audio_write_guest_volume(SL6801AudioState *s, uint8_t value)
{
    uint32_t path;

    if (!audio_guest_path(s, &path)) {
        return;
    }
    address_space_write(&address_space_memory,
                        (hwaddr)path + AUDIO_VOL_OFFSET,
                        MEMTXATTRS_UNSPECIFIED, &value, 1);
}

static void sl6801_audio_get_volume(Object *obj, Visitor *v,
                                    const char *name, void *opaque,
                                    Error **errp)
{
    SL6801AudioState *s = SL6801_AUDIO(obj);
    uint8_t guest;
    uint32_t value;

    if (audio_read_guest_volume(s, &guest)) {
        value = MIN((uint32_t)guest, 100u);
        s->fallback_volume = value;
    } else {
        value = s->fallback_volume;
    }
    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_audio_set_volume(Object *obj, Visitor *v,
                                    const char *name, void *opaque,
                                    Error **errp)
{
    SL6801AudioState *s = SL6801_AUDIO(obj);
    uint32_t value;

    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    value = MIN(value, 100u);
    s->fallback_volume = value;
    audio_write_guest_volume(s, (uint8_t)value);
}

/* ------------------------------------------------------------------ */
/* Host PCM tap                                                        */
/* ------------------------------------------------------------------ */

static void audio_send_header(SL6801AudioState *s)
{
    static const char header[] = "SL6801-AUDIO 1 48000 2 16\n";

    if (!s->chr_open || s->header_sent) {
        return;
    }
    qemu_chr_fe_write_all(&s->chr, (const uint8_t *)header,
                          sizeof(header) - 1);
    s->header_sent = true;
}

static void audio_chr_event(void *opaque, QEMUChrEvent event)
{
    SL6801AudioState *s = opaque;

    switch (event) {
    case CHR_EVENT_OPENED:
        s->chr_open = true;
        audio_send_header(s);
        break;
    case CHR_EVENT_CLOSED:
        s->chr_open = false;
        s->header_sent = false;
        break;
    default:
        break;
    }
}

static bool audio_output_active(SL6801AudioState *s)
{
    if (!sl6801_audio_clock_enabled()) {
        return false;
    }
    /* Before DSP run has ever been set, preserve the legacy boot-tone path. */
    return !s->dsp_started ||
           (s->reg[AUDIO_REG_DSP_CFG0 / 4] & AUDIO_DSP_RUN) != 0;
}

static void audio_tick(void *opaque)
{
    SL6801AudioState *s = opaque;
    uint8_t block[AUDIO_BLOCK_BYTES];
    uint32_t chunk = MIN(s->play_left, (uint32_t)sizeof(block));
    bool active = audio_output_active(s);

    memset(block, 0, sizeof(block));
    if (chunk) {
        /*
         * Hardware only sends audible PCM while the codec DSP/run bit
         * (0x4000940C bit31) is set and its clock gate/clock are enabled.
         */
        if (active) {
            memcpy(block, s->wave_data + s->play_pos, chunk);
        }
        s->play_pos += chunk;
        s->play_left -= chunk;
    }
    /* Send exactly the available bytes: padding the last chunk of a 4 KiB
     * block with zeros added 12 % silence and a phase jump per block. */
    if (s->chr_open && chunk) {
        qemu_chr_fe_write_all(&s->chr, block, chunk);
    }
    if (s->play_left) {
        /* Pace by the bytes just sent: a fixed 8 ms tick cannot represent a
         * 4 KiB block (21.3 ms at 192000 B/s), so the next block used to
         * arrive while the old one was still playing and the tail was
         * dropped - audible as clicks and a pitch shift. */
        uint64_t ns = (uint64_t)chunk * 1000000000ULL / AUDIO_DMA_BYTES_PER_SEC;
        if (ns < 100000ULL) {
            ns = 100000ULL;
        }
        timer_mod(s->timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + (int64_t)ns);
    }
}

static void audio_queue_wave(SL6801AudioState *s)
{
    s->play_pos = 0;
    s->play_left = AUDIO_WAVE_SIZE;
    /* Start on the next tick instead of waiting a whole 8 ms block. */
    timer_mod(s->timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000ULL);
}

/* ------------------------------------------------------------------ */
/* Codec registers                                                     */
/* ------------------------------------------------------------------ */

static uint32_t audio_reg_word(SL6801AudioState *s, unsigned idx)
{
    uint32_t value = s->reg[idx];

    /*
     * STATUS (+0x114) and DAC_READY (+0x214) have a busy bit that the
     * firmware sets and then polls until it clears.  Never report busy.
     */
    switch (idx * 4u) {
    case AUDIO_REG_STATUS:
    case AUDIO_REG_DAC_READY:
        value &= ~2u;
        break;
    default:
        break;
    }
    return value;
}

static uint64_t audio_regs_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801AudioState *s = opaque;
    uint64_t value = 0;

    if (!sl6801_audio_clock_enabled()) {
        return 0;
    }
    for (unsigned i = 0; i < size; i++) {
        hwaddr off = offset + i;
        uint32_t word;
        uint8_t byte;

        if (off >= AUDIO_REGS_SIZE) {
            break;
        }
        word = audio_reg_word(s, (unsigned)(off >> 2));
        byte = (uint8_t)(word >> ((off & 3u) * 8u));
        value |= (uint64_t)byte << (8u * i);
    }
    return value;
}

static void audio_regs_write(void *opaque, hwaddr offset,
                             uint64_t value, unsigned size)
{
    SL6801AudioState *s = opaque;
    hwaddr first;
    hwaddr last;

    if (!sl6801_audio_clock_enabled() || offset >= AUDIO_REGS_SIZE) {
        return;
    }
    first = offset;
    last = offset + size - 1;
    if (last >= AUDIO_REGS_SIZE) {
        last = AUDIO_REGS_SIZE - 1;
    }

    for (unsigned i = 0; i < size; i++) {
        hwaddr off = offset + i;
        uint32_t idx;
        unsigned shift;
        uint32_t mask;
        uint32_t byte;

        if (off >= AUDIO_REGS_SIZE) {
            break;
        }
        idx = (uint32_t)(off >> 2);
        shift = (unsigned)(off & 3u) * 8u;
        mask = 0xFFu << shift;
        byte = (uint32_t)((value >> (8u * i)) & 0xFFu);
        s->reg[idx] = (s->reg[idx] & ~mask) | (byte << shift);
    }

    if (first < 4) {
        /* Codec block enable: keep the PCM header alive for a chardev
         * opened after boot. */
        if (s->reg[AUDIO_REG_GLOBAL / 4] & 0x80000000u) {
            audio_send_header(s);
        }
    }
    if (first <= AUDIO_REG_DSP_CFG0 && last >= AUDIO_REG_DSP_CFG0) {
        if (s->reg[AUDIO_REG_DSP_CFG0 / 4] & AUDIO_DSP_RUN) {
            s->dsp_started = true;
        }
    }
}

static const MemoryRegionOps audio_regs_ops = {
    .read = audio_regs_read,
    .write = audio_regs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ------------------------------------------------------------------ */
/* Playback wave RAM                                                   */
/* ------------------------------------------------------------------ */

static uint64_t audio_wave_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801AudioState *s = opaque;
    uint64_t value = 0;

    if (!sl6801_audio_clock_enabled() || offset >= AUDIO_WAVE_SIZE) {
        return 0;
    }
    switch (size) {
    case 4:
        if (offset + 4 <= AUDIO_WAVE_SIZE) {
            value = ldl_le_p(s->wave_data + offset);
        }
        break;
    case 2:
        if (offset + 2 <= AUDIO_WAVE_SIZE) {
            value = lduw_le_p(s->wave_data + offset);
        }
        break;
    default:
        value = s->wave_data[offset];
        break;
    }
    return value;
}

static void audio_wave_write(void *opaque, hwaddr offset,
                             uint64_t value, unsigned size)
{
    SL6801AudioState *s = opaque;

    if (!sl6801_audio_clock_enabled() || offset >= AUDIO_WAVE_SIZE) {
        return;
    }
    switch (size) {
    case 4:
        if (offset + 4 <= AUDIO_WAVE_SIZE) {
            stl_le_p(s->wave_data + offset, value);
        }
        break;
    case 2:
        if (offset + 2 <= AUDIO_WAVE_SIZE) {
            stw_le_p(s->wave_data + offset, value);
        }
        break;
    default:
        s->wave_data[offset] = value;
        break;
    }

    /*
     * The boot self-test fills the whole 4 KiB buffer (four times).  A
     * completed buffer is the only playback source we can prove today.
     */
    if (offset + size >= AUDIO_WAVE_SIZE) {
        audio_queue_wave(s);
    }
}

static const MemoryRegionOps audio_wave_ops = {
    .read = audio_wave_read,
    .write = audio_wave_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ------------------------------------------------------------------ */
/* QOM                                                                 */
/* ------------------------------------------------------------------ */

bool sl6801_audio_dma_channel_routed(unsigned ch)
{
    SL6801AudioState *s = s_audio_instance;

    if (!s) {
        return true;
    }
    if (!sl6801_audio_clock_enabled()) {
        return false;
    }
    uint32_t route = s->reg[AUDIO_REG_DMA_ROUTE / 4];
    return ((route >> 24) & 0x1Fu) == (ch & 0x1Fu);
}

static bool audio_pa_enabled(SL6801AudioState *s)
{
    uint32_t pa = s->reg[AUDIO_REG_PA_POWER / 4];
    return (pa & (AUDIO_PA_CH0_MASK | AUDIO_PA_CH1_MASK |
                  AUDIO_PA_CH2_MASK)) != 0;
}

static bool sl6801_audio_get_clocked(Object *obj, Error **errp)
{
    return sl6801_audio_clock_enabled();
}

static bool sl6801_audio_get_dsp_run(Object *obj, Error **errp)
{
    SL6801AudioState *s = SL6801_AUDIO(obj);

    return (s->reg[AUDIO_REG_DSP_CFG0 / 4] & AUDIO_DSP_RUN) != 0;
}

static bool sl6801_audio_get_pa_enabled(Object *obj, Error **errp)
{
    return audio_pa_enabled(SL6801_AUDIO(obj));
}

static bool sl6801_audio_get_audio_active(Object *obj, Error **errp)
{
    return audio_output_active(SL6801_AUDIO(obj));
}

static void sl6801_audio_get_u32_prop(Object *obj, Visitor *v,
                                      const char *name, void *opaque,
                                      Error **errp)
{
    SL6801AudioState *s = SL6801_AUDIO(obj);
    uint32_t value;

    if (!strcmp(name, "dsp-cfg0")) {
        value = s->reg[AUDIO_REG_DSP_CFG0 / 4];
    } else if (!strcmp(name, "pa-power")) {
        value = s->reg[AUDIO_REG_PA_POWER / 4];
    } else if (!strcmp(name, "dma-route")) {
        value = s->reg[AUDIO_REG_DMA_ROUTE / 4];
    } else if (!strcmp(name, "dma-channel")) {
        value = (s->reg[AUDIO_REG_DMA_ROUTE / 4] >> 24) & 0x1Fu;
    } else if (!strcmp(name, "rate-code")) {
        value = (s->reg[AUDIO_REG_DAC_RATE / 4] >> 8) & 0xFu;
    } else {
        value = 0;
    }
    visit_type_uint32(v, name, &value, errp);
}

static void sl6801_audio_reset(DeviceState *dev)
{
    SL6801AudioState *s = SL6801_AUDIO(dev);

    memset(s->reg, 0, sizeof(s->reg));
    memset(s->wave_data, 0, sizeof(s->wave_data));
    s->dsp_started = false;
    s->play_pos = 0;
    s->play_left = 0;
    if (s->timer) {
        timer_del(s->timer);
    }
}

static void sl6801_audio_realize(DeviceState *dev, Error **errp)
{
    SL6801AudioState *s = SL6801_AUDIO(dev);

    if (qemu_chr_fe_backend_connected(&s->chr)) {
        qemu_chr_fe_set_handlers(&s->chr, NULL, NULL, audio_chr_event, NULL, s,
                                 NULL, true);
    }

    memory_region_init_io(&s->regs, OBJECT(dev), &audio_regs_ops, s,
                          "sl6801.audio_regs", AUDIO_REGS_SIZE);
    memory_region_init_io(&s->wave, OBJECT(dev), &audio_wave_ops, s,
                          "sl6801.audio_wave", AUDIO_WAVE_SIZE);

    /*
     * The generic peripheral space is covered by create_unimplemented_device;
     * priority 4 makes the real windows win.  This is a board-specific
     * device, so it maps itself instead of relying on sysbus wiring.
     */
    memory_region_add_subregion_overlap(get_system_memory(), AUDIO_REGS_BASE,
                                        &s->regs, 4);
    memory_region_add_subregion_overlap(get_system_memory(), AUDIO_WAVE_BASE,
                                        &s->wave, 4);

    s->fallback_volume = 70;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, audio_tick, s);
    s_audio_instance = s;
}

static void sl6801_audio_unrealize(DeviceState *dev)
{
    SL6801AudioState *s = SL6801_AUDIO(dev);

    if (s_audio_instance == s) {
        s_audio_instance = NULL;
    }
    if (s->timer) {
        timer_del(s->timer);
        timer_free(s->timer);
        s->timer = NULL;
    }
    qemu_chr_fe_deinit(&s->chr, false);
}

static Property sl6801_audio_properties[] = {
    DEFINE_PROP_CHR("chardev", SL6801AudioState, chr),
    DEFINE_PROP_END_OF_LIST(),
};

static void sl6801_audio_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = sl6801_audio_realize;
    dc->unrealize = sl6801_audio_unrealize;
    dc->reset = sl6801_audio_reset;
    device_class_set_props(dc, sl6801_audio_properties);
    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);

    object_class_property_add(klass, "audio-volume", "uint32",
                              sl6801_audio_get_volume,
                              sl6801_audio_set_volume, NULL, NULL);
    object_class_property_add_bool(klass, "clocked",
                                   sl6801_audio_get_clocked, NULL);
    object_class_property_add_bool(klass, "dsp-run",
                                   sl6801_audio_get_dsp_run, NULL);
    object_class_property_add_bool(klass, "pa-enabled",
                                   sl6801_audio_get_pa_enabled, NULL);
    object_class_property_add_bool(klass, "audio-active",
                                   sl6801_audio_get_audio_active, NULL);
    object_class_property_add(klass, "dsp-cfg0", "uint32",
                              sl6801_audio_get_u32_prop, NULL, NULL, NULL);
    object_class_property_add(klass, "pa-power", "uint32",
                              sl6801_audio_get_u32_prop, NULL, NULL, NULL);
    object_class_property_add(klass, "dma-route", "uint32",
                              sl6801_audio_get_u32_prop, NULL, NULL, NULL);
    object_class_property_add(klass, "dma-channel", "uint32",
                              sl6801_audio_get_u32_prop, NULL, NULL, NULL);
    object_class_property_add(klass, "rate-code", "uint32",
                              sl6801_audio_get_u32_prop, NULL, NULL, NULL);
}

static const TypeInfo sl6801_audio_info = {
    .name = TYPE_SL6801_AUDIO,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(SL6801AudioState),
    .class_init = sl6801_audio_class_init,
};

static void sl6801_audio_register_types(void)
{
    type_register_static(&sl6801_audio_info);
}

type_init(sl6801_audio_register_types);
