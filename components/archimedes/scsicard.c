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
#define ETH_SLOT        1
#define PLOG(...)       do { if (arc_podule_log) { ARC_LOG(__VA_ARGS__); } } while (0)
#define INT_CARD        0x01
#define INT_TC          0x02
#define INT_SBIC        0x08
#define PAGE_INTS       0x40
#define PAGE_RESET      0x80
#define SBIC_HZ         8000000u    /* the WD33C93A's CLK: the selection timeout counts it */

/* EtherLan 500 (i-cubed EtherH, DP8390/NS8390) in podule slot 1 */
#define ETH_MEM_SIZE        32768u
#define ETHERH_CP_IE        0x01
#define ETHERH_CP_IF        0x02
#define ETHERH_CP_HEARTBEAT 0x04
enum { DP_CR_STP = 0x01, DP_CR_STA = 0x02, DP_CR_TXP = 0x04 };
enum { DP_ISR_PRX = 0x01, DP_ISR_PTX = 0x02, DP_ISR_OVW = 0x10, DP_ISR_RDC = 0x40, DP_ISR_RST = 0x80 };
enum { DP_RCR_AB = 0x04, DP_RCR_AM = 0x08, DP_RCR_PRO = 0x10, DP_RCR_MON = 0x20 };

static struct {
    bool fitted;
    const uint8_t *rom;
    uint32_t rom_mask;
    uint8_t builtin_rom[256];
    uint8_t page;
    uint8_t ctrl;                   /* ETHERH_CP_* */
    uint8_t mac[6];
    /* DP8390 / NS8390 state */
    uint8_t cr, isr, imr, dcr, tcr, rcr, tsr, rsr, ncr;
    uint8_t pstart, pstop, bnry, tpsr, curr;
    uint16_t tbcr, rsar, rbcr, crda;
    uint8_t par[6], mar[8], cntr[3];
    uint8_t *mem;                   /* 32 KB packet buffer (pages 0x00..0x7F) */
    uint32_t sent, received;
} eth;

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

static bool eth_irq_pending(void)
{
    return eth.fitted && (eth.isr & eth.imr & 0x7F) != 0;
}

static uint8_t backplane_irqs(void)
{
    uint8_t bits = 0;
    if (card.fitted && (card.intstat & INT_CARD) && (card.page & PAGE_INTS)) {
        bits |= (uint8_t)(1u << CARD_SLOT);
    }
    if (eth.fitted && (eth.ctrl & ETHERH_CP_IE) && eth_irq_pending()) {
        bits |= (uint8_t)(1u << ETH_SLOT);
    }
    return (uint8_t)(bits & card.backplane_mask);
}

static void update(void)
{
    card.intstat = (uint8_t)((card.intstat & INT_TC) | (card.sbic_int ? INT_SBIC : 0));
    if (card.intstat) {
        card.intstat |= INT_CARD;
    }
    ioc_irqb(IRQB_PODULE, backplane_irqs() != 0);
}

/* ---- EtherLan 500 (DP8390/NS8390) in podule slot 1 ---- */

