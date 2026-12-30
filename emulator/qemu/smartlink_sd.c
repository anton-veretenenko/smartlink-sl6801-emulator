/*
 * SL6801 SD/MMC host controller + virtual SD card.
 *
 * Recovered from the mask ROM and a live boot-decision=6 trace; see
 * docs/sdio.md.  The guest polls RINTSTS bit 2 (command done) after every
 * command, so commands must always complete or the bootloader spins.
 *
 * Register window: 0x40003000 (0x1000).  Both PIO (FIFO at +0x200) and
 * the DesignWare IDMAC (4-word descriptor at DBADDR) are modelled.
 * The bootloader uses PIO for identification/SCR and IDMAC for bulk
 * 4 KiB reads; the FIRM uses the same IDMAC path for files.
 *
 * The backing image is a raw block device (128 MiB FAT32 by default);
 * writes are flushed after every block so the GUI backend sees them.
 */

#include "qemu/osdep.h"
#include <stdarg.h>
#include "hw/sysbus.h"
#include "hw/qdev-properties.h"
#include "hw/irq.h"
#include "qapi/error.h"
#include "qapi/qmp/qdict.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "sysemu/block-backend.h"
#include "sysemu/dma.h"
#include "exec/memory.h"
#include "exec/address-spaces.h"

#define TYPE_SL6801_SDIO "sl6801-sdio"
OBJECT_DECLARE_SIMPLE_TYPE(SL6801SDIOState, SL6801_SDIO)

/* Register offsets (proven by ROM + trace). */
enum {
    SDIO_CTRL      = 0x000,
    SDIO_CMD       = 0x004,
    SDIO_ARG       = 0x008,
    SDIO_BLKSIZ    = 0x00c,
    SDIO_BYTCNT    = 0x010,
    SDIO_TMOUT     = 0x014,
    SDIO_CTYPE     = 0x018,
    SDIO_XFERCTRL  = 0x02c,
    SDIO_RINTSTS   = 0x034,
    SDIO_RESP0     = 0x038,
    SDIO_RESP1     = 0x03c,
    SDIO_RESP2     = 0x040,
    SDIO_RESP3     = 0x044,
    SDIO_STATUS    = 0x048,
    SDIO_FIFOTH    = 0x04c,
    SDIO_CDETECT   = 0x050,
    SDIO_DEBNCE    = 0x064,
    SDIO_BMOD      = 0x080,
    SDIO_PLDMND    = 0x084,
    SDIO_DBADDR    = 0x088,
    SDIO_IDSTS     = 0x08c,
    SDIO_IDINTEN   = 0x090,
    SDIO_DSCADDR   = 0x094,
    SDIO_BUFADDR   = 0x098,
    SDIO_VENDOR    = 0x100,
    SDIO_FIFO      = 0x200,
};

/* RINTSTS bits. */
#define RINT_CD     (1u << 2)   /* command done */
#define RINT_DTO    (1u << 3)   /* data transfer over */
#define RINT_ACD    (1u << 14)  /* auto command / write completion */
#define RINT_TXDR   (1u << 4)   /* TX data ready */
#define RINT_RXDR   (1u << 5)   /* RX data ready */
#define RINT_RCRC   (1u << 6)
#define RINT_DCRC   (1u << 7)
#define RINT_RTO    (1u << 8)
#define RINT_DRTO   (1u << 9)
#define RINT_ERRS   0x0000ffc0u

/* RINTSTS bits that drive the interrupt line.
 *
 * Command Done (bit 2) is polled by the ROM command path (it spins on
 * 0x40003034), and the FIRM IRQ handler deliberately leaves bit 2 set
 * while clearing the rest (mask 0x7fffdffb).  Treating CD as an IRQ
 * source causes an interrupt storm: handler -> CD still set -> handler.
 * Data/error events are raised only once the IDMAC is armed (BMOD.DE and
 * IDINTEN), which is when the FIRM handler is installed; during HAL init
 * the driver polls and the IRQ object is still NULL.
 */
#define RINT_IRQ_MASK (~0x7u)

/* SDIO_CMD bit 21 (DWC msdh UPD_CLK): update clock registers only.  It has
 * the start bit set but must NOT be decoded as card command 0 (GO_IDLE),
 * which would deselect the card and drop it out of TRAN during the stock
 * T90026 playback / directory scan. */
#define SDIO_CMD_UPD_CLK (1u << 21)

/* STATUS bits (proven by ROM 0x4602/0x4610: bit2 = FIFO empty, bit3 = FIFO full). */
#define STAT_FIFO_RX_EMPTY (1u << 2)
#define STAT_FIFO_TX_FULL  (1u << 3)

/* R1 card status bits. */
#define R1_READY        (1u << 8)
#define R1_APP_CMD      (1u << 5)
#define R1_ILLEGAL_CMD  (1u << 22)
#define R1_STATE(s)     ((uint32_t)(s) << 9)

enum {
    CARD_IDLE = 0,
    CARD_READY = 1,
    CARD_IDENT = 2,
    CARD_STBY = 3,
    CARD_TRAN = 4,
    CARD_DATA = 5,
    CARD_PRG = 7,
};

enum {
    XFER_NONE = 0,
    XFER_READ = 1,
    XFER_WRITE = 2,
};

#define SD_BLOCK_SIZE 512
#define SD_IMAGE_LIMIT (128ull * 1024 * 1024)

