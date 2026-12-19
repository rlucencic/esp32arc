/*
 * The PCF8583 clock and RAM on the IOC's I2C lines (C1 the clock, C0 the
 * data, open drain: either side pulls a line low). Address A0/A1; a write
 * sets the register pointer and stores bytes, a read sends bytes from the
 * pointer, which counts up either way.
 *
 *   00 control  01 1/100 s  02 seconds  03 minutes  04 hours (24 h)
 *   05 year (bits 7-6, 0-3) and date    06 weekday (bits 7-5) and month
 *   07-0F timer and alarm               10-FF RAM: RISC OS's CMOS memory
 *
 * Guest clock policy:
 *   - By default (cold start), the clock follows the host's local wall
 *     clock. If the host clock synchronizes later (e.g. NTP on the board
 *     jumping from 1970 to the current year), CMOS year/century (C0/C1)
 *     are updated while preserving the RISC OS 3 checksum (3F).
 *   - Once the guest writes the PCF8583 clock registers (01-06), the clock
 *     switches to guest-set mode: it advances from that civil date/time by
 *     emulated frames (20 ms each), so it is immune to host NTP jumps,
 *     handles leap years and year rollover cleanly, and persists across
 *     warm resets (arc_reset()). Control bit 7 stops counting while set.
 *   - Reads latch a consistent snapshot of registers 01-06 per I2C
 *     transaction so sequential reads never tear across second/year edges.
 */
#include <string.h>
#include <time.h>
#include "arc_internal.h"

#define DEVICE      0xA0

typedef enum { I2C_IDLE, I2C_ADDR, I2C_REG, I2C_WRITE, I2C_READ } i2c_state_t;

static struct {
    bool scl, sda;                      /* the IOC's side */
    bool slave_sda;                     /* ours: true released */
    i2c_state_t state;
    int bit;
    uint8_t shift;
    bool reading;
    bool acking;                        /* the ninth clock */
    bool nacked;
    uint8_t pointer;
    uint8_t control;
} i2c;

static struct {
    bool guest_set;                     /* guest has written registers 01-06 */
    int64_t guest_epoch;                /* civil seconds since 1970-01-01 00:00:00 */
    uint8_t guest_csec;                 /* centiseconds 0..99 at guest_frames */
    uint32_t guest_frames;              /* arc.frames when guest_epoch was anchored */
    bool frozen;                        /* control bit 7 (stop counting) */
    uint8_t staged[7];                  /* buffered writes to 01-06 */
    uint8_t staged_mask;                /* bit r set if register r (1..6) written */
    uint8_t snap[7];                    /* latched 01-06 for current I2C read */
    bool snap_valid;
    uint16_t host_year_synced;          /* last host year synced into CMOS C0/C1 */
} rtc;

static uint8_t bcd(int v)
{
    if (v < 0) v = 0;
    if (v > 99) v = 99;
    return (uint8_t)(((v / 10) << 4) | (v % 10));
}

static int unbcd(uint8_t b)
{
    return ((b >> 4) & 0x0F) * 10 + (b & 0x0F);
}

/* Exact Gregorian civil-date conversions (days since 1970-01-01) */
static int64_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

static void civil_from_days(int64_t z, int *y, int *m, int *d)
{
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int yr = (int)yoe + (int)(era * 400);
    unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    unsigned mp = (5u * doy + 2u) / 153u;
    *d = (int)(doy - (153u * mp + 2u) / 5u + 1u);
    *m = (int)(mp + (mp < 10u ? 3u : (unsigned)-9));
    *y = yr + (*m <= 2);
}

/* RISC OS 3's checksum (in 3F) of the RAM's other bytes */
static uint8_t checksum(const uint8_t *c)
{
    unsigned sum = 1;
    for (int i = 0x10; i < 0x100; i++) {
        sum += i == 0x3F ? 0 : c[i];
    }
    return (uint8_t)sum;
}

static void set_cmos_year(int year)
{
    if (year < 1900 || year > 2199) {
        return;
    }
    uint8_t *c = arc.cfg.cmos;
    bool valid = c[0x3F] == checksum(c);
    c[0xC0] = (uint8_t)(year % 100);
    c[0xC1] = (uint8_t)(year / 100);
    if (valid) {
        c[0x3F] = checksum(c);
    }
}