static void eth_build_rom(void)
{
    memset(eth.builtin_rom, 0, sizeof(eth.builtin_rom));
    /* Acorn Expansion Card extended ECId header (16 bytes) */
    eth.builtin_rom[0] = 0x00;      /* ECId: 8-bit podule, extended ID */
    eth.builtin_rom[1] = 0x03;      /* flags: chunk directory + IRQ pointers */
    eth.builtin_rom[2] = 0x00;
    eth.builtin_rom[3] = 0xD4;      /* product 0x00D4: i-cubed EtherLan 500 */
    eth.builtin_rom[4] = 0x00;
    eth.builtin_rom[5] = 0x46;      /* manufacturer 0x0046: i-cubed */
    eth.builtin_rom[6] = 0x00;
    eth.builtin_rom[7] = 0x00;      /* country: UK */
    eth.builtin_rom[8] = 0x00;      /* IRQ status pointer: IOC offset 0x2000 */
    eth.builtin_rom[9] = 0x20;
    eth.builtin_rom[10] = 0x00;
    eth.builtin_rom[11] = ETHERH_CP_IF; /* IRQ status mask: bit 1 */
    /* Chunk 0 at 0x10: description string (0xF5) with MAC address */
    char desc[64];
    int dlen = snprintf(desc, sizeof(desc), "EtherLan 500 (%02x:%02x:%02x:%02x:%02x:%02x)",
                        eth.mac[0], eth.mac[1], eth.mac[2], eth.mac[3], eth.mac[4], eth.mac[5]) + 1;
    eth.builtin_rom[0x10] = 0xF5;
    eth.builtin_rom[0x11] = (uint8_t)dlen;
    eth.builtin_rom[0x12] = (uint8_t)(dlen >> 8);
    eth.builtin_rom[0x13] = 0x00;
    eth.builtin_rom[0x14] = 0x20;   /* offset 0x20 */
    eth.builtin_rom[0x18] = 0x00;   /* end of chunk directory */
    memcpy(eth.builtin_rom + 0x20, desc, (size_t)dlen);
}

static bool eth_ring_valid(void)
{
    return eth.pstop <= (ETH_MEM_SIZE / 256u) && eth.pstart < eth.pstop;
}

static bool eth_multicast_ok(const uint8_t *dst)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (int i = 0; i < 6; i++) {
        uint8_t b = dst[i];
        for (int k = 0; k < 8; k++, b >>= 1) {
            bool top = ((crc >> 31) ^ (b & 1)) != 0;
            crc <<= 1;
            if (top) {
                crc ^= 0x04C11DB7u;
            }
        }
    }
    int idx = (int)(crc >> 26);
    return ((eth.mar[idx >> 3] >> (idx & 7)) & 1) != 0;
}

static bool eth_accepted(const uint8_t *dst)
{
    if (eth.rcr & DP_RCR_PRO) {
        return true;
    }
    if (dst[0] & 1) {
        static const uint8_t bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
        if (memcmp(dst, bcast, 6) == 0) {
            return (eth.rcr & DP_RCR_AB) != 0;
        }
        return (eth.rcr & DP_RCR_AM) && eth_multicast_ok(dst);
    }
    return memcmp(dst, eth.par, 6) == 0;
}

static int eth_receive(const uint8_t *frame, int len)
{
    if (!eth.fitted || !eth.mem || (eth.cr & DP_CR_STP) || !(eth.cr & DP_CR_STA) ||
        (eth.rcr & DP_RCR_MON) || !eth_ring_valid() || len < 6 || len > 1514) {
        return 1;
    }
    if (!eth_accepted(frame)) {
        return 1;
    }
    int n = len < 60 ? 60 : len;
    int total = n + 4, pages = (total + 255) / 256;
    int ring = eth.pstop - eth.pstart;
    int used = (eth.curr - eth.bnry + ring) % ring;
    if (pages >= ring - used) {
        return 0;
    }
    uint8_t status = (uint8_t)(0x01 | ((frame[0] & 1) ? 0x20 : 0));
    int next = eth.curr + pages;
    if (next >= eth.pstop) {
        next -= ring;
    }
    uint16_t a = (uint16_t)(eth.curr << 8);
    uint8_t hdr[4] = { status, (uint8_t)next, (uint8_t)total, (uint8_t)(total >> 8) };
    for (int i = 0; i < total; i++) {
        eth.mem[a & (ETH_MEM_SIZE - 1)] = i < 4 ? hdr[i] : i - 4 < len ? frame[i - 4] : 0;
        if (++a >= (uint16_t)(eth.pstop << 8)) {
            a = (uint16_t)(eth.pstart << 8);
        }
    }
    eth.curr = (uint8_t)next;
    eth.rsr = status;
    eth.isr |= DP_ISR_PRX;
    eth.received++;
    update();
    return 1;
}

