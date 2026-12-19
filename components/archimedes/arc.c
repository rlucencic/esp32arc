/*
 * The Archimedes: the ARM2's bus (what the page table doesn't map), the
 * frame loop and its events, reset, status and the debugger.
 */
#include <string.h>
#include "arc_internal.h"
#include "emudbg.h"

arc_machine_t arc;

static uint64_t s_frame_start;

/* ---- I/O: 0x3000000-0x33FFFFF ----
 *
 * Bits 16-18 choose a device, 19-20 the cycle's speed, 21 the IOC:
 *   bank 0 (bit 21) the IOC's registers   1 the WD1772   2 Econet
 *   3 the serial port   4 podules   5 latches (printer 10, B 18, A 40)
 *   6 the podules' interrupt backplane
 */

#define IO_TICKS    (arc.tick_mhz / 2)  /* an IOC cycle's wait: 0.5 us */

/* The IOEB (bank 5): ID, the VIDC's clock, the monitor's ID, the A3010's
 * joysticks.
 *
 * The monitor lead's ID lines (bits 0-3) are each high, low or the
 * horizontal sync; the control register's bit 2 inverts the sync they see,
 * which is how RISC OS 3.11 tells a sync line from the others (it reads
 * them 256 times with the bit set and clear). Its lead table: ID0 low with
 * ID1 and ID2 high a VGA monitor (MonitorType 3, mode 27), three other
 * multisync and VGA leads, anything else a TV (mode 12, 50 Hz). The A3010's
 * is the standard monitor's or a TV's (ID0 the sync, the others high); the
 * A3020's and A5000's a colour VGA monitor's (ID0 tied low, as on a VGA
 * connector), which they always had here: before the inversion was there,
 * RISC OS saw the sync line as low.
 */
static uint8_t ioeb_read(uint32_t a)
{
    switch (a & 0xF8) {
    case 0x50:
        return 0x05;                    /* an IOEB */
    case 0x70:
        if (arc.cfg.model == ARC_MODEL_A3010) {
            return (vidc_hsync() != ((arc.ioeb_control & 4) != 0)) ? 0x0F : 0x0E;
        }
        return 0x0E;
    case 0x78:                          /* 78 port 0, 7C port 1: switches to 0 V, bits 5-7 011 */
        if (arc.cfg.model == ARC_MODEL_A3010) {
            return (uint8_t)(0x60 | (~arc.joystick[(a >> 2) & 1] & 0x1F));
        }
        return 0xFF;
    default:
        return 0xFF;
    }
}

static void ioeb_write(uint32_t a, uint8_t v)
{
    static const uint16_t khz[4] = { 24000, 25175, 36000, 24000 };
    if ((a & 0xF8) == 0x48) {
        arc.ioeb_control = v & 0x0F;    /* 1-0 the VIDC's clock, 2 the sync's inversion */
        vidc_set_clock(khz[v & 3]);
    }
}

static uint32_t io_read(uint32_t a)
{
    arc.cpu.left -= IO_TICKS;
    if (!(a & ((1u << 16) | (1u << 17) | (1u << 21)))) {
        return 0xFF;                    /* MEMC's podule space */
    }
    bool a3020 = ARC_HAS_711;
    switch ((a >> 16) & 7) {
    case 0:
        return (a & (1u << 21)) ? ioc_read(a) : 0xFF;
    case 1:
        return a3020 ? 0xFF : fdc_read((int)((a >> 2) & 3));
#ifdef ARC_PODULES
    case 4:
        return podule_space() ? podule_ioc_read(a) : 0xFF;
#endif
    case 5:
        if (a3020) {
            return ioeb_read(a);
        }
        switch (a & 0xFFFC) {
        case 0x50: return 0;            /* no IOEB */
        default: return 0xFF;
        }
    case 6:
#ifdef ARC_PODULES
        return podule_backplane_read(a);
#else
        return 0;                       /* no podule interrupts */
#endif
    default:
        return 0xFF;
    }
}

static void io_write(uint32_t a, uint8_t v)
{
    arc.cpu.left -= IO_TICKS;
    if (!(a & ((1u << 16) | (1u << 17) | (1u << 21)))) {
        return;
    }
    bool a3020 = ARC_HAS_711;
    switch ((a >> 16) & 7) {
    case 0:
        if (a & (1u << 21)) {
            ioc_write(a, v);
        }
        break;
    case 1:
        if (!a3020) {
            fdc_write((int)((a >> 2) & 3), v);
        }
        break;
#ifdef ARC_PODULES
    case 4:
        if (podule_space()) {
            podule_ioc_write(a, v);
        }
        break;
    case 6:
        podule_backplane_write(a, v);
        break;
#endif
    case 5:
        if (a3020) {
            ioeb_write(a, v);
            break;
        }
        switch (a & 0xFFFC) {
        case 0x18: fdc_latch_b(v); break;
        case 0x40: fdc_latch_a(v); break;
        case 0x48:                      /* the A540's video clock (Arculator) */
            if (arc.cfg.model == ARC_MODEL_A540) {
                static const uint16_t khz[4] = { 24000, 25175, 36000, 24000 };
                vidc_set_clock(khz[v & 3]);
            }
            break;
        default: break;
        }
        break;
    default:
        break;
    }
}