static void latch_clock(uint8_t out[7])
{
    out[0] = i2c.control;
    if (rtc.guest_set) {
        uint64_t elapsed_cs = rtc.frozen ? 0 : (uint64_t)(arc.frames - rtc.guest_frames) * 2u;
        uint64_t total_cs = elapsed_cs + rtc.guest_csec;
        int64_t total_s = rtc.guest_epoch + (int64_t)(total_cs / 100u);
        int64_t days = total_s >= 0 ? total_s / 86400 : (total_s - 86399) / 86400;
        int rem = (int)(total_s - days * 86400);
        int y, mon, day;
        civil_from_days(days, &y, &mon, &day);
        int wday = (int)((days + 4) % 7);
        if (wday < 0) wday += 7;
        out[1] = bcd((int)(total_cs % 100u));
        out[2] = bcd(rem % 60);
        out[3] = bcd((rem / 60) % 60);
        out[4] = bcd(rem / 3600);
        out[5] = (uint8_t)(((y & 3) << 6) | bcd(day));
        out[6] = (uint8_t)(((wday & 7) << 5) | bcd(mon));
        return;
    }
    time_t now = time(NULL);
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    int y = tm.tm_year + 1900;
    /* If the host clock jumped by >1 year (e.g. NTP sync after boot on a board
     * that started at 1970), sync CMOS year/century; a +1 year rollover is left
     * for RISC OS to handle through register 05 bits 7-6.
     */
    if (y >= 2000 && (rtc.host_year_synced == 0 || y - (int)rtc.host_year_synced > 1 ||
                      (int)rtc.host_year_synced - y > 1)) {
        set_cmos_year(y);
        rtc.host_year_synced = (uint16_t)y;
    } else if (y == (int)rtc.host_year_synced + 1) {
        rtc.host_year_synced = (uint16_t)y;
    }
    out[1] = 0;
    out[2] = bcd(tm.tm_sec > 59 ? 59 : tm.tm_sec);
    out[3] = bcd(tm.tm_min);
    out[4] = bcd(tm.tm_hour);
    out[5] = (uint8_t)(((y & 3) << 6) | bcd(tm.tm_mday));
    out[6] = (uint8_t)(((tm.tm_wday & 7) << 5) | bcd(tm.tm_mon + 1));
}

static void anchor_guest_now(void)
{
    if (!rtc.guest_set || rtc.frozen) {
        return;
    }
    uint64_t total_cs = (uint64_t)(arc.frames - rtc.guest_frames) * 2u + rtc.guest_csec;
    rtc.guest_epoch += (int64_t)(total_cs / 100u);
    rtc.guest_csec = (uint8_t)(total_cs % 100u);
    rtc.guest_frames = arc.frames;
}

static void commit_staged(void)
{
    if (!rtc.staged_mask) {
        return;
    }
    int csec = unbcd(rtc.staged[1]);
    int sec = unbcd(rtc.staged[2]);
    int min = unbcd(rtc.staged[3]);
    int hour = unbcd(rtc.staged[4] & 0x3F);
    int y2 = (rtc.staged[5] >> 6) & 3;
    int day = unbcd(rtc.staged[5] & 0x3F);
    int mon = unbcd(rtc.staged[6] & 0x1F);
    if (csec > 99) csec = 0;
    if (sec > 59) sec = 59;
    if (min > 59) min = 59;
    if (hour > 23) hour = 23;
    if (mon < 1 || mon > 12) mon = 1;
    if (day < 1 || day > 31) day = 1;

    int cmos_y = (int)arc.cfg.cmos[0xC1] * 100 + (int)arc.cfg.cmos[0xC0];
    if (cmos_y < 1900 || cmos_y > 2199) {
        cmos_y = 2000;
    }
    int y;
    if (((cmos_y + 1) & 3) == y2) {
        y = cmos_y + 1;
    } else if (((cmos_y - 1) & 3) == y2) {
        y = cmos_y - 1;
    } else {
        y = (cmos_y & ~3) | y2;
    }
    rtc.guest_epoch = days_from_civil(y, mon, day) * 86400 + (int64_t)hour * 3600 + min * 60 + sec;
    rtc.guest_csec = (uint8_t)csec;
    rtc.guest_frames = arc.frames;
    rtc.guest_set = true;
    rtc.staged_mask = 0;
    rtc.snap_valid = false;
}

static uint8_t read_register(uint8_t r)
{
    if (r >= 0x10) {
        return arc.cfg.cmos[r];
    }
    if (r == 0x00) {
        return i2c.control;
    }
    if (r < 0x07) {
        if (!rtc.snap_valid) {
            latch_clock(rtc.snap);
            rtc.snap_valid = true;
        }
        return rtc.snap[r];
    }
    return arc.cfg.cmos[r];
}

