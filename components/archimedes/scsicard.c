/*
 * Acorn's SCSI expansion card (the AKA31, the A540's; the AKA32's and
 * AKA35's ROMs too) in podule slot 0, and the backplane's interrupt
 * registers: the desktop's (ARC_PODULES builds: sdlarc, the host), as the
 * A540 is. From Arculator's aka31.c and d71071l.c and MAME's
 * scsi_acorn.cpp (read, not copied); the WD33C93A and the disc are
 * esp32emu's (wd33c93, scsi).
 *
 * The card: its ROM (the expansion card header, a loader, SCSIFS and the
 * SCSI driver), 64 KB of static RAM the DMA fills, a WD33C93A, a NEC
 * uPD71071 DMA controller between the two, a page register:
 *
 *   IOC space (bytes):  0x0000-0x1FFF  the ROM, 2 KB a page
 *                       0x2000         read: interrupts (0 the card's, 1 the
 *                                      DMA's terminal count, 3 the WD33C93A's;
 *                                      the header's IRQ status pointer, mask
 *                                      0x0B); write: the terminal count's off
 *                       0x3000         write: the page (bits 5-0), interrupts
 *                                      on (6), the WD33C93A's reset held (7)
 *   MEMC space (16 bit): 0x0000-0x1FFF the RAM, 4 KB a page
 *                       0x2000, 0x2004 the WD33C93A (A0: address bit 2)
 *                       0x3000-        the uPD71071 (its register: address
 *                                      bit 9 and bits 4-2)
 *
 * The uPD71071 as far as the card's driver uses it (Arculator's): channel
 * 0 to the WD33C93A, the base and current counts and addresses, the mode
 * (bit 3 memory to the SCSI bus, 4 auto-initialise, 5 counting down), the
 * mask; a count of n moves n + 1 bytes, then the terminal count interrupt
 * and the channel masked.
 *
 * The backplane (0x3360000): read, the slots asking for an interrupt (by
 * its mask); 0x3360004 the mask. Any slot's interrupt is IOC IRQ B 5.
 * Without a card none of this is there (the machines as before).
 */
#include "arc_internal.h"

#ifdef ARC_PODULES

#include <stdio.h>
#include <string.h>
#include "scsi.h"
#include "wd33c93.h"

bool arc_podule_log;                     /* host builds: log the card's accesses */

#define CARD_SLOT       0
#define PLOG(...)       do { if (arc_podule_log) { ARC_LOG(__VA_ARGS__); } } while (0)
#define INT_CARD        0x01
#define INT_TC          0x02
#define INT_SBIC        0x08
#define PAGE_INTS       0x40
#define PAGE_RESET      0x80
#define SBIC_HZ         8000000u    /* the WD33C93A's CLK: the selection timeout counts it */

typedef struct {
    uint16_t count_base, count;     /* the bytes less one */
    uint32_t addr_base, addr;
    uint8_t mode;
    bool done;                      /* the count went past 0 (the next byte's a terminal count's) */
} dma_channel_t;

static struct {
    bool fitted;
    const uint8_t *rom;
    uint32_t rom_mask;
    uint8_t ram[65536];
    uint8_t page, intstat;
    bool sbic_int;
    /* the uPD71071 */
    dma_channel_t ch[4];
    uint8_t sel, base, mask;
    wd33c93_t sbic;
    scsi_target_t disc;
    scsi_target_t cdrom;
    /* the disc's image */
    FILE *f;
    char path[256];
    uint64_t size;
    bool dirty;
    /* the CD-ROM's image */
    FILE *cd_f;
    char cd_path[256];
    uint64_t cd_size;
    uint8_t backplane_mask;
} card;

/* ---- The interrupts ---- */

static void update(void)
{
    card.intstat = (uint8_t)((card.intstat & INT_TC) | (card.sbic_int ? INT_SBIC : 0));
    if (card.intstat) {
        card.intstat |= INT_CARD;
    }
    bool irq = (card.intstat & INT_CARD) && (card.page & PAGE_INTS) && (card.backplane_mask & (1u << CARD_SLOT));
    ioc_irqb(IRQB_PODULE, irq);
}