/* ---- The bus ---- */

/* The A3020's 82C711 and its DMA acknowledges (any cycle speed) */
static inline bool c711_space(uint32_t addr)
{
    uint32_t a = addr & ~0x180000u;
    return a >= 0x3010000 && a < 0x302C000;
}

static bool user_mode(void)
{
    return (arc.cpu.psr & ARM2_MODE) == ARM2_USR;
}

static uint32_t bus_read(void *ctx, uint32_t addr, bool byte, bool *abort)
{
    (void)ctx;
    if (addr < 0x2000000) {
        *abort = true;                  /* unmapped, or not for this mode */
        return 0;
    }
    if (addr >= 0x3400000) {
        return 0xFFFFFFFF;              /* no low ROM (and the high one is mapped) */
    }
    if (user_mode()) {
        *abort = true;
        return 0;
    }
    if (ARC_HAS_711 && c711_space(addr)) {
        arc.cpu.left -= IO_TICKS;
        return c711_read(addr & ~0x180000u, byte);
    }
#ifdef ARC_PODULES
    if (podule_space() && addr >= 0x3000000 && addr < 0x3400000 && !(addr & 0x230000)) {
        arc.cpu.left -= IO_TICKS;       /* MEMC's podule space: a card's 16 bits */
        return podule_memc_read(addr, byte);
    }
#endif
    if (addr < 0x3000000) {
        /* physical RAM, the first time after a reset */
        memc_latch_off();
        const uint8_t *p = memc_phys(addr - 0x2000000);
        uint32_t v;
        memcpy(&v, (const uint8_t *)((uintptr_t)p & ~(uintptr_t)3), 4);
        return byte ? *p : v;
    }
    return io_read(addr);
}

static void bus_write(void *ctx, uint32_t addr, uint32_t v, bool byte, bool *abort)
{
    (void)ctx;
    if (addr < 0x2000000) {
        if (!memc.rom_latch) {
            *abort = true;
        }
        return;                         /* while the ROM is at 0, writes go nowhere */
    }
    if (user_mode()) {
        *abort = true;
        return;
    }
    if (addr < 0x3000000) {
        memc_latch_off();
        uint8_t *p = memc_phys(addr - 0x2000000);
        if (byte) {
            *p = (uint8_t)v;
        } else {
            memcpy((uint8_t *)((uintptr_t)p & ~(uintptr_t)3), &v, 4);
        }
        return;
    }
#ifdef ARC_PODULES
    if (podule_space() && addr >= 0x3000000 && addr < 0x3400000 && !(addr & 0x230000)) {
        arc.cpu.left -= IO_TICKS;
        podule_memc_write(addr, (uint16_t)(v >> 16), byte);   /* (bits 16-31, as the IOC's) */
        return;
    }
#endif
    if (ARC_HAS_711 && c711_space(addr)) {
        arc.cpu.left -= IO_TICKS;
        c711_write(addr & ~0x180000u, v >> 16, byte);   /* written data on bits 16-31 */
    } else if (addr < 0x3400000) {
        io_write(addr, (uint8_t)(v >> 16));     /* the IOC's data is bits 16-23 */
    } else if (addr < 0x3600000) {
        vidc_write(v);
    } else if (addr < 0x3800000) {
        memc_write_register(addr);
    } else {
        memc_write_cam(addr);
    }
}

/* ---- Time ---- */

/* The next event but the raster's: never later than it is (arc_schedule()
 * lowers it; it's worked out again after the events, and each frame)
 */
static uint64_t s_other;

void arc_schedule(uint64_t t)
{
    if (t < s_other) {
        s_other = t;
    }
    if (t < arc.run_until) {
        arc.run_until = t;
        arm2_end_run(&arc.cpu);
    }
}

static uint64_t other_events(void)
{
    uint64_t t = ioc_next_event();
    uint64_t e = keyboard_next_event();
    if (e < t) t = e;
    e = ARC_HAS_711 ? c711_next_event() : fdc_next_event();
    if (e < t) t = e;
#ifdef ARC_PODULES
    e = podule_next_event();
    if (e < t) t = e;
#endif
    return t;
}