struct SL6801SDIOState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;

    BlockBackend *blk;
    char *sd_image;
    uint32_t card_type;         /* 0 = SDSC, 1 = SDHC */
    bool read_only;

    uint32_t ctrl;
    uint32_t cmd;
    uint32_t arg;
    uint32_t blksiz;
    uint32_t bytcnt;
    uint32_t timeout;
    uint32_t ctype;
    uint32_t xferctrl;
    uint32_t rintsts;
    uint32_t resp[4];
    uint32_t resp_index;
    uint32_t fifoth;
    uint32_t debnce;
    uint32_t bmod;
    uint32_t pldmnd;
    uint32_t dbaddr;
    uint32_t idsts;
    uint32_t idinten;
    uint32_t dscaddr;
    uint32_t bufaddr;
    uint32_t vendor;

    /* Card state. */
    bool card_present;
    bool app_cmd;
    bool selected;
    uint32_t rca;
    uint32_t ocr;
    uint32_t state;
    uint32_t cid[4];
    uint32_t csd[4];
    uint8_t  scr[8];

    /* Current data transfer. */
    int      xfer_dir;
    bool     data_active;
    bool     multi_block;
    uint32_t block_size;
    uint32_t block_addr;        /* current block number */
    uint32_t data_left;         /* bytes left in the current transfer */
    uint64_t image_sectors;

    uint8_t  block_buf[SD_BLOCK_SIZE];
    uint32_t block_fill;

    uint8_t  fifo[SD_BLOCK_SIZE];
    uint32_t fifo_len;
    uint32_t fifo_pos;

    uint32_t erase_start;
    uint32_t erase_end;
    uint32_t ready_at_ms;
    uint32_t write_busy_until_ms;
};

static uint32_t sd_init_delay_ms(void)
{
    static int delay = -1;

    if (delay < 0) {
        const char *v = getenv("SL6801_SD_INIT_MS");
        delay = v ? atoi(v) : 0;
    }
    return (uint32_t)delay;
}

static FILE *sd_trace_fp(void)
{
    static bool init;
    static FILE *fp;

    if (!init) {
        const char *path = getenv("SL6801_SD_TRACE_FILE");
        init = true;
        if (path && *path) {
            fp = fopen(path, "w");
        }
    }
    return fp;
}

static bool sd_trace_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0) {
        enabled = getenv("SL6801_SD_TRACE") != NULL ||
                  getenv("SL6801_SD_TRACE_FILE") != NULL;
    }
    return enabled;
}

static void sd_trace(const char *fmt, ...)
{
    va_list ap;
    va_list ap_file;
    FILE *fp = sd_trace_fp();

    va_start(ap, fmt);
    va_copy(ap_file, ap);
    vfprintf(stderr, fmt, ap);
    if (fp) {
        vfprintf(fp, fmt, ap_file);
        fflush(fp);
    }
    va_end(ap_file);
    va_end(ap);
}

static bool sd_trace_data_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0) {
        enabled = getenv("SL6801_SD_TRACE_DATA") != NULL;
    }
    return enabled;
}

static void sd_trace_block(const char *op, uint32_t block,
                           const uint8_t *buf)
{
    if (!sd_trace_enabled()) {
        return;
    }
    if (sd_trace_data_enabled()) {
        char hex[SD_BLOCK_SIZE * 2 + 1];
        for (unsigned i = 0; i < SD_BLOCK_SIZE; i++) {
            snprintf(hex + i * 2, 3, "%02x", buf[i]);
        }
        sd_trace("sd-data: %s blk=%u len=%u data=%s\n",
                 op, block, SD_BLOCK_SIZE, hex);
    } else {
        sd_trace("sd-data: %s blk=%u len=%u head=%02x%02x%02x%02x%02x%02x%02x%02x\n",
                 op, block, SD_BLOCK_SIZE, buf[0], buf[1], buf[2], buf[3],
                 buf[4], buf[5], buf[6], buf[7]);
    }
}

static bool sd_clock_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0) {
        enabled = getenv("SL6801_SD_CLOCK_OFF") == NULL;
    }
    return enabled;
}

static uint32_t sd_write_busy_ms(void)
{
    static int ms = -1;

    if (ms < 0) {
        const char *v = getenv("SL6801_SD_WRITE_BUSY_MS");
        ms = v ? atoi(v) : 5;
    }
    return (uint32_t)ms;
}

static bool sd_card_busy(const SL6801SDIOState *s)
{
    return s->write_busy_until_ms &&
           qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) < s->write_busy_until_ms;
}

static void sd_mark_write_busy(SL6801SDIOState *s)
{
    uint32_t ms = sd_write_busy_ms();
    s->write_busy_until_ms = ms ?
        qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + ms : 0;
}

static void sd_update_irq(SL6801SDIOState *s)
{
    /*
     * The bootloader brings the controller up with polling only and
     * registers its IRQ object only at the very end of HAL_sd_disk_init.
     * A data-ready event during init therefore lands in an IRQ handler
     * with a NULL controller pointer.  Hardware does not deliver those
     * events because the data interrupt is not armed yet: the reset
     * interrupt mask is 0 and only the IDMAC completion path uses IRQ 44
     * (BMOD/IDINTEN are programmed together with the descriptors).
     */
    bool idmac_armed = (s->bmod & 0x80u) && (s->idinten & 0x3u);
    qemu_set_irq(s->irq,
                 s->idsts != 0 ||
                 (idmac_armed && (s->rintsts & RINT_IRQ_MASK) != 0));
}


/* ------------------------------------------------------------------ */
/* Bit/CRC helpers                                                     */
/* ------------------------------------------------------------------ */

static void sd_set_bits(uint8_t *buf, int hi, int len, uint32_t value)
{
    /*
     * Set a field in a 128-bit big-endian response: bit 127 is the MSB of
     * byte 0, bit 0 is the LSB of byte 15.  ``hi`` is the MSB position of
     * the field (e.g. 127 for CSD_STRUCTURE).
     */
    int i;

    for (i = 0; i < len; i++) {
        int bit = hi - i;
        int byte = 15 - (bit / 8);
        int off = bit % 8;
        if (value & (1u << (len - 1 - i))) {
            buf[byte] |= (1u << off);
        } else {
            buf[byte] &= ~(1u << off);
        }
    }
}

static uint8_t sd_crc7(const uint8_t *data, int len)
{
    uint8_t crc = 0;
    int i, j;

    for (i = 0; i < len; i++) {
        crc ^= data[i];
        for (j = 0; j < 8; j++) {
            if (crc & 0x80) {
                crc = (uint8_t)((crc << 1) ^ 0x09);
            } else {
                crc = (uint8_t)(crc << 1);
            }
        }
    }
    return crc & 0x7f;
}