static void eth_transmit(void)
{
    uint8_t frame[1514];
    int len = eth.tbcr > sizeof(frame) ? (int)sizeof(frame) : eth.tbcr;
    for (int i = 0; i < len; i++) {
        frame[i] = eth.mem[((uint32_t)(eth.tpsr << 8) + (uint32_t)i) & (ETH_MEM_SIZE - 1)];
    }
    if (eth.tcr & 0x06) {
        eth_receive(frame, len);
    } else if (len >= 14 && arc.cfg.net_send) {
        arc.cfg.net_send(frame, len);
        eth.sent++;
    }
    eth.tsr = 0x01;
    eth.ncr = 0;
    eth.cr &= (uint8_t)~DP_CR_TXP;
    eth.isr |= DP_ISR_PTX;
    update();
}

static void eth_dma_advance(void)
{
    eth.crda++;
    if (eth_ring_valid() && eth.crda == (uint16_t)(eth.pstop << 8)) {
        eth.crda = (uint16_t)(eth.pstart << 8);
    }
    if (eth.rbcr && --eth.rbcr == 0) {
        eth.isr |= DP_ISR_RDC;
        update();
    }
}

static uint8_t eth_data_read8(void)
{
    uint8_t v = eth.mem ? eth.mem[eth.crda & (ETH_MEM_SIZE - 1)] : 0xFF;
    eth_dma_advance();
    return v;
}

static void eth_data_write8(uint8_t v)
{
    if (eth.mem) {
        eth.mem[eth.crda & (ETH_MEM_SIZE - 1)] = v;
    }
    eth_dma_advance();
}

static uint8_t eth_dp_read(int r)
{
    if (r == 0) {
        return eth.cr;
    }
    int page = eth.cr >> 6;
    if (page == 0) {
        switch (r) {
        case 0x03: return eth.bnry;
        case 0x04: return eth.tsr;
        case 0x05: return eth.ncr;
        case 0x07: return eth.isr;
        case 0x08: return (uint8_t)eth.crda;
        case 0x09: return (uint8_t)(eth.crda >> 8);
        case 0x0C: return eth.rsr;
        case 0x0D: case 0x0E: case 0x0F: return eth.cntr[r - 0x0D];
        case 0x0A: case 0x0B: return 0xFF;
        default: return 0;
        }
    }
    if (page == 1) {
        return r <= 6 ? eth.par[r - 1] : r == 7 ? eth.curr : eth.mar[r - 8];
    }
    if (page == 2) {
        switch (r) {
        case 0x01: return eth.pstart;
        case 0x02: return eth.pstop;
        case 0x04: return eth.tpsr;
        case 0x0C: return (uint8_t)(eth.rcr | 0xC0);
        case 0x0D: return (uint8_t)(eth.tcr | 0xE0);
        case 0x0E: return (uint8_t)(eth.dcr | 0x80);
        case 0x0F: return (uint8_t)(eth.imr | 0x80);
        default: return 0;
        }
    }
    return 0xFF;
}