static void sbic_irq(void *ctx, bool on)
{
    (void)ctx;
    if (!card.fitted) {
        return;
    }
    card.sbic_int = on;
    update();
}

/* ---- The uPD71071's channel 0 and the WD33C93A ---- */

static uint32_t dma(void *ctx, bool to_memory, uint8_t *buf, uint32_t n)
{
    (void)ctx;
    dma_channel_t *c = &card.ch[0];
    bool from_memory = (c->mode & 0x08) != 0;
    if ((card.mask & 1) || from_memory == to_memory) {
        return 0;                   /* not running, or the other way */
    }
    uint32_t i = 0;
    while (i < n) {
        uint16_t a = (uint16_t)c->addr;
        if (to_memory) {
            card.ram[a] = buf[i];
        } else {
            buf[i] = card.ram[a];
        }
        i++;
        c->addr = (c->mode & 0x20) ? c->addr - 1 : c->addr + 1;
        if (c->count-- == 0) {
            if (c->mode & 0x10) {
                c->count = c->count_base;
                c->addr = c->addr_base;
            } else {
                card.mask |= 1;
                card.intstat |= INT_TC;
                update();
                break;
            }
        }
    }
    return i;
}

static int dma_register(uint32_t off)
{
    return (int)(((off >> 9) & 1) | ((off >> 1) & 0x0E));
}

static void dma_write(uint32_t off, uint8_t v)
{
    dma_channel_t *c = &card.ch[card.sel];
    switch (dma_register(off)) {
    case 0x1:                       /* the channel, and the base registers only */
        card.base = v & 4;
        card.sel = v & 3;
        break;
    case 0x2:
        c->count_base = (uint16_t)((c->count_base & 0xFF00) | v);
        if (!card.base) {
            c->count = (uint16_t)((c->count & 0xFF00) | v);
        }
        break;
    case 0x3:
        c->count_base = (uint16_t)((c->count_base & 0x00FF) | v << 8);
        if (!card.base) {
            c->count = (uint16_t)((c->count & 0x00FF) | v << 8);
        }
        break;
    case 0x4: case 0x5: case 0x6: {
        int shift = (dma_register(off) - 4) * 8;
        c->addr_base = (c->addr_base & ~(0xFFu << shift)) | (uint32_t)v << shift;
        if (!card.base) {
            c->addr = (c->addr & ~(0xFFu << shift)) | (uint32_t)v << shift;
        }
        break;
    }
    case 0xA:
        c->mode = v;
        break;
    case 0xF: {
        bool was = card.mask & 1;
        card.mask = v;
        if (was && !(v & 1)) {
            wd33c93_dma_ready(&card.sbic, arc_now());   /* channel 0 running */
        }
        break;
    }
    default:
        break;
    }
}

static uint8_t dma_read(uint32_t off)
{
    dma_channel_t *c = &card.ch[card.sel];
    uint16_t count = card.base ? c->count_base : c->count;
    uint32_t addr = card.base ? c->addr_base : c->addr;
    switch (dma_register(off)) {
    case 0x1: return (uint8_t)(card.base | card.sel);
    case 0x2: return (uint8_t)count;
    case 0x3: return (uint8_t)(count >> 8);
    case 0x4: return (uint8_t)addr;
    case 0x5: return (uint8_t)(addr >> 8);
    case 0x6: return (uint8_t)(addr >> 16);
    case 0xA: return c->mode;
    case 0xF: return card.mask;
    default: return 0;
    }
}

/* ---- The bus ---- */

bool podule_space(void)
{
    return card.fitted;
}

uint32_t podule_ioc_read(uint32_t a)
{
    if (((a >> 14) & 3) != CARD_SLOT || !card.fitted) {
        return 0xFF;                /* an empty slot */
    }
    uint32_t off = a & 0x3FFF;
    switch (off & 0x3000) {
    case 0x0000: case 0x1000:
        return card.rom[(((off & 0x1FFC) >> 2) | (uint32_t)(card.page & 0x3F) << 11) & card.rom_mask];
    case 0x2000:
        return card.intstat;
    default:
        return 0xFF;
    }
}