void arc_run_frame(void)
{
    uint64_t frame_end = s_frame_start + FRAME_TICKS;
    uint32_t insns = arc.cpu.insns;
    s_other = other_events();
    for (;;) {
        uint64_t now = arc_now();
        if (now >= frame_end) {
            break;
        }
        uint64_t until = vidc.stop_at < s_other ? vidc.stop_at : s_other;
        if (until > frame_end) {
            until = frame_end;
        }
        if (until > now) {
            arc.run_until = until;
            arm2_run(&arc.cpu, (int32_t)(until - now));
            arc.run_until = NEVER;
            now = arc_now();
        }
        if (vidc.line_end <= now) {
            do {
                vidc_line_end();
                now = arc_now();
            } while (vidc.line_end <= now);
            sound_run();
        }
        if (s_other > now) {
            continue;
        }
        if (ioc_next_event() <= now) {
            ioc_event();
        }
        if (keyboard_next_event() <= now) {
            keyboard_event();
        }
        if (ARC_HAS_711) {
            if (c711_next_event() <= now) {
                c711_event();
            }
        } else if (fdc_next_event() <= now) {
            fdc_event();
        }
#ifdef ARC_PODULES
        if (podule_next_event() <= now) {
            podule_event();
        }
#endif
        s_other = other_events();
    }
    sound_run();
    s_frame_start = frame_end;
    arc.insns_last = arc.cpu.insns - insns;
    arc.frames++;
    space_frame();
}

/* ---- The debugger ---- */

#if EMUDBG_ENABLED
static emudbg_cpu_t s_dbg_cpu;

static void dbg_where(char *buf, size_t len)
{
    snprintf(buf, len, "frame %u, VIDC line %d", (unsigned)arc.frames, vidc.line);
}

static void dbg_screen(int *w, int *h)
{
    arc_screen_size(w, h);
}

static const emudbg_machine_t s_dbg_machine = {
    .name = "Acorn Archimedes",
    .cpus = &s_dbg_cpu,
    .cpu_count = 1,
    .where = dbg_where,
    .reset = arc_reset,
    .screen = dbg_screen,
    .render_line = arc_render_line_rgb565,
    .type = arc_type,
};
#endif

/* ---- Starting ---- */

void arc_reset(void)
{
    memc_reset();
    ioc_reset();
    vidc_reset();
    sound_reset();
    cmos_reset();
    fdc_reset();
    if (ARC_HAS_711) {
        c711_reset();
    }
    arm2_reset(&arc.cpu);
    keyboard_reset();
#ifdef ARC_PODULES
    podule_reset();
#endif
    arc.ioeb_control = 0;
    s_frame_start = arc_now();
    arc.run_until = NEVER;
    emudbg_rearm();
}

bool arc_init(const arc_config_t *cfg)
{
    if (!cfg->ram || !cfg->rom || !cfg->page_table || !cfg->cmos) {
        return false;
    }
    if ((cfg->ram_size & (cfg->ram_size - 1)) || (cfg->rom_size & (cfg->rom_size - 1))) {
        return false;                   /* powers of two: they wrap by masks */
    }
    if (cfg->ram_size > MEMC_PAGES * 32768u) {
        return false;                   /* more MEMCs than this build has pages for */
    }
    /* The ARM3: the A5000's, or the A440's upgrade. Its ticks a clock its
     * core's (25 MHz) and the memory's (8, 12) both divide: a core cycle
     * fclk of them, a memory cycle mclk
     */
    bool arm3 = cfg->model == ARC_MODEL_A5000 || cfg->model == ARC_MODEL_A540 ||
                (cfg->model == ARC_MODEL_A440 && cfg->arm3);
#ifndef ARM2_ARM3
    if (arm3) {
        return false;                   /* (the desktop's: the ARM2 core without the ARM3) */
    }
#endif
    arc.cfg = *cfg;
    arc.cfg.arm3 = arm3;
    arc.frames = 0;
    int fclk = 1;
    if (cfg->model == ARC_MODEL_A5000) {
        arc.tick_mhz = 300;             /* 25 MHz: 12 ticks, 12 MHz: 25 */
        arc.mclk = 25;
        fclk = 12;
    } else if (cfg->model == ARC_MODEL_A540) {
        arc.tick_mhz = 156;             /* 26 MHz: 6 ticks, 12 MHz: 13 */
        arc.mclk = 13;
        fclk = 6;
    } else if (arm3) {
        arc.tick_mhz = 200;             /* 25 MHz: 8 ticks, 8 MHz: 25 */
        arc.mclk = 25;
        fclk = 8;
    } else {
        arc.tick_mhz = cfg->model == ARC_MODEL_A440 ? 8 : 12;      /* the ARM250's 12 MHz */
        arc.mclk = 1;
    }
    arm2_bus_t bus = { .read = bus_read, .write = bus_write, .ctx = NULL };
    arc.cpu.swp = cfg->model != ARC_MODEL_A440 || arm3;     /* the ARM250's and ARM3's SWP */
    arm2_init(&arc.cpu, &bus, cfg->page_table);
#ifdef ARM2_ARM3
    if (!arm2_set_arm3(&arc.cpu, arm3, fclk, (int)arc.mclk)) {
        return false;
    }
#else
    (void)fclk;
#endif
    memset(cfg->ram, 0, cfg->ram_size);
    cmos_init();
#ifdef ARC_PODULES
    podule_init();
#else
    if (cfg->scsi_rom) {
        return false;                   /* (the desktop's: no podules here) */
    }
#endif
    arc_reset();
#if EMUDBG_ENABLED
    s_dbg_cpu = (emudbg_cpu_t){ .name = arm3 ? "ARM3" : cfg->model != ARC_MODEL_A440 ? "ARM250" : "ARM2",
                                .arch = &emudbg_arch_arm2, .core = &arc.cpu };
    emudbg_set_machine(&s_dbg_machine);
#endif
    return true;
}