/* Convert a 16-byte big-endian CID/CSD into RESP0..RESP3. */
static void sd_response128(uint32_t resp[4], const uint8_t b[16])
{
    resp[0] = ((uint32_t)b[12] << 24) | ((uint32_t)b[13] << 16) |
              ((uint32_t)b[14] << 8)  |  (uint32_t)b[15];
    resp[1] = ((uint32_t)b[8]  << 24) | ((uint32_t)b[9]  << 16) |
              ((uint32_t)b[10] << 8)  |  (uint32_t)b[11];
    resp[2] = ((uint32_t)b[4]  << 24) | ((uint32_t)b[5]  << 16) |
              ((uint32_t)b[6]  << 8)  |  (uint32_t)b[7];
    resp[3] = ((uint32_t)b[0]  << 24) | ((uint32_t)b[1]  << 16) |
              ((uint32_t)b[2]  << 8)  |  (uint32_t)b[3];
}

static void sd_build_cid(uint32_t out[4])
{
    uint8_t b[16];

    memset(b, 0, sizeof(b));
    b[0] = 0x03;                    /* manufacturer: SanDisk-ish */
    b[1] = 'S';
    b[2] = 'D';
    memcpy(&b[3], "SL680", 5);      /* product name, 5 ASCII bytes */
    b[8] = 0x10;                    /* revision 1.0 */
    b[9] = 0x12;
    b[10] = 0x34;
    b[11] = 0x56;
    b[12] = 0x78;                   /* serial */
    b[13] = (uint8_t)((2026 - 2000) << 4 | 11);  /* year/month */
    b[14] = 0x01;
    b[15] = (uint8_t)((sd_crc7(b, 15) << 1) | 1);
    sd_response128(out, b);
}

static void sd_build_csd(uint32_t out[4], uint64_t blocks)
{
    uint8_t b[16];
    uint32_t c_size;

    /*
     * SDHC / CSD v2.0: capacity = (C_SIZE + 1) * 512 KiB.
     * 128 MiB -> 256 * 512 KiB -> C_SIZE = 255.
     */
    c_size = (uint32_t)((blocks * SD_BLOCK_SIZE / (512 * 1024)) - 1);

    memset(b, 0, sizeof(b));
    sd_set_bits(b, 127, 2, 1);          /* CSD_STRUCTURE = 1 (v2.0) */
    sd_set_bits(b, 125, 4, 0);          /* SPEC_VERS */
    sd_set_bits(b, 119, 8, 0x0e);       /* TAAC */
    sd_set_bits(b, 111, 8, 0x00);       /* NSAC */
    sd_set_bits(b, 103, 8, 0x32);       /* TRAN_SPEED (25 MHz) */
    sd_set_bits(b, 95,  12, 0x5b5);     /* CCC */
    sd_set_bits(b, 83,  4, 9);          /* READ_BL_LEN = 512 */
    sd_set_bits(b, 79,  1, 0);          /* READ_BL_PARTIAL */
    sd_set_bits(b, 78,  1, 0);          /* WRITE_BLK_MISALIGN */
    sd_set_bits(b, 77,  1, 0);          /* READ_BLK_MISALIGN */
    sd_set_bits(b, 76,  1, 0);          /* DSR_IMP */
    sd_set_bits(b, 69,  22, c_size);    /* C_SIZE */
    sd_set_bits(b, 46,  1, 1);          /* ERASE_BLK_EN */
    sd_set_bits(b, 45,  7, 0x7f);       /* SECTOR_SIZE */
    sd_set_bits(b, 38,  7, 0);
    sd_set_bits(b, 31,  1, 0);          /* WP_GRP_ENABLE */
    sd_set_bits(b, 28,  3, 2);          /* R2W_FACTOR = 4x */
    sd_set_bits(b, 25,  4, 9);          /* WRITE_BL_LEN = 512 */
    sd_set_bits(b, 21,  1, 0);          /* WRITE_BL_PARTIAL */
    sd_set_bits(b, 15,  1, 0);          /* FILE_FORMAT_GRP */
    sd_set_bits(b, 14,  1, 0);          /* COPY */
    sd_set_bits(b, 13,  1, 0);          /* PERM_WRITE_PROTECT */
    sd_set_bits(b, 12,  1, 0);          /* TMP_WRITE_PROTECT */
    sd_set_bits(b, 11,  2, 0);          /* FILE_FORMAT */
    sd_set_bits(b, 7,   7, sd_crc7(b, 15));
    sd_set_bits(b, 0,   1, 1);          /* always 1 */
    sd_response128(out, b);
}

/* ------------------------------------------------------------------ */
/* Image I/O                                                           */
/* ------------------------------------------------------------------ */

static bool sd_read_block(SL6801SDIOState *s, uint32_t block, uint8_t *buf)
{
    int64_t offset = (int64_t)block * SD_BLOCK_SIZE;

    memset(buf, 0, SD_BLOCK_SIZE);
    if (!s->blk || offset + SD_BLOCK_SIZE > (int64_t)s->image_sectors * SD_BLOCK_SIZE) {
        return false;
    }
    if (blk_pread(s->blk, offset, SD_BLOCK_SIZE, buf, 0) < 0) {
        return false;
    }
    sd_trace_block("R", block, buf);
    return true;
}

static void sd_write_block(SL6801SDIOState *s, uint32_t block, const uint8_t *buf)
{
    int64_t offset = (int64_t)block * SD_BLOCK_SIZE;

    if (!s->blk || s->read_only) {
        return;
    }
    if (offset + SD_BLOCK_SIZE > (int64_t)s->image_sectors * SD_BLOCK_SIZE) {
        return;
    }
    if (blk_pwrite(s->blk, offset, SD_BLOCK_SIZE, buf, BDRV_REQ_FUA) < 0) {
        qemu_log_mask(LOG_GUEST_ERROR, "sl6801-sdio: write failed at block %u\n",
                      block);
        return;
    }
    blk_flush(s->blk);          /* GUI must see the change immediately */
    sd_trace_block("W", block, buf);
}

/* ------------------------------------------------------------------ */
/* Card protocol                                                       */
/* ------------------------------------------------------------------ */