void podule_ioc_write(uint32_t a, uint8_t v)
{
    if (((a >> 14) & 3) != CARD_SLOT || !card.fitted) {
        return;
    }
    PLOG("card %llu IOC W %04X %02X", (unsigned long long)arc_now(), (unsigned)(a & 0x3FFF), v);
    switch (a & 0x3000) {
    case 0x2000:
        card.intstat &= (uint8_t)~INT_TC;
        update();
        break;
    case 0x3000: {
        bool released = (card.page & PAGE_RESET) && !(v & PAGE_RESET);
        card.page = v;
        if (released) {
            wd33c93_reset(&card.sbic, arc_now());
        }
        update();
        arc_schedule(wd33c93_next_event(&card.sbic));
        break;
    }
    default:
        break;
    }
}

uint32_t podule_memc_read(uint32_t a, bool byte)
{
    if (((a >> 14) & 3) != CARD_SLOT || !card.fitted) {
        return 0xFFFF;
    }
    uint32_t off = a & 0x3FFF;
    if (!(off & 0x2000)) {
        uint32_t i = (((off & 0x1FFE) | (uint32_t)(card.page & 0x3F) << 13) >> 1) & 0xFFFF;
        if (byte) {
            return card.ram[i | (off & 1)];
        }
        return (uint32_t)card.ram[i & 0xFFFE] | (uint32_t)card.ram[(i & 0xFFFE) + 1] << 8;
    }
    if (card.page & PAGE_RESET) {
        return 0xFF;
    }
    if ((off & 0x3000) == 0x2000) {
        uint8_t b = wd33c93_read(&card.sbic, (int)((off >> 2) & 1), arc_now());
        arc_schedule(wd33c93_next_event(&card.sbic));
        PLOG("card %llu SBIC R%d %02X", (unsigned long long)arc_now(), (int)((off >> 2) & 1), b);
        return b;
    }
    PLOG("card %llu DMA R %X", (unsigned long long)arc_now(), (unsigned)dma_register(off));
    return dma_read(off);
}

void podule_memc_write(uint32_t a, uint16_t v, bool byte)
{
    if (((a >> 14) & 3) != CARD_SLOT || !card.fitted) {
        return;
    }
    uint32_t off = a & 0x3FFF;
    if (!(off & 0x2000)) {
        uint32_t i = (((off & 0x1FFE) | (uint32_t)(card.page & 0x3F) << 13) >> 1) & 0xFFFF;
        if (byte) {
            card.ram[i | (off & 1)] = (uint8_t)v;
        } else {
            card.ram[i & 0xFFFE] = (uint8_t)v;
            card.ram[(i & 0xFFFE) + 1] = (uint8_t)(v >> 8);
        }
        return;
    }
    if (card.page & PAGE_RESET) {
        return;
    }
    if ((off & 0x3000) == 0x2000) {
        PLOG("card %llu SBIC W%d %02X", (unsigned long long)arc_now(), (int)((off >> 2) & 1), (unsigned)(v & 0xFF));
        wd33c93_write(&card.sbic, (int)((off >> 2) & 1), (uint8_t)v, arc_now());
    } else {
        PLOG("card %llu DMA W %X %02X", (unsigned long long)arc_now(), (unsigned)dma_register(off), (unsigned)(v & 0xFF));
        dma_write(off, (uint8_t)v);
    }
    arc_schedule(wd33c93_next_event(&card.sbic));
}

uint8_t podule_backplane_read(uint32_t a)
{
    if (!card.fitted) {
        return 0;                   /* (as before: no podule interrupts) */
    }
    switch (a & 0xFFFC) {
    case 0x0000:
        return (uint8_t)(((card.intstat & INT_CARD) && (card.page & PAGE_INTS) ? 1u << CARD_SLOT : 0) &
                         card.backplane_mask);
    case 0x0004:
        return card.backplane_mask;
    default:
        return 0xFF;
    }
}