static void eth_dp_write(int r, uint8_t v)
{
    if (r == 0) {
        if (v & DP_CR_STP) {
            eth.cr = (uint8_t)((eth.cr & ~DP_CR_STA) | DP_CR_STP);
            eth.isr |= DP_ISR_RST;
        } else if (v & DP_CR_STA) {
            eth.cr = (uint8_t)((eth.cr & ~DP_CR_STP) | DP_CR_STA);
            eth.isr &= (uint8_t)~DP_ISR_RST;
        }
        eth.cr = (uint8_t)((eth.cr & (DP_CR_STP | DP_CR_STA | DP_CR_TXP)) | (v & 0xF8));
        int rd = (v >> 3) & 7;
        if (rd == 1 || rd == 2) {
            eth.crda = eth.rsar;
            if (eth.rbcr == 0) {
                eth.isr |= DP_ISR_RDC;
            }
        } else if (rd == 3 && eth.mem) {
            eth.rsar = eth.crda = (uint16_t)(eth.bnry << 8);
            eth.rbcr = (uint16_t)(eth.mem[(eth.crda + 2) & (ETH_MEM_SIZE - 1)] |
                                  ((uint16_t)eth.mem[(eth.crda + 3) & (ETH_MEM_SIZE - 1)] << 8));
        } else if (rd >= 4 && eth.rbcr == 0 && !(v & DP_CR_STP)) {
            eth.isr |= DP_ISR_RDC;
        }
        if ((v & DP_CR_TXP) && (eth.cr & DP_CR_STA)) {
            eth.cr |= DP_CR_TXP;
            eth_transmit();
        }
        update();
        return;
    }
    int page = eth.cr >> 6;
    if (page == 0) {
        switch (r) {
        case 0x01: eth.pstart = v; break;
        case 0x02: eth.pstop = v; break;
        case 0x03: eth.bnry = v; break;
        case 0x04: eth.tpsr = v; break;
        case 0x05: eth.tbcr = (uint16_t)((eth.tbcr & 0xFF00) | v); break;
        case 0x06: eth.tbcr = (uint16_t)((eth.tbcr & 0x00FF) | (uint16_t)v << 8); break;
        case 0x07: eth.isr &= (uint8_t)~(v & 0x7F); update(); break;
        case 0x08: eth.rsar = (uint16_t)((eth.rsar & 0xFF00) | v); eth.crda = eth.rsar; break;
        case 0x09: eth.rsar = (uint16_t)((eth.rsar & 0x00FF) | (uint16_t)v << 8); eth.crda = eth.rsar; break;
        case 0x0A: eth.rbcr = (uint16_t)((eth.rbcr & 0xFF00) | v); break;
        case 0x0B: eth.rbcr = (uint16_t)((eth.rbcr & 0x00FF) | (uint16_t)v << 8); break;
        case 0x0C: eth.rcr = v & 0x3F; break;
        case 0x0D: eth.tcr = v & 0x1F; break;
        case 0x0E: eth.dcr = v & 0x7F; break;
        case 0x0F: eth.imr = v & 0x7F; update(); break;
        }
    } else if (page == 1) {
        if (r <= 6) {
            eth.par[r - 1] = v;
        } else if (r == 7) {
            eth.curr = v;
        } else {
            eth.mar[r - 8] = v;
        }
    }
}

bool arc_net_fitted(void)
{
    return eth.fitted;
}

int arc_net_receive(const uint8_t *frame, int len)
{
    return eth_receive(frame, len);
}

void arc_net_counts(uint32_t *sent, uint32_t *received)
{
    *sent = eth.sent;
    *received = eth.received;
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
    return card.fitted || eth.fitted;
}