static uint32_t sd_block_number(SL6801SDIOState *s, uint32_t arg)
{
    /* SDHC uses block addresses, SDSC uses byte addresses. */
    return s->card_type == 1 ? arg : (arg >> 9);
}

static uint32_t sd_r1_status(SL6801SDIOState *s)
{
    uint32_t st;

    if (sd_card_busy(s)) {
        /* Card is still programming the just-written block: no
         * READY_FOR_DATA, state Programming (7). */
        st = R1_STATE(CARD_PRG);
    } else {
        st = R1_READY | R1_STATE(s->state);
    }

    if (s->app_cmd) {
        st |= R1_APP_CMD;
    }
    return st;
}

static void sd_complete_cmd(SL6801SDIOState *s, uint32_t cmd)
{
    s->resp_index = cmd & 0x3f;
    s->rintsts |= RINT_CD;
}

/* ------------------------------------------------------------------ */
/* IDMAC                                                               */
/* ------------------------------------------------------------------ */

/*
 * The FIRM (and the bootloader's bulk path) use the DesignWare IDMAC:
 * BMOD.DE=1, IDINTEN=3, DBADDR points at a 4-word descriptor
 *   des0: status/control (software seeds 0x10)
 *   des1: buffer byte count
 *   des2: buffer address
 *   des3: next descriptor (self for a one-shot transfer)
 * and BYTCNT holds the total transfer size (e.g. 0x1000 = 8 blocks).
 * We complete the transfer synchronously when the command is issued,
 * fill des0 with the RX/TX completion bits, and raise IDSTS.  The guest
 * then sees its normal interrupt/poll path (RI for read, TI for write).
 */
#define SD_IDMAC_EN       (1u << 7)
#define SD_IDSTS_TI       (1u << 0)
#define SD_IDSTS_RI       (1u << 1)
#define SD_IDSTS_NIS      (1u << 8)