static void write_register(uint8_t r, uint8_t v)
{
    if (r == 0x00) {
        bool was_frozen = rtc.frozen;
        bool now_frozen = (v & 0x80) != 0;
        if (!was_frozen && now_frozen) {
            anchor_guest_now();
        }
        i2c.control = v;
        rtc.frozen = now_frozen;
        if (was_frozen && !now_frozen) {
            if (rtc.staged_mask) {
                commit_staged();
            } else if (rtc.guest_set) {
                rtc.guest_frames = arc.frames;
            }
        }
        return;
    }
    if (r < 0x07) {
        if (rtc.staged_mask == 0) {
            latch_clock(rtc.staged);
        }
        rtc.staged[r] = v;
        rtc.staged_mask |= (uint8_t)(1u << r);
        return;
    }
    if (arc.cfg.cmos[r] != v) {
        arc.cfg.cmos[r] = v;
        if (r >= 0x10 && arc.cfg.cmos_changed) {
            arc.cfg.cmos_changed();
        }
    }
}

void cmos_init(void)
{
    memset(&rtc, 0, sizeof(rtc));
    if (arc.cfg.cmos_year >= 1900) {
        set_cmos_year(arc.cfg.cmos_year);
        rtc.host_year_synced = arc.cfg.cmos_year;
    }
}

void cmos_reset(void)
{
    if (rtc.staged_mask) {
        commit_staged();
    }
    if (rtc.guest_set && !rtc.frozen) {
        anchor_guest_now();
    }
    memset(&i2c, 0, sizeof(i2c));
    i2c.scl = i2c.sda = i2c.slave_sda = true;
    rtc.frozen = false;
    rtc.snap_valid = false;
    rtc.staged_mask = 0;
}

/* Each OS's own defaults (what R-power-on on Arthur, Delete-power-on on
 * RISC OS sets: the desktop at start, a TV's modes), with two floppy
 * drives (C7 bits 2-0) instead of one, and on the A3020 and A5000 the IDE disc (C7
 * bits 7-6); the year is set at reset
 */
typedef struct {
    uint8_t at, value;
} cmos_byte_t;

static const cmos_byte_t s_arthur[] = {
    { 0x41, 0xFE }, { 0x43, 0xEB }, { 0x45, 0x08 }, { 0x4A, 0x10 }, { 0x4B, 0x60 }, { 0x4C, 0x20 },
    { 0x4D, 0x08 }, { 0x4E, 0x0A }, { 0x4F, 0x2C }, { 0x50, 0x80 }, { 0xC5, 0x01 }, { 0xC6, 0x06 },
    { 0xC7, 0x02 }, { 0xC8, 0xFF }, { 0xCA, 0x08 }, { 0xCB, 0xFF }, { 0xCC, 0xFF }, { 0xCD, 0xFF },
    { 0xD2, 0x02 }, { 0xD3, 0x01 }, { 0xD4, 0xF0 }, { 0xF9, 0x03 }, { 0xFA, 0x01 },
};

static const cmos_byte_t s_riscos2[] = {
    { 0x41, 0xFE }, { 0x43, 0xEB }, { 0x45, 0x08 }, { 0x4A, 0x10 }, { 0x4B, 0x60 }, { 0x4C, 0x20 },
    { 0x4D, 0x08 }, { 0x4E, 0x0A }, { 0x4F, 0x2C }, { 0x50, 0x80 }, { 0x51, 0x02 }, { 0xC4, 0x04 },
    { 0xC5, 0x01 }, { 0xC6, 0x06 }, { 0xC7, 0x02 }, { 0xC8, 0xFF }, { 0xC9, 0x01 }, { 0xCA, 0x08 },
    { 0xCB, 0xFF }, { 0xCC, 0xFF }, { 0xCD, 0xFF }, { 0xD2, 0x02 }, { 0xD3, 0x01 }, { 0xD4, 0xF0 },
    { 0xF9, 0x03 }, { 0xFA, 0x01 },
};

static const cmos_byte_t s_riscos3[] = {
    { 0x12, 0x03 }, { 0x13, 0x14 }, { 0x15, 0x6F }, { 0x16, 0x40 }, { 0x41, 0xFE }, { 0x43, 0xEB },
    { 0x45, 0x08 }, { 0x4A, 0x10 }, { 0x4B, 0x50 }, { 0x4C, 0x20 }, { 0x4D, 0x08 }, { 0x4E, 0x0A },
    { 0x4F, 0x2C }, { 0x50, 0x80 }, { 0x51, 0x02 }, { 0x5C, 0x01 }, { 0xC4, 0x04 }, { 0xC5, 0xFD },
    { 0xC6, 0x08 }, { 0xC7, 0x02 }, { 0xC8, 0xFF }, { 0xC9, 0x01 }, { 0xD4, 0xF0 }, { 0xF9, 0x0A },
    { 0xFA, 0x01 },
};