uint32_t podule_ioc_read(uint32_t a)
{
    uint32_t slot = (a >> 14) & 3;
    uint32_t off = a & 0x3FFF;
    if (slot == ETH_SLOT && eth.fitted) {
        switch (off & 0x3000) {
        case 0x0000: case 0x1000: {
            uint32_t idx = ((off & 0x1FFC) >> 2) | ((uint32_t)(eth.page & 0x3F) << 11);
            return eth.rom[idx & eth.rom_mask];
        }
        case 0x2000:
            return (uint32_t)((eth.ctrl & ETHERH_CP_IE) | (eth_irq_pending() ? ETHERH_CP_IF : 0) |
                              ETHERH_CP_HEARTBEAT);
        default:
            return 0xFF;
        }
    }
    if (slot != CARD_SLOT || !card.fitted) {
        return 0xFF;                /* an empty slot */
    }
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
    uint32_t slot = (a >> 14) & 3;
    if (slot == ETH_SLOT && eth.fitted) {
        switch (a & 0x3000) {
        case 0x2000:
            eth.ctrl = v;
            update();
            break;
        case 0x3000:
            eth.page = v & 0x3F;
            break;
        default:
            break;
        }
        return;
    }
    if (slot != CARD_SLOT || !card.fitted) {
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
    uint32_t slot = (a >> 14) & 3;
    uint32_t off = a & 0x3FFF;
    if (slot == ETH_SLOT && eth.fitted) {
        if ((off & 0x3000) == 0x1000) {         /* ETHERH500_DATAPORT (0x400 << 2) */
            if (!byte || (eth.dcr & 1)) {
                uint16_t lo = eth_data_read8();
                uint16_t hi = eth_data_read8();
                return (uint32_t)(lo | (hi << 8));
            }
            return eth_data_read8();
        }
        if ((off & 0x3FC0) == 0x0000) {         /* ETHERH500_NS8390 (0x000 << 2) */
            return eth_dp_read((int)((off >> 2) & 0x0F));
        }
        return 0xFFFF;
    }
    if (slot != CARD_SLOT || !card.fitted) {
        return 0xFFFF;
    }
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
    uint32_t slot = (a >> 14) & 3;
    uint32_t off = a & 0x3FFF;
    if (slot == ETH_SLOT && eth.fitted) {
        if ((off & 0x3000) == 0x1000) {         /* ETHERH500_DATAPORT */
            if (!byte || (eth.dcr & 1)) {
                eth_data_write8((uint8_t)v);
                eth_data_write8((uint8_t)(v >> 8));
            } else {
                eth_data_write8((uint8_t)v);
            }
            return;
        }
        if ((off & 0x3FC0) == 0x0000) {         /* ETHERH500_NS8390 */
            eth_dp_write((int)((off >> 2) & 0x0F), (uint8_t)v);
        }
        return;
    }
    if (slot != CARD_SLOT || !card.fitted) {
        return;
    }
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
    if (!podule_space()) {
        return 0;                   /* (as before: no podule interrupts) */
    }
    switch (a & 0xFFFC) {
    case 0x0000:
        return backplane_irqs();
    case 0x0004:
        return card.backplane_mask;
    default:
        return 0xFF;
    }
}

void podule_backplane_write(uint32_t a, uint8_t v)
{
    if (podule_space() && (a & 0xFFFC) == 0x0004) {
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

    /* Podule slot 1: i-cubed EtherLan 500 (EtherH, DP8390/NS8390) */
    eth.fitted = arc.cfg.net_send != NULL;
    if (eth.fitted) {
        static const uint8_t default_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
        bool zero = true;
        for (int i = 0; i < 6; i++) {
            if (arc.cfg.net_mac[i]) {
                zero = false;
            }
        }
        memcpy(eth.mac, zero ? default_mac : arc.cfg.net_mac, 6);
        if (!eth.mem) {
            eth.mem = arc_calloc(1, ETH_MEM_SIZE);
            if (!eth.mem) {
                eth.fitted = false;
            }
        }
        if (eth.fitted) {
            eth_build_rom();
            if (arc.cfg.eth_rom != NULL && arc.cfg.eth_rom_size >= 256 &&
                (arc.cfg.eth_rom_size & (arc.cfg.eth_rom_size - 1)) == 0) {
                eth.rom = arc.cfg.eth_rom;
                eth.rom_mask = arc.cfg.eth_rom_size - 1;
            } else {
                eth.rom = eth.builtin_rom;
                eth.rom_mask = sizeof(eth.builtin_rom) - 1;
            }
        }
    }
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
    }
    if (eth.fitted) {
        eth.page = 0;
        eth.ctrl = 0;
        eth.cr = 0x21;
        eth.isr = DP_ISR_RST;
        eth.imr = eth.dcr = eth.tcr = eth.rcr = eth.tsr = eth.rsr = eth.ncr = 0;
        eth.pstart = eth.pstop = eth.bnry = eth.tpsr = eth.curr = 0;
        eth.tbcr = eth.rsar = eth.rbcr = eth.crda = 0;
        memcpy(eth.par, eth.mac, 6);
        memset(eth.mar, 0, sizeof(eth.mar));
        memset(eth.cntr, 0, sizeof(eth.cntr));
        if (eth.mem) {
            memset(eth.mem, 0, ETH_MEM_SIZE);
        }
    }
    if (podule_space()) {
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

bool arc_net_fitted(void)
{
    return false;
}

int arc_net_receive(const uint8_t *frame, int len)
{
    (void)frame;
    (void)len;
    return 1;
}

void arc_net_counts(uint32_t *sent, uint32_t *received)
{
    *sent = *received = 0;
}

#endif