void arc_joystick(int port, uint8_t bits)
{
    if (port == 0 || port == 1) {
        arc.joystick[port] = bits & 0x1F;
    }
}

/* ---- State ---- */

void arc_get_arm3(arc_arm3_t *a)
{
    memset(a, 0, sizeof(*a));
#ifdef ARM2_ARM3
    static uint64_t hits, misses;
    if (arc.cpu.arm3) {
        uint64_t h = arc.cpu.cache_hits - hits, m = arc.cpu.cache_misses - misses;
        hits = arc.cpu.cache_hits;
        misses = arc.cpu.cache_misses;
        a->cache_on = arc.cpu.cache_on;
        a->hit_percent = h + m ? 100.0 * (double)h / (double)(h + m) : 0.0;
    }
#endif
}

void arc_get_status(arc_status_t *s)
{
    memset(s, 0, sizeof(*s));
    s->frames = arc.frames;
    s->pc = arc.cpu.pc;
    s->psr = arc.cpu.psr;
    s->insns = arc.insns_last;
    arc_screen_size(&s->width, &s->height);
    s->bpp = 1 << vidc.bpp_log;
    s->hz100 = (int)vidc.hz100;
    s->sound_on = memc.sound_dma;
    s->sample_rate = sound_byte_rate();
    uint32_t frac = 0;
    uint32_t line = vidc_line_ticks(&frac);
    s->dma_percent = line ? (int)(vidc.dma_ticks * 100 / line) : 0;
}

void arc_get_chips(arc_chips_t *c)
{
    memset(c, 0, sizeof(*c));
    static const uint16_t rom_ns[4] = { 450, 325, 200, 200 };
    c->page_kb = 4 << memc.psize;
    c->pages = (int)(arc.cfg.ram_size / ((uint32_t)ARM2_PAGE_SIZE << memc.psize));
    for (int p = 0; p < c->pages && p < MEMC_PAGES; p++) {
        c->mapped += memc.phys_to_log[p] >= 0;
    }
    c->os_mode = memc.os_mode;
    c->video_dma = memc.video_dma;
    c->sound_dma = memc.sound_dma;
    c->rom_at_0 = memc.rom_latch;
    c->rom_ns = rom_ns[(memc.control >> 6) & 3];
    c->vinit = memc.vinit;
    c->vstart = memc.vstart;
    c->vend = memc.vend;
    c->cinit = memc.cinit;
    c->sstart = memc.sstart;
    c->sendn = memc.sendn;
    for (int i = 0; i < 16; i++) {
        c->palette[i] = (uint16_t)(vidc.reg[i] & 0x1FFF);
    }
    c->border = (uint16_t)(vidc.reg[0x40 >> 2] & 0x1FFF);
    for (int i = 0; i < 3; i++) {
        c->pointer_colour[i] = (uint16_t)(vidc.reg[(0x44 >> 2) + i] & 0x1FFF);
    }
    c->control = vidc.reg[0xE0 >> 2];
    c->clock_khz = vidc.clock_khz;
    c->pointer = vidc_pointer_shown();
    sound_status(&c->sound_us, c->stereo);
    c->irqa = ioc.irqa | IRQA_FORCE;
    c->irqa_mask = ioc.irqa_mask;
    c->irqb = ioc.irqb;
    c->irqb_mask = ioc.irqb_mask;
    c->fiq = ioc.fiq | FIQ_FORCE;
    c->fiq_mask = ioc.fiq_mask;
    for (int i = 0; i < 4; i++) {
        c->timer_latch[i] = ioc.timer[i].latch;
    }
    c->leds = keyboard_leds();
}

uint32_t arc_peek32(uint32_t addr)
{
    return arm2_peek32(&arc.cpu, addr);
}

uint8_t arc_peek8(uint32_t addr)
{
    return arm2_peek8(&arc.cpu, addr);
}