void arc_cmos_defaults(arc_model_t model, arc_os_t os, uint8_t *cmos)
{
    static const struct {
        const cmos_byte_t *bytes;
        size_t n;
    } tables[] = {
        { s_arthur, sizeof(s_arthur) / sizeof(s_arthur[0]) },
        { s_riscos2, sizeof(s_riscos2) / sizeof(s_riscos2[0]) },
        { s_riscos3, sizeof(s_riscos3) / sizeof(s_riscos3[0]) },
    };
    memset(cmos, 0, ARC_CMOS_SIZE);
    if ((unsigned)os > ARC_OS_RISCOS3) {
        return;
    }
    for (size_t i = 0; i < tables[os].n; i++) {
        cmos[tables[os].bytes[i].at] = tables[os].bytes[i].value;
    }
    if (model == ARC_MODEL_A3020 || model == ARC_MODEL_A5000) {
        cmos[0xC7] |= 0x40;             /* IDEDiscs 1 */
    }
    if (model == ARC_MODEL_A540 && os != ARC_OS_ARTHUR) {
        cmos[0x20] = 0x01;              /* its SCSI card's SCSIFS: SCSIFSdiscs 1 (&23 as *Configure leaves it) */
        cmos[0x23] = 0x2A;
    }
    if (os == ARC_OS_RISCOS3) {
        cmos[0x3F] = checksum(cmos);
    }
}

bool cmos_sda(void)
{
    return i2c.slave_sda;
}

static void rising(bool sda)
{
    if (i2c.state == I2C_IDLE) {
        return;
    }
    if (i2c.acking) {
        if (i2c.state == I2C_READ && sda) {
            i2c.nacked = true;          /* the master wants no more */
        }
        return;
    }
    if (i2c.state != I2C_READ) {
        i2c.shift = (uint8_t)(i2c.shift << 1 | sda);
    }
    i2c.bit++;
}

static void falling(void)
{
    if (i2c.state == I2C_IDLE) {
        return;
    }
    if (i2c.acking) {
        /* the ninth clock is over */
        i2c.acking = false;
        i2c.slave_sda = true;
        i2c.bit = 0;
        i2c.shift = 0;
        if (i2c.state == I2C_READ) {
            if (i2c.nacked) {
                i2c.state = I2C_IDLE;
                return;
            }
            i2c.shift = read_register(i2c.pointer++);
            i2c.slave_sda = (i2c.shift >> 7) & 1;
        }
        return;
    }
    if (i2c.state == I2C_READ) {
        if (i2c.bit < 8) {
            i2c.slave_sda = (i2c.shift >> (7 - i2c.bit)) & 1;
        } else {
            i2c.slave_sda = true;       /* the master's acknowledge */
            i2c.acking = true;
        }
        return;
    }
    if (i2c.bit < 8) {
        return;
    }
    uint8_t b = i2c.shift;
    switch (i2c.state) {
    case I2C_ADDR:
        if ((b & 0xFE) != DEVICE) {
            i2c.state = I2C_IDLE;       /* not us */
            return;
        }
        i2c.reading = b & 1;
        i2c.state = i2c.reading ? I2C_READ : I2C_REG;
        break;
    case I2C_REG:
        i2c.pointer = b;
        i2c.state = I2C_WRITE;
        break;
    case I2C_WRITE:
        write_register(i2c.pointer++, b);
        break;
    default:
        break;
    }
    i2c.slave_sda = false;              /* acknowledge */
    i2c.acking = true;
}

void cmos_lines(bool scl, bool sda)
{
    bool line_before = i2c.sda && i2c.slave_sda;
    bool line = sda && i2c.slave_sda;
    if (i2c.scl && scl) {
        if (line_before && !line) {
            /* start (or a repeated one) */
            if (rtc.staged_mask && !rtc.frozen) {
                commit_staged();
            }
            rtc.snap_valid = false;
            i2c.state = I2C_ADDR;
            i2c.bit = 0;
            i2c.shift = 0;
            i2c.acking = i2c.nacked = false;
            i2c.slave_sda = true;
        } else if (!line_before && line && !(i2c.state == I2C_READ && !i2c.slave_sda)) {
            if (rtc.staged_mask && !rtc.frozen) {
                commit_staged();
            }
            rtc.snap_valid = false;
            i2c.state = I2C_IDLE;       /* stop */
            i2c.slave_sda = true;
        }
    } else if (!i2c.scl && scl) {
        rising(line);
    } else if (i2c.scl && !scl) {
        falling();
    }
    i2c.scl = scl;
    i2c.sda = sda;
}