void podule_backplane_write(uint32_t a, uint8_t v)
{
    if (card.fitted && (a & 0xFFFC) == 0x0004) {
        card.backplane_mask = v;
        update();
    }
}

/* ---- Time ---- */

uint64_t podule_next_event(void)
{
    return card.fitted ? wd33c93_next_event(&card.sbic) : NEVER;
}

void podule_event(void)
{
    wd33c93_sync(&card.sbic, arc_now());
}

/* ---- The disc ---- */

static bool image_read(void *ctx, uint64_t offset, void *buf, uint32_t bytes)
{
    (void)ctx;
    return card.f && fseeko(card.f, (off_t)offset, SEEK_SET) == 0 && fread(buf, 1, bytes, card.f) == bytes;
}

static bool image_write(void *ctx, uint64_t offset, const void *buf, uint32_t bytes)
{
    (void)ctx;
    if (!card.f || fseeko(card.f, (off_t)offset, SEEK_SET) != 0 || fwrite(buf, 1, bytes, card.f) != bytes) {
        return false;
    }
    card.dirty = true;
    space_forget(ARC_FLOPPIES + 1);
    return true;
}

bool scsicard_image_read(uint64_t offset, void *buf, uint32_t len)
{
    return offset <= card.size && len <= card.size - offset && image_read(NULL, offset, buf, len);
}

static void medium(void)
{
    scsi_io_t io = { .read = image_read, .write = image_write, .ctx = NULL };
    scsi_medium(&card.disc, &io, card.f ? card.size : 0, false);
}

bool arc_scsi_insert(const char *path)
{
    arc_scsi_eject();
    FILE *f = fopen(path, "r+b");
    if (!f) {
        return false;
    }
    fseeko(f, 0, SEEK_END);
    off_t size = ftello(f);
    if (size < 512 * 64) {
        fclose(f);
        return false;
    }
    card.f = f;
    card.size = (uint64_t)size & ~(uint64_t)511;
    snprintf(card.path, sizeof(card.path), "%s", path);
    ARC_LOG("SCSI: %s, %llu blocks", path, (unsigned long long)(card.size / 512));
    medium();
    space_forget(ARC_FLOPPIES + 1);
    return true;
}

void arc_scsi_eject(void)
{
    if (card.f) {
        fclose(card.f);
        card.f = NULL;
    }
    card.path[0] = 0;
    card.size = 0;
    card.dirty = false;
    medium();
    space_forget(ARC_FLOPPIES + 1);
}

const char *arc_scsi_path(void)
{
    return card.f ? card.path : NULL;
}

uint64_t arc_scsi_size(void)
{
    return card.f ? card.size : 0;
}

bool arc_scsi_dirty(void)
{
    return card.dirty;
}

void arc_scsi_flush(void)
{
    if (card.f && card.dirty) {
        fflush(card.f);
        card.dirty = false;
    }
}

void arc_scsi_status(uint32_t *reads, uint32_t *writes, bool *active)
{
    *reads = card.disc.reads;
    *writes = card.disc.writes;
    *active = card.disc.phase != SCSI_PHASE_FREE;
}

bool arc_scsi_fitted(void)
{
    return card.fitted;
}

/* ---- The CD-ROM (SCSI ID 4, 2048-byte blocks) ---- */

static bool cd_read(void *ctx, uint64_t offset, void *buf, uint32_t bytes)
{
    (void)ctx;
    return card.cd_f && fseeko(card.cd_f, (off_t)offset, SEEK_SET) == 0 && fread(buf, 1, bytes, card.cd_f) == bytes;
}

static void cd_medium(void)
{
    scsi_io_t io = { .read = cd_read, .write = NULL, .ctx = NULL };
    scsi_medium(&card.cdrom, &io, card.cd_f ? card.cd_size : 0, true);
}