static uint32_t sd_idmac_rd32(SL6801SDIOState *s, uint32_t addr)
{
    uint8_t b[4];

    (void)s;
    if (dma_memory_read(&address_space_memory, addr, b, sizeof(b),
                        MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        return 0;
    }
    return ldl_le_p(b);
}

static void sd_idmac_wr32(SL6801SDIOState *s, uint32_t addr, uint32_t value)
{
    uint8_t b[4];

    (void)s;
    stl_le_p(b, value);
    dma_memory_write(&address_space_memory, addr, b, sizeof(b),
                     MEMTXATTRS_UNSPECIFIED);
}

static bool sd_idmac_transfer(SL6801SDIOState *s, bool is_write)
{
    uint32_t remaining, desc, block;
    uint8_t buf[SD_BLOCK_SIZE];
    int guard = 0;

    if (!(s->bmod & SD_IDMAC_EN) || s->dbaddr == 0) {
        return false;
    }

    remaining = s->bytcnt ? s->bytcnt : SD_BLOCK_SIZE;
    desc = s->dbaddr;
    block = s->block_addr;

    if (sd_trace_enabled()) {
        sd_trace("sd-trace: idmac %s bytcnt=%u desc=0x%x block=%u\n",
                 is_write ? "write" : "read", remaining, desc, block);
    }

    while (remaining && guard++ < 1024) {
        uint32_t des0, des1, des2, des3, len, done;

        des0 = sd_idmac_rd32(s, desc + 0);
        des1 = sd_idmac_rd32(s, desc + 4);
        des2 = sd_idmac_rd32(s, desc + 8);
        des3 = sd_idmac_rd32(s, desc + 12);
        if (sd_trace_enabled()) {
            sd_trace("sd-trace: idmac desc=0x%x des0=0x%08x des1=%u "
                     "des2=0x%08x des3=0x%08x\n",
                     desc, des0, des1, des2, des3);
        }

        len = des1 ? des1 : remaining;
        if (len > remaining) {
            len = remaining;
        }
        if (len == 0) {
            break;
        }

        for (done = 0; done < len; ) {
            uint32_t n = MIN((uint32_t)SD_BLOCK_SIZE, len - done);

            if (is_write) {
                if (dma_memory_read(&address_space_memory,
                                    (hwaddr)(uint64_t)des2 + done,
                                    buf, n, MEMTXATTRS_UNSPECIFIED)
                    != MEMTX_OK) {
                    goto out;
                }
                if (n < SD_BLOCK_SIZE) {
                    memset(buf + n, 0xff, SD_BLOCK_SIZE - n);
                }
                sd_write_block(s, block, buf);
            } else {
                if (!sd_read_block(s, block, buf)) {
                    s->rintsts |= RINT_DRTO;
                    goto out;
                }
                dma_memory_write(&address_space_memory,
                                 (hwaddr)(uint64_t)des2 + done,
                                 buf, n, MEMTXATTRS_UNSPECIFIED);
            }
            done += n;
            block++;
        }
        remaining -= done;

        /* RX: FS|LS|IC, TX: the same "buffer complete" shape. */
        des0 = (des0 & 0x10u) | 0x0eu;
        sd_idmac_wr32(s, desc + 0, des0);

        if (!remaining || des3 == desc || des3 == 0) {
            break;
        }
        desc = des3;
    }

out:
    s->block_addr = block;
    s->idsts |= (is_write ? SD_IDSTS_TI : SD_IDSTS_RI) | SD_IDSTS_NIS;
    s->xfer_dir = XFER_NONE;
    s->data_active = false;
    s->multi_block = false;
    s->data_left = 0;
    s->rintsts |= RINT_DTO;
    if (is_write) {
        /* SD spec: after data + CRC status the card may hold DAT0 busy
         * while programming; there is no mandatory "auto command done"
         * interrupt for a single-block CMD24.  Model the busy window so
         * CMD13 reports PRG/READY=0 until it expires.  Keep ACD as an
         * optional vendor completion latch for the stock FIRM, but
         * firmware must not require it (TEST 281 polls CMD13 instead). */
        s->rintsts |= RINT_ACD;
        sd_mark_write_busy(s);
    }
    s->state = CARD_TRAN;
    sd_update_irq(s);
    return true;
}

static void sd_start_read(SL6801SDIOState *s, uint32_t cmd, uint32_t arg)
{
    s->xfer_dir = XFER_READ;
    s->data_active = true;
    s->multi_block = (cmd == 18);
    s->block_size = s->blksiz ? s->blksiz : SD_BLOCK_SIZE;
    s->block_addr = sd_block_number(s, arg);
    s->data_left = s->bytcnt ? s->bytcnt : s->block_size;
    s->fifo_len = 0;
    s->fifo_pos = 0;

    if (sd_idmac_transfer(s, false)) {
        return;
    }

    if (!sd_read_block(s, s->block_addr, s->fifo)) {
        s->rintsts |= RINT_DRTO;
        s->data_active = false;
        return;
    }
    s->fifo_len = SD_BLOCK_SIZE;
    s->fifo_pos = 0;
    s->rintsts |= RINT_RXDR;
}

static void sd_start_write(SL6801SDIOState *s, uint32_t cmd, uint32_t arg)
{
    s->xfer_dir = XFER_WRITE;
    s->data_active = true;
    s->multi_block = (cmd == 25);
    s->block_size = s->blksiz ? s->blksiz : SD_BLOCK_SIZE;
    s->block_addr = sd_block_number(s, arg);
    s->data_left = s->bytcnt ? s->bytcnt : s->block_size;
    s->block_fill = 0;

    if (sd_idmac_transfer(s, true)) {
        return;
    }

    s->rintsts |= RINT_TXDR;
}

static void sd_finish_xfer(SL6801SDIOState *s)
{
    if (sd_trace_enabled()) {
        sd_trace("sd-trace: finish dir=%d blk=%u multi=%d\n",
                 s->xfer_dir, s->block_addr, s->multi_block);
    }
    if (s->xfer_dir == XFER_WRITE) {
        s->rintsts |= RINT_ACD;
        sd_mark_write_busy(s);
    }
    s->data_active = false;
    s->xfer_dir = XFER_NONE;
    s->data_left = 0;
    s->rintsts |= RINT_DTO;
    s->state = CARD_TRAN;
}

static void sd_handle_cmd(SL6801SDIOState *s, uint32_t cmd, uint32_t arg)
{
    bool was_app = s->app_cmd;

    if (!sd_clock_enabled()) {
        sd_trace("sd-proto: CMD%u arg=0x%08x ignored: card clock off\n",
                 cmd, arg);
        return;
    }
    if (sd_trace_enabled()) {
        sd_trace("sd-trace: CMD%u word=0x%08x arg=0x%08x app=%d state=%u sel=%d rintsts=0x%08x idsts=0x%08x\n",
                 cmd, s->cmd, arg, was_app, s->state, s->selected,
                 s->rintsts, s->idsts);
    }
    s->app_cmd = false;
    s->resp[0] = s->resp[1] = s->resp[2] = s->resp[3] = 0;

    /* While the card is busy programming, only CMD13 (SEND_STATUS) and
     * CMD12 (STOP_TRANSMISSION) are accepted; other commands time out. */
    if (sd_card_busy(s) && cmd != 13 && cmd != 12 && cmd != 0) {
        if (cmd == 24 || cmd == 25) {
            s->rintsts |= RINT_TXDR;
        }
        s->rintsts |= RINT_RTO;
        sd_complete_cmd(s, cmd);
        return;
    }

    switch (cmd) {
    case 0:                         /* GO_IDLE_STATE, R0 */
        s->state = CARD_IDLE;
        s->selected = false;
        s->data_active = false;
        s->xfer_dir = XFER_NONE;
        break;

    case 8:                         /* SEND_IF_COND, R7 */
        s->resp[0] = 0x000001aa;
        break;

    case 55:                        /* APP_CMD, R1 */
        s->app_cmd = true;
        s->resp[0] = sd_r1_status(s);
        break;

    case 41:                        /* ACMD41, R3 */
        if (!was_app) {
            sd_trace("sd-proto: ACMD41 without preceding CMD55 (continuing)\n");
        }
        if (qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) < s->ready_at_ms) {
            s->resp[0] = 0x00FF8000u;   /* busy: card still powering up */
            s->state = CARD_IDLE;
            break;
        }
        s->resp[0] = s->ocr;        /* bit31=1 ready (firmware quirk), bit30=1 SDHC */
        s->state = CARD_READY;
        break;

    case 2:                         /* ALL_SEND_CID, R2 */
        memcpy(s->resp, s->cid, sizeof(s->resp));
        s->state = CARD_IDENT;
        break;

    case 3:                         /* SEND_RELATIVE_ADDR, R6 */
        s->rca = 1;
        s->resp[0] = (s->rca << 16) | sd_r1_status(s);
        s->state = CARD_STBY;
        break;

    case 9:                         /* SEND_CSD, R2 */
        memcpy(s->resp, s->csd, sizeof(s->resp));
        break;

    case 7:                         /* SELECT_CARD, R1b */
        if ((arg >> 16) == s->rca) {
            s->selected = true;
            s->state = CARD_TRAN;
        } else {
            sd_trace("sd-proto: CMD7 wrong RCA 0x%04x (card 0x%04x)\n",
                     arg >> 16, s->rca);
            s->selected = false;
            s->state = CARD_STBY;
        }
        s->resp[0] = sd_r1_status(s);
        break;

    case 16:                        /* SET_BLOCKLEN, R1 */
        if (s->state != CARD_TRAN) {
            sd_trace("sd-proto: CMD16 in state %u (need TRAN, continuing)\n",
                     s->state);
        }
        s->blksiz = arg;
        s->resp[0] = sd_r1_status(s);
        break;

    case 13:                        /* SEND_STATUS, R1 */
        s->resp[0] = sd_r1_status(s);
        break;

    case 12:                        /* STOP_TRANSMISSION, R1b */
        s->resp[0] = sd_r1_status(s);
        if (s->data_active) {
            sd_finish_xfer(s);
        }
        break;

    case 17:                        /* READ_SINGLE_BLOCK, R1 */
    case 18:                        /* READ_MULTIPLE_BLOCK, R1 */
        if (!s->selected || s->state != CARD_TRAN) {
            sd_trace("sd-proto: CMD%u state %u sel=%d (need TRAN, continuing)\n",
                     cmd, s->state, s->selected);
        }
        s->resp[0] = sd_r1_status(s);
        s->state = CARD_DATA;
        sd_start_read(s, cmd, arg);
        break;

    case 24:                        /* WRITE_SINGLE_BLOCK, R1 */
    case 25:                        /* WRITE_MULTIPLE_BLOCK, R1 */
        if (!s->selected || s->state != CARD_TRAN) {
            fprintf(stderr, "sd-proto: CMD%u state %u sel=%d (need TRAN, continuing)\n",
                    cmd, s->state, s->selected);
        }
        s->resp[0] = sd_r1_status(s);
        s->state = CARD_DATA;
        sd_start_write(s, cmd, arg);
        break;

    case 32:                        /* ERASE_WR_BLK_START, R1 */
        s->erase_start = sd_block_number(s, arg);
        s->resp[0] = sd_r1_status(s);
        break;

    case 33:                        /* ERASE_WR_BLK_END, R1 */
        s->erase_end = sd_block_number(s, arg);
        s->resp[0] = sd_r1_status(s);
        break;

    case 38: {                      /* ERASE, R1 */
        uint32_t b;
        s->resp[0] = sd_r1_status(s);
        if (s->blk && !s->read_only) {
            uint8_t ff[SD_BLOCK_SIZE];
            memset(ff, 0xff, sizeof(ff));
            for (b = s->erase_start; b <= s->erase_end; b++) {
                sd_write_block(s, b, ff);
            }
        }
        break;
    }

    case 6:                         /* SWITCH / ACMD6 */
        if (was_app) {
            s->resp[0] = sd_r1_status(s);       /* ACMD6: set bus width */
            if (arg & 2) {
                s->ctype |= 1;                  /* 4-bit */
            } else {
                s->ctype &= ~1u;
            }
        } else {
            /*
             * CMD6 switch function.  The observed ROM command word has no
             * data bit, but a real card returns 64 bytes.  Keep it simple:
             * R1 only; extend with a data phase if a trace shows it.
             */
            s->resp[0] = sd_r1_status(s);
        }
        break;

    case 51:                        /* ACMD51 SEND_SCR, R1 + data */
        if (was_app) {
            s->resp[0] = sd_r1_status(s);
            s->xfer_dir = XFER_READ;
            s->data_active = true;
            s->multi_block = false;
            s->block_size = SD_BLOCK_SIZE;
            s->block_addr = 0;
            memset(s->fifo, 0, sizeof(s->fifo));
            memcpy(s->fifo, s->scr, sizeof(s->scr));
            /* The ROM block reader always consumes 512 bytes. */
            s->fifo_len = SD_BLOCK_SIZE;
            s->fifo_pos = 0;
            s->rintsts |= RINT_RXDR;
        } else {
            s->resp[0] = sd_r1_status(s) | R1_ILLEGAL_CMD;
        }
        break;

    default:
        s->resp[0] = sd_r1_status(s) | R1_ILLEGAL_CMD;
        break;
    }

    sd_complete_cmd(s, cmd);
    if (sd_trace_enabled()) {
        sd_trace("sd-resp: CMD%u idx=%u resp=[0x%08x 0x%08x 0x%08x 0x%08x] "
                 "rintsts=0x%08x state=%u sel=%d\n",
                 cmd, s->resp_index, s->resp[0], s->resp[1], s->resp[2],
                 s->resp[3], s->rintsts, s->state, s->selected);
    }
}

/* ------------------------------------------------------------------ */
/* Data engine                                                         */
/* ------------------------------------------------------------------ */

static void sd_data_kick(SL6801SDIOState *s)
{
    if (!s->data_active) {
        return;
    }

    if (s->xfer_dir == XFER_READ) {
        if (s->fifo_pos < s->fifo_len) {
            s->rintsts |= RINT_RXDR;
        } else if (s->multi_block && s->data_left > s->block_size) {
            s->data_left -= s->block_size;
            s->block_addr++;
            if (sd_read_block(s, s->block_addr, s->fifo)) {
                s->fifo_len = SD_BLOCK_SIZE;
                s->fifo_pos = 0;
                s->rintsts |= RINT_RXDR;
            } else {
                sd_finish_xfer(s);
            }
        } else {
            sd_finish_xfer(s);
        }
    } else if (s->xfer_dir == XFER_WRITE) {
        if (s->block_fill < SD_BLOCK_SIZE) {
            s->rintsts |= RINT_TXDR;
        } else {
            sd_write_block(s, s->block_addr, s->block_buf);
            if (s->multi_block && s->data_left > s->block_size) {
                s->data_left -= s->block_size;
                s->block_addr++;
                s->block_fill = 0;
                s->rintsts |= RINT_TXDR;
            } else {
                sd_finish_xfer(s);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* MMIO                                                                */
/* ------------------------------------------------------------------ */

static uint64_t sl6801_sdio_read(void *opaque, hwaddr offset, unsigned size)
{
    SL6801SDIOState *s = opaque;
    uint32_t value = 0;

    switch (offset) {
    case SDIO_CTRL:      value = s->ctrl; break;
    case SDIO_CMD:       value = s->cmd & ~0x80000000u; break;
    case SDIO_ARG:       value = s->arg; break;
    case SDIO_BLKSIZ:    value = s->blksiz; break;
    case SDIO_BYTCNT:    value = s->bytcnt; break;
    case SDIO_TMOUT:     value = s->timeout; break;
    case SDIO_CTYPE:     value = s->ctype; break;
    case SDIO_XFERCTRL:  value = s->xferctrl; break;
    case SDIO_RINTSTS:   value = s->rintsts; break;
    case SDIO_RESP0:     value = s->resp[0]; break;
    case SDIO_RESP1:     value = s->resp[1]; break;
    case SDIO_RESP2:     value = s->resp[2]; break;
    case SDIO_RESP3:     value = s->resp[3]; break;
    case SDIO_STATUS:
        value = (s->resp_index & 0x3f) << 11;
        /*
         * ROM 0x4602 spins while STATUS bit2 is set before reading the
         * FIFO, i.e. bit2 is FIFO empty.  Keep it clear while a read
         * block is available, set when there is nothing to read.
         */
        if (!(s->xfer_dir == XFER_READ && s->data_active &&
              s->fifo_pos < s->fifo_len)) {
            value |= STAT_FIFO_RX_EMPTY;
        }
        /* never report TX FIFO full: keep the guest moving */
        break;
    case SDIO_FIFOTH:    value = s->fifoth; break;
    case SDIO_CDETECT:   value = s->card_present ? 0 : 1; break;
    case SDIO_DEBNCE:    value = s->debnce; break;
    case SDIO_BMOD:      value = s->bmod; break;
    case SDIO_PLDMND:    value = s->pldmnd; break;
    case SDIO_DBADDR:    value = s->dbaddr; break;
    case SDIO_IDSTS:     value = s->idsts; break;
    case SDIO_IDINTEN:   value = s->idinten; break;
    case SDIO_DSCADDR:   value = s->dscaddr; break;
    case SDIO_BUFADDR:   value = s->bufaddr; break;
    case SDIO_VENDOR:    value = s->vendor; break;
    case SDIO_FIFO:
        if (s->fifo_pos + 4 <= s->fifo_len) {
            value = ldl_le_p(s->fifo + s->fifo_pos);
            s->fifo_pos += 4;
        }
        if (s->fifo_pos >= s->fifo_len) {
            sd_data_kick(s);
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "sl6801-sdio: read offset 0x%" HWADDR_PRIx "\n",
                      offset);
        break;
    }
    if (sd_trace_enabled() && offset != SDIO_FIFO) {
        sd_trace("sd-trace: rd 0x%" HWADDR_PRIx " = 0x%08x size %u\n",
                 offset, value, size);
    }
    sd_update_irq(s);
    return value;
}

static void sl6801_sdio_write(void *opaque, hwaddr offset,
                              uint64_t value64, unsigned size)
{
    SL6801SDIOState *s = opaque;
    uint32_t value = (uint32_t)value64;

    if (sd_trace_enabled() && offset != SDIO_FIFO) {
        sd_trace("sd-trace: wr 0x%" HWADDR_PRIx " = 0x%08x size %u\n",
                 offset, value, size);
    }
    switch (offset) {
    case SDIO_CTRL:
        /*
         * CTRL[2:0] are the DesignWare-style reset bits: controller,
         * FIFO and DMA reset.  They are self-clearing in hardware; the
         * ROM helper at 0x3d58 writes 7 and then spins until bit 2 goes
         * back to zero (boot-decision=6 used to hang at 0x3d62 here).
         * Apply the reset side effects and report the bits as cleared.
         */
        if (value & 0x4u) {
            /* DMA/data-path reset: drop any in-flight data phase. */
            s->xfer_dir = XFER_NONE;
            s->data_active = false;
            s->multi_block = false;
            s->fifo_len = 0;
            s->fifo_pos = 0;
            s->block_fill = 0;
            s->idsts = 0;
        }
        if (value & 0x2u) {
            /* FIFO reset */
            s->fifo_len = 0;
            s->fifo_pos = 0;
            s->block_fill = 0;
        }
        if (value & 0x1u) {
            /* Controller reset: also reset the IDMAC engine.  The stock
             * HAL_sd_disk_init re-runs with CTRL |= 7 when switching to
             * 1-bit raw card-reader mode; if BMOD.DE/IDINTEN stay armed
             * the still-installed FIRM IRQ 44 handler consumes RXDR in a
             * loop while the polling init waits for CMD51 data. */
            s->idsts = 0;
            s->idinten = 0;
            s->bmod = 0;
            s->dbaddr = 0;
            s->rintsts = 0;
        }
        s->ctrl = value & ~0x7u;
        break;
    case SDIO_CMD:
        s->cmd = value & ~0x80000000u;
        if (value & 0x80000000u) {
            if (value & SDIO_CMD_UPD_CLK) {
                /* UPD_CLK: only latch the new clock divider/clock state;
                 * do not send a card command (cmd field is 0 here). */
                break;
            }
            /* ARG was written before CMD; start the command. */
            sd_handle_cmd(s, value & 0x3f, s->arg);
        }
        break;
    case SDIO_ARG:
        s->arg = value;
        break;
    case SDIO_BLKSIZ:
        s->blksiz = value;
        break;
    case SDIO_BYTCNT:
        s->bytcnt = value;
        break;
    case SDIO_TMOUT:
        s->timeout = value;
        break;
    case SDIO_CTYPE:
        s->ctype = value;
        break;
    case SDIO_XFERCTRL:
        s->xferctrl = value;
        break;
    case SDIO_RINTSTS:
        /* Write-1-to-clear.  RXDR/TXDR are level-like FIFO indicators:
         * while unread data remains in the FIFO the latch re-asserts, so
         * the PIO init loop can clear and re-read it for every word. */
        s->rintsts &= ~value;
        sd_data_kick(s);
        break;
    case SDIO_FIFOTH:
        s->fifoth = value;
        break;
    case SDIO_DEBNCE:
        s->debnce = value;
        break;
    case SDIO_BMOD:
        s->bmod = value;
        break;
    case SDIO_PLDMND:
        s->pldmnd = value;
        /* IDMAC is a TODO: PIO covers the bootloader. */
        break;
    case SDIO_DBADDR:
        s->dbaddr = value;
        break;
    case SDIO_IDSTS:
        s->idsts &= ~value;
        break;
    case SDIO_IDINTEN:
        s->idinten = value;
        break;
    case SDIO_DSCADDR:
        s->dscaddr = value;
        break;
    case SDIO_BUFADDR:
        s->bufaddr = value;
        break;
    case SDIO_VENDOR:
        s->vendor = value;
        break;
    case SDIO_FIFO:
        if (s->xfer_dir == XFER_WRITE && s->data_active) {
            stl_le_p(s->block_buf + s->block_fill, value);
            s->block_fill += 4;
            if (s->block_fill >= SD_BLOCK_SIZE) {
                sd_data_kick(s);
            }
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "sl6801-sdio: write offset 0x%" HWADDR_PRIx
                      " value 0x%x\n", offset, value);
        break;
    }

    /* Level-triggered IRQ: the FIRM registers NVIC IRQ 44 for data events. */
    sd_update_irq(s);
}

static const MemoryRegionOps sl6801_sdio_ops = {
    .read = sl6801_sdio_read,
    .write = sl6801_sdio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ------------------------------------------------------------------ */
/* QOM                                                                 */
/* ------------------------------------------------------------------ */

static void sl6801_sdio_reset(DeviceState *dev)
{
    SL6801SDIOState *s = SL6801_SDIO(dev);

    s->ctrl = 0;
    s->cmd = 0;
    s->arg = 0;
    s->blksiz = SD_BLOCK_SIZE;
    s->bytcnt = 0;
    s->timeout = 0xffffff40;
    s->ctype = 0;
    s->xferctrl = 0;
    s->rintsts = 0;
    s->resp[0] = s->resp[1] = s->resp[2] = s->resp[3] = 0;
    s->resp_index = 0;
    s->fifoth = 0x1003000c;
    s->debnce = 0;
    s->bmod = 0;
    s->pldmnd = 0;
    s->dbaddr = 0;
    s->idsts = 0;
    s->idinten = 0;
    s->dscaddr = 0;
    s->bufaddr = 0;
    s->vendor = 0;

    s->card_present = s->blk != NULL;
    s->app_cmd = false;
    s->selected = false;
    s->rca = 1;
    /*
     * Firmware quirk (proven by GDB): the stock bootloader and the ROM
     * full-init both treat OCR bit 31 = 1 as "ready" (standard SD cards
     * use bit31 = 1 for busy).  Return 0xC0FF8000: bit31=1 ready,
     * bit30=1 SDHC, 3.2-3.3 V window.  With 0x40FF8000 the bootloader
     * loops CMD55/ACMD41 forever.
     */
    s->ocr = 0xc0ff8000u;
    s->state = CARD_IDLE;
    s->ready_at_ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + sd_init_delay_ms();
    s->write_busy_until_ms = 0;
    sd_build_cid(s->cid);
    sd_build_csd(s->csd, SD_IMAGE_LIMIT / SD_BLOCK_SIZE);
    memset(s->scr, 0, sizeof(s->scr));
    s->scr[0] = 0x02;           /* SCR_STRUCTURE=0, SD_SPEC=2 */
    s->scr[1] = 0x35;           /* security=2, bus widths=5 (1/4-bit) */

    s->xfer_dir = XFER_NONE;
    s->data_active = false;
    s->multi_block = false;
    s->block_size = SD_BLOCK_SIZE;
    s->block_addr = 0;
    s->data_left = 0;
    s->block_fill = 0;
    s->fifo_len = 0;
    s->fifo_pos = 0;
    s->erase_start = 0;
    s->erase_end = 0;
}

static void sl6801_sdio_realize(DeviceState *dev, Error **errp)
{
    SL6801SDIOState *s = SL6801_SDIO(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    Error *local_err = NULL;

    memory_region_init_io(&s->iomem, OBJECT(dev), &sl6801_sdio_ops, s,
                          "sl6801.sdio", 0x1000);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);

    s->image_sectors = 0;
    if (s->sd_image && s->sd_image[0]) {
        int flags = s->read_only ? 0 : BDRV_O_RDWR;
        QDict *opts = qdict_new();

        /*
         * Force the raw format.  Without an explicit driver QEMU probes
         * the image and refuses writes to block 0 for safety, which would
         * break firmware-side FAT formatting.
         */
        qdict_put_str(opts, "driver", "raw");
        s->blk = blk_new_open(s->sd_image, NULL, opts, flags, &local_err);
        if (!s->blk) {
            error_propagate(errp, local_err);
            return;
        }
        s->image_sectors = blk_getlength(s->blk) / SD_BLOCK_SIZE;
        if (s->image_sectors > SD_IMAGE_LIMIT / SD_BLOCK_SIZE) {
            s->image_sectors = SD_IMAGE_LIMIT / SD_BLOCK_SIZE;
        }
    }
}

static void sl6801_sdio_unrealize(DeviceState *dev)
{
    SL6801SDIOState *s = SL6801_SDIO(dev);

    if (s->blk) {
        blk_unref(s->blk);
        s->blk = NULL;
    }
}

static Property sl6801_sdio_properties[] = {
    DEFINE_PROP_STRING("sd-image", SL6801SDIOState, sd_image),
    DEFINE_PROP_UINT32("card-type", SL6801SDIOState, card_type, 1),
    DEFINE_PROP_BOOL("read-only", SL6801SDIOState, read_only, false),
    DEFINE_PROP_END_OF_LIST(),
};

static void sl6801_sdio_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = sl6801_sdio_realize;
    dc->unrealize = sl6801_sdio_unrealize;
    dc->reset = sl6801_sdio_reset;
    device_class_set_props(dc, sl6801_sdio_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo sl6801_sdio_info = {
    .name = TYPE_SL6801_SDIO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SL6801SDIOState),
    .class_init = sl6801_sdio_class_init,
};

static void sl6801_sdio_register_types(void)
{
    type_register_static(&sl6801_sdio_info);
}

type_init(sl6801_sdio_register_types);

/*
 * Notes for the next iteration
 * ----------------------------
 * 1. IDMAC: the ROM sets BMOD=0x83, DBADDR=0x00800800, IDINTEN=3,
 *    PLDMND=1.  The descriptor format is not decoded yet.  PIO is enough
 *    for the bootloader update path (0x4602/0x4610) and for a first
 *    firmware format/read test.
 * 2. If the firmware uses CMD18/CMD25 for real files, sd_data_kick()
 *    already streams blocks until CMD12; add a block-count limit from
 *    BYTCNT if a trace shows one.
 * 3. The image is flushed with BDRV_REQ_FUA + blk_flush() after every
 *    written block so emulator/gui/sdcard.py sees the change on refresh.
 * 4. Keep the 0x40033000 window out until a trace proves it.  The
 *    observed SD host is 0x40003000; 0x40030000 is audio.
 */