bool arc_cd_insert(const char *path)
{
    arc_cd_eject();
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    fseeko(f, 0, SEEK_END);
    off_t size = ftello(f);
    if (size < 2048) {
        fclose(f);
        return false;
    }
    card.cd_f = f;
    card.cd_size = (uint64_t)size & ~(uint64_t)2047;
    snprintf(card.cd_path, sizeof(card.cd_path), "%s", path);
    ARC_LOG("SCSI CD-ROM: %s, %llu blocks", path, (unsigned long long)(card.cd_size / 2048));
    cd_medium();
    return true;
}

void arc_cd_eject(void)
{
    if (card.cd_f) {
        fclose(card.cd_f);
        card.cd_f = NULL;
    }
    card.cd_path[0] = 0;
    card.cd_size = 0;
    cd_medium();
}

const char *arc_cd_path(void)
{
    return card.cd_f ? card.cd_path : NULL;
}

uint64_t arc_cd_size(void)
{
    return card.cd_f ? card.cd_size : 0;
}

void arc_cd_status(uint32_t *reads, bool *active)
{
    *reads = card.cdrom.reads;
    *active = card.cdrom.phase != SCSI_PHASE_FREE;
}

/* ---- Setting up ---- */

void podule_init(void)
{
    static const scsi_drive_t drive = {
        .type = SCSI_DISK, .vendor = "ESP32ARC", .product = "SCSI disc", .revision = "1.0", .block = 512,
    };
    static const scsi_drive_t cd = {
        .type = SCSI_CDROM, .vendor = "SONY", .product = "CD-ROM CDU-541", .revision = "1.0", .block = 2048,
    };
    card.fitted = arc.cfg.scsi_rom != NULL && (arc.cfg.scsi_rom_size == 32768 || arc.cfg.scsi_rom_size == 65536);
    card.rom = arc.cfg.scsi_rom;
    card.rom_mask = arc.cfg.scsi_rom_size - 1;
    if (!scsi_present(&card.disc)) {
        scsi_init(&card.disc);
        scsi_attach(&card.disc, &drive);
        medium();
    }
    if (!scsi_present(&card.cdrom)) {
        scsi_init(&card.cdrom);
        scsi_attach(&card.cdrom, &cd);
        cd_medium();
    }
    wd33c93_config_t cfg = {
        .clock_hz = SBIC_HZ, .time_hz = arc.tick_mhz * 1000000u, .ctx = NULL, .irq = sbic_irq, .dma = dma,
    };
    cfg.bus[0] = &card.disc;
    cfg.bus[4] = &card.cdrom;
    wd33c93_init(&card.sbic, &cfg);
}

void podule_reset(void)
{
    card.page = 0;
    card.intstat = 0;
    card.sbic_int = false;
    card.mask = 0x0F;
    card.sel = card.base = 0;
    memset(card.ch, 0, sizeof(card.ch));
    card.backplane_mask = 0x0F;
    if (card.fitted) {
        scsi_bus_reset(&card.disc);
        scsi_bus_reset(&card.cdrom);
        wd33c93_reset(&card.sbic, arc_now());
        update();
    }
}

#else   /* the boards': no podules */

bool arc_scsi_insert(const char *path)
{
    (void)path;
    return false;
}

void arc_scsi_eject(void) {}
const char *arc_scsi_path(void) { return NULL; }
uint64_t arc_scsi_size(void) { return 0; }
bool arc_scsi_dirty(void) { return false; }
void arc_scsi_flush(void) {}

void arc_scsi_status(uint32_t *reads, uint32_t *writes, bool *active)
{
    *reads = *writes = 0;
    *active = false;
}

bool arc_scsi_fitted(void)
{
    return false;
}

bool arc_cd_insert(const char *path)
{
    (void)path;
    return false;
}

void arc_cd_eject(void) {}
const char *arc_cd_path(void) { return NULL; }
uint64_t arc_cd_size(void) { return 0; }

void arc_cd_status(uint32_t *reads, bool *active)
{
    *reads = 0;
    *active = false;
}

#endif
