/*
 * Acorn RiscPC 600 / 700 (ARM610 / ARM710 + IOMD + VIDC20) machine core.
 * Desktop-only (ARC_RISCPC); not compiled on ESP32 boards.
 */
#ifdef ARC_RISCPC

#include <string.h>
#include "arc_internal.h"
#include "riscpc.h"

/* IOMD IRQA bits */
#define IRQA_PRINTER    0x01u
#define IRQA_RII        0x02u
#define IRQA_FLOPPY_IDX 0x04u
#define IRQA_VSYNC      0x08u
#define IRQA_POR        0x10u
#define IRQA_TIMER0     0x20u
#define IRQA_TIMER1     0x40u
#define IRQA_FORCE      0x80u

static inline uint16_t rgb24_to_565(uint32_t rgb)
{
    uint32_t r = rgb & 0xFFu;
    uint32_t g = (rgb >> 8) & 0xFFu;
    uint32_t b = (rgb >> 16) & 0xFFu;
    return (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

static void update_irqs(riscpc_t *m)
{
    bool irq = ((m->irqa_stat & m->irqa_mask) != 0) ||
               ((m->irqb_stat & m->irqb_mask) != 0) ||
               ((m->dmairq_stat & m->dmairq_mask) != 0);
    bool fiq = (m->fiq_stat & m->fiq_mask) != 0;
    arm32_set_irq(&m->cpu, irq);
    arm32_set_fiq(&m->cpu, fiq);
}

/* IOMD DMA IRQ bits */
#define DMAIRQ_SD0      0x10u

static void sd0_update_irq(riscpc_t *m)
{
    if (m->sd0_st & 0x02u) {
        m->dmairq_stat |= DMAIRQ_SD0;
    } else {
        m->dmairq_stat &= (uint8_t)~DMAIRQ_SD0;
    }
    update_irqs(m);
}

static inline int16_t vidc_log_decode(uint8_t b)
{
    int chord = b >> 5;
    int point = (b & 0x1E) >> 1;
    int v = ((16 + point) << chord) - 16;
    return (int16_t)((b & 1) ? -v * 8 : v * 8);
}

static inline void audio_push_sample(riscpc_t *m, int16_t l, int16_t r)
{
    uint32_t next = (m->audio_head + 1u) & 4095u;
    if (next == m->audio_tail) return;
    m->audio_ring[m->audio_head * 2u] = l;
    m->audio_ring[m->audio_head * 2u + 1u] = r;
    m->audio_head = next;
}

static uint32_t sd0_sample_rate(const riscpc_t *m)
{
    uint32_t sfr = m->vidc_sfr & 0xFFu;
    uint32_t rate;
    if (m->vidc_scr & 0x02u) {
        /* 16-bit linear stereo: SCR bit 0 = 0 external 11.2896 MHz, 1 internal 24 MHz */
        if (!(m->vidc_scr & 0x01u)) {
            rate = 44100u / (sfr + 1u);
        } else {
            rate = sfr >= 3u ? (1000000u / sfr) : 41667u;
        }
    } else {
        /* 8-bit VIDC1a logarithmic sound: 1 MHz / (SFR + 2) bytes/sec */
        rate = 1000000u / (sfr + 2u);
    }
    if (rate < 4000u) rate = 4000u;
    if (rate > 125000u) rate = 125000u;
    return rate;
}

static void sd0_step_ms(riscpc_t *m)
{
    if (!(m->sd0_cr & 0x20u)) {
        return; /* Sound DMA disabled */
    }
    bool is_16bit = (m->vidc_scr & 0x02u) != 0;
    uint32_t rate = sd0_sample_rate(m);
    m->audio_rate = rate;
    uint32_t step_bytes = is_16bit ? 4u : 1u;

    m->audio_in_accum += rate;
    uint32_t in_units = m->audio_in_accum / 1000u;
    m->audio_in_accum %= 1000u;
    if (in_units == 0) in_units = 1u;

    m->audio_out_accum += ARC_AUDIO_HZ;
    uint32_t out_frames = m->audio_out_accum / 1000u;
    m->audio_out_accum %= 1000u;

    uint32_t out_done = 0;
    uint32_t unit_idx = 0;
    static const uint8_t sir_left[8] = { 9, 18, 15, 12, 9, 6, 3, 0 };

    while (unit_idx < in_units) {
        bool use_b = (m->sd0_st & 0x01u) != 0;
        uint32_t cur = use_b ? m->sd0_curb : m->sd0_cura;
        uint32_t raw_end = use_b ? m->sd0_endb : m->sd0_enda;
        uint32_t end = raw_end & 0x1FFFFFF0u;
        bool valid = use_b ? m->sd0_buf_b_valid : m->sd0_buf_a_valid;

        if (!valid) {
            m->sd0_st |= 0x06u; /* INT + OVERRUN */
            sd0_update_irq(m);
            break;
        }

        uint32_t end_excl = end + 16u;
        if (m->sd0_pos < cur || m->sd0_pos > end_excl) {
            m->sd0_pos = cur;
        }

        uint32_t avail_units = (end_excl > m->sd0_pos) ? ((end_excl - m->sd0_pos) / step_bytes) : 0;
        uint32_t take_units = in_units - unit_idx;
        if (take_units > avail_units) take_units = avail_units;

        if (m->cfg.ram && m->sd0_pos >= 0x10000000u &&
            (m->sd0_pos - 0x10000000u) + take_units * step_bytes <= m->cfg.ram_size) {
            const uint8_t *src = m->cfg.ram + (m->sd0_pos - 0x10000000u);
            for (uint32_t i = 0; i < take_units; i++) {
                if (is_16bit) {
                    uint32_t off = i * 4u;
                    m->audio_last_l = (int16_t)(src[off] | ((uint16_t)src[off + 1u] << 8));
                    m->audio_last_r = (int16_t)(src[off + 2u] | ((uint16_t)src[off + 3u] << 8));
                } else {
                    int16_t s = vidc_log_decode(src[i]);
                    int l = sir_left[m->vidc_sir[m->sd0_ch] & 7u];
                    m->audio_last_l = (int16_t)((s * l) / 18);
                    m->audio_last_r = (int16_t)((s * (18 - l)) / 18);
                    m->sd0_ch = (uint8_t)((m->sd0_ch + 1u) & 7u);
                }
                unit_idx++;
                uint32_t target_out = (unit_idx * out_frames) / in_units;
                while (out_done < target_out) {
                    audio_push_sample(m, m->audio_last_l, m->audio_last_r);
                    out_done++;
                }
            }
        } else {
            unit_idx += take_units;
        }
        m->sd0_pos += take_units * step_bytes;

        if (m->sd0_pos >= end_excl) {
            if (use_b) {
                m->sd0_buf_b_valid = false;
                m->sd0_st &= (uint8_t)~0x01u;
                m->sd0_pos = m->sd0_cura;
            } else {
                m->sd0_buf_a_valid = false;
                m->sd0_st |= 0x01u;
                m->sd0_pos = m->sd0_curb;
            }
            if (raw_end & 0x40000000u) {
                m->sd0_cr &= ~0x20u; /* Last buffer: stop DMA */
            }
            m->sd0_st |= 0x02u;
            sd0_update_irq(m);
            if (raw_end & 0x40000000u) break;
        }
    }
    while (out_done < out_frames) {
        audio_push_sample(m, m->audio_last_l, m->audio_last_r);
        out_done++;
    }
}

/* IOMD IRQB bits */
#define IRQB_KBD_TX     0x40u
#define IRQB_KBD_RX     0x80u

static void kbd_pump(riscpc_t *m)
{
    if (!(m->irqb_stat & IRQB_KBD_RX) && m->kbd_q_tail != m->kbd_q_head) {
        m->kbd_rx = m->kbd_q[m->kbd_q_tail];
        m->kbd_q_tail = (uint8_t)((m->kbd_q_tail + 1u) & 31u);
        m->irqb_stat |= IRQB_KBD_RX;
        update_irqs(m);
    }
}

static void kbd_push(riscpc_t *m, uint8_t b)
{
    uint8_t next = (uint8_t)((m->kbd_q_head + 1u) & 31u);
    if (next != m->kbd_q_tail) {
        m->kbd_q[m->kbd_q_head] = b;
        m->kbd_q_head = next;
    }
}

static void kbd_host_write(riscpc_t *m, uint8_t v)
{
    m->kbd_tx = v;
    if (m->kbd_cmd_expect) {
        m->kbd_cmd_expect = 0;
        kbd_push(m, 0xFAu); /* ACK */
        return;
    }
    switch (v) {
    case 0xFFu: /* Reset */
        kbd_push(m, 0xFAu);
        kbd_push(m, 0xAAu);
        break;
    case 0xF2u: /* Read ID (MF2 AT keyboard) */
        kbd_push(m, 0xFAu);
        kbd_push(m, 0xABu);
        kbd_push(m, 0x83u);
        break;
    case 0xEEu: /* Echo */
        kbd_push(m, 0xEEu);
        break;
    case 0xEDu: /* Set LEDs */
    case 0xF0u: /* Set scancode set */
    case 0xF3u: /* Set typematic rate */
        m->kbd_cmd_expect = 1;
        kbd_push(m, 0xFAu);
        break;
    default:
        kbd_push(m, 0xFAu);
        break;
    }
}

/* ---- PCF8583 I2C CMOS/RTC ---- */

enum { I2C_IDLE, I2C_DEV, I2C_ADDR, I2C_WRITE, I2C_READ };

static void i2c_write(riscpc_t *m, bool scl, bool sda)
{
    bool old_scl = m->i2c_scl, old_sda = m->i2c_sda;
    m->i2c_scl = scl;
    m->i2c_sda = sda;

    if (old_scl && scl) {
        if (old_sda && !sda) {
            /* START */
            m->i2c_state = I2C_DEV;
            m->i2c_bit = 0;
            m->i2c_byte = 0;
            m->i2c_sda_out = true;
            return;
        }
        if (!old_sda && sda) {
            /* STOP */
            m->i2c_state = I2C_IDLE;
            m->i2c_sda_out = true;
            return;
        }
    }

    if (!old_scl && scl && m->i2c_state != I2C_IDLE) {
        /* Rising edge of SCL */
        if (m->i2c_state == I2C_READ) {
            if (m->i2c_bit == 8) {
                /* Master ACK/NACK */
                if (!sda) {
                    m->i2c_addr++;
                    m->i2c_byte = m->cfg.cmos ? m->cfg.cmos[m->i2c_addr] : 0;
                    m->i2c_bit = 0;
                } else {
                    m->i2c_state = I2C_IDLE;
                }
            } else {
                m->i2c_bit++;
            }
        } else {
            if (m->i2c_bit < 8) {
                m->i2c_byte = (uint8_t)((m->i2c_byte << 1) | (sda ? 1 : 0));
                m->i2c_bit++;
            } else {
                /* ACK cycle done */
                m->i2c_bit = 0;
                if (m->i2c_state == I2C_DEV) {
                    if ((m->i2c_byte & 0xFEu) == 0xA0u) {
                        m->i2c_read = (m->i2c_byte & 1u) != 0;
                        if (m->i2c_read) {
                            m->i2c_state = I2C_READ;
                            m->i2c_byte = m->cfg.cmos ? m->cfg.cmos[m->i2c_addr] : 0;
                        } else {
                            m->i2c_state = I2C_ADDR;
                        }
                    } else {
                        m->i2c_state = I2C_IDLE;
                    }
                } else if (m->i2c_state == I2C_ADDR) {
                    m->i2c_addr = m->i2c_byte;
                    m->i2c_state = I2C_WRITE;
                } else if (m->i2c_state == I2C_WRITE) {
                    if (m->cfg.cmos) {
                        m->cfg.cmos[m->i2c_addr++] = m->i2c_byte;
                        if (m->cfg.cmos_changed) m->cfg.cmos_changed();
                    }
                }
                m->i2c_byte = 0;
            }
        }
    } else if (old_scl && !scl && m->i2c_state != I2C_IDLE) {
        /* Falling edge of SCL: drive SDA for ACK or READ data */
        if (m->i2c_state == I2C_READ) {
            if (m->i2c_bit < 8) {
                m->i2c_sda_out = ((m->i2c_byte >> (7 - m->i2c_bit)) & 1u) != 0;
            } else {
                m->i2c_sda_out = true;
            }
        } else {
            m->i2c_sda_out = (m->i2c_bit != 8);
        }
    }
}

/* ---- VIDC20 ---- */

static void vidc20_recalc(riscpc_t *m)
{
    int hdsr = m->h_reg[3];
    int hder = m->h_reg[4];
    int vdsr = m->v_reg[3];
    int vder = m->v_reg[4];
    int w = hder > hdsr ? (hder - hdsr) : 0;
    int h = vder > vdsr ? (vder - vdsr) : 0;
    int depth_code = (int)((m->vidc_ctrl >> 5) & 7u);
    static const int bpps[8] = { 1, 2, 4, 8, 16, 16, 32, 32 };
    int bpp = bpps[depth_code];
    if (w >= 160 && w <= RISCPC_MAX_W && h >= 120 && h <= RISCPC_MAX_H) {
        if (w != m->width || h != m->height || bpp != m->bpp) {
            m->width = w;
            m->height = h;
            m->bpp = bpp;
            m->sig++;
        }
    }
}

static void vidc20_write(riscpc_t *m, uint32_t v)
{
    uint32_t reg = v >> 24;
    if (reg < 0x10u) {
        /* Palette data */
        m->pal[m->pal_idx] = v & 0x00FFFFFFu;
        m->pal565[m->pal_idx] = rgb24_to_565(v);
        m->pal_idx++;
        m->sig++;
    } else if (reg < 0x20u) {
        m->pal_idx = (uint8_t)(v & 0xFFu);
    } else if (reg == 0x40u) {
        m->border_rgb = v & 0x00FFFFFFu;
    } else if (reg >= 0x50u && reg < 0x80u) {
        m->cur_pal[(reg >> 4) - 4] = v & 0x00FFFFFFu;
        m->sig++;
    } else if (reg >= 0x80u && reg < 0x90u) {
        m->h_reg[reg & 0x0Fu] = (uint16_t)(v & 0x3FFFu);
        if ((reg & 0x0Fu) == 6) m->sig++;
        vidc20_recalc(m);
    } else if (reg >= 0x90u && reg < 0xA0u) {
        m->v_reg[reg & 0x0Fu] = (uint16_t)(v & 0x1FFFu);
        if ((reg & 0x0Fu) == 6 || (reg & 0x0Fu) == 7) m->sig++;
        vidc20_recalc(m);
    } else if (reg >= 0xA0u && reg < 0xA8u) {
        m->vidc_sir[reg & 7u] = (uint8_t)(v & 7u);
    } else if (reg == 0xB0u) {
        m->vidc_sfr = v & 0xFFFFu;
    } else if (reg == 0xB1u) {
        m->vidc_scr = v & 0xFFFFu;
    } else if (reg == 0xC0u) {
        m->vidc_ext = v & 0xFFFFFFu;
    } else if (reg == 0xD0u) {
        m->vidc_fsyn = v & 0xFFFFu;
    } else if (reg == 0xE0u) {
        m->vidc_ctrl = v & 0xFFFFFFu;
        vidc20_recalc(m);
    }
}

/* ---- IOMD Registers (0x03200000) ---- */

static inline uint32_t kbd_odd_parity(uint8_t b)
{
    uint8_t x = (uint8_t)(b ^ (b >> 4));
    x ^= (uint8_t)(x >> 2);
    x ^= (uint8_t)(x >> 1);
    return (x & 1u) ? 0u : 0x04u;
}

static uint32_t iomd_read(riscpc_t *m, uint32_t off)
{
    switch (off & 0x1FCu) {
    case 0x000: return (m->io_ctrl & 0xFCu) | (m->i2c_scl ? 2u : 0u) | ((m->i2c_sda && m->i2c_sda_out) ? 1u : 0u);
    case 0x004: {
        uint8_t b = m->kbd_rx;
        m->irqb_stat &= (uint8_t)~IRQB_KBD_RX;
        update_irqs(m);
        return b;
    }
    case 0x008: return 0x80u | (m->kbd_ctrl & 0x08u) | kbd_odd_parity(m->kbd_rx) | 0x03u | ((m->irqb_stat & IRQB_KBD_RX) ? 0x20u : 0u);
    case 0x00C: return 0x70u & ~(uint32_t)((m->mouse_btn & 1u ? 0x40u : 0u) |
                                           (m->mouse_btn & 2u ? 0x20u : 0u) |
                                           (m->mouse_btn & 4u ? 0x10u : 0u)); /* Mouse buttons (active low) */
    case 0x010: return m->irqa_stat;
    case 0x014: return m->irqa_stat & m->irqa_mask;
    case 0x018: return m->irqa_mask;
    case 0x020: return m->irqb_stat;
    case 0x024: return m->irqb_stat & m->irqb_mask;
    case 0x028: return m->irqb_mask;
    case 0x030: return m->fiq_stat;
    case 0x034: return m->fiq_stat & m->fiq_mask;
    case 0x038: return m->fiq_mask;
    case 0x040: return m->t0_read & 0xFFu;
    case 0x044: return (m->t0_read >> 8) & 0xFFu;
    case 0x050: return m->t1_read & 0xFFu;
    case 0x054: return (m->t1_read >> 8) & 0xFFu;
    case 0x080: return m->romcr0;
    case 0x084: return m->romcr1;
    case 0x088: return m->dramcr;
    case 0x08C: return m->vrefcr;
    case 0x094: return m->id_lo;            /* 0xE7 */
    case 0x098: return m->id_hi;            /* 0xD4 */
    case 0x09C: return m->version;          /* 0x00 */
    case 0x0A0: return m->mouse_x;
    case 0x0A4: return m->mouse_y;
    case 0x0A8: return m->dmairq_stat;
    case 0x0AC: return m->dmairq_stat & m->dmairq_mask;
    case 0x0B0: return m->dmairq_mask;
    case 0x1D0: return m->vid_cur;
    case 0x1D4: return m->vid_end;
    case 0x1D8: return m->vid_start;
    case 0x1DC: return m->vid_init;
    case 0x1E0: return m->vid_cr;
    case 0x1C0: return m->cur_init;
    case 0x180: return m->sd0_cura;
    case 0x184: return m->sd0_enda;
    case 0x188: return m->sd0_curb;
    case 0x18C: return m->sd0_endb;
    case 0x190: return m->sd0_cr;
    case 0x194: return m->sd0_st;
    default:    return 0;
    }
}

static inline uint64_t now_ticks(const riscpc_t *m)
{
    int ran = m->slice_cycles - m->cpu.left;
    return m->cpu.ticks + (uint64_t)(ran > 0 ? ran : 0);
}

static uint16_t timer_current(const riscpc_t *m, uint16_t latch, uint64_t base_tick)
{
    uint32_t period = (uint32_t)latch + 1u;
    uint64_t elapsed = (now_ticks(m) - base_tick) / 15u; /* 30 MHz / 2 MHz = 15 */
    uint32_t rem = (uint32_t)(elapsed % period);
    return (uint16_t)(latch - rem);
}

static void iomd_write(riscpc_t *m, uint32_t off, uint32_t v)
{
    switch (off & 0x1FCu) {
    case 0x000:
        m->io_ctrl = (uint8_t)v;
        i2c_write(m, (v & 2u) != 0, (v & 1u) != 0);
        break;
    case 0x004: kbd_host_write(m, (uint8_t)v); break;
    case 0x008: m->kbd_ctrl = (uint8_t)v; m->irqb_stat |= IRQB_KBD_TX; update_irqs(m); break;
    case 0x014: m->irqa_stat &= (uint8_t)~v; update_irqs(m); break;
    case 0x018: m->irqa_mask = (uint8_t)v; update_irqs(m); break;
    case 0x028: m->irqb_mask = (uint8_t)v; update_irqs(m); break;
    case 0x038: m->fiq_mask = (uint8_t)v; update_irqs(m); break;
    case 0x040: m->t0_latch = (uint16_t)((m->t0_latch & 0xFF00u) | (v & 0xFFu)); break;
    case 0x044: m->t0_latch = (uint16_t)((m->t0_latch & 0x00FFu) | ((v & 0xFFu) << 8)); break;
    case 0x048: m->t0_count = m->t0_latch; m->t0_base_tick = now_ticks(m); break;
    case 0x04C: m->t0_read = timer_current(m, m->t0_latch, m->t0_base_tick); break;
    case 0x050: m->t1_latch = (uint16_t)((m->t1_latch & 0xFF00u) | (v & 0xFFu)); break;
    case 0x054: m->t1_latch = (uint16_t)((m->t1_latch & 0x00FFu) | ((v & 0xFFu) << 8)); break;
    case 0x058: m->t1_count = m->t1_latch; m->t1_base_tick = now_ticks(m); break;
    case 0x05C: m->t1_read = timer_current(m, m->t1_latch, m->t1_base_tick); break;
    case 0x080: m->romcr0 = (uint8_t)v; break;
    case 0x084: m->romcr1 = (uint8_t)v; break;
    case 0x088: m->dramcr = (uint8_t)v; break;
    case 0x08C: m->vrefcr = (uint8_t)v; break;
    case 0x0B0: m->dmairq_mask = (uint8_t)v; update_irqs(m); break;
    case 0x1D0: m->vid_cur = v & 0x1FFFFFFCu; break;
    case 0x1D4: m->vid_end = v & 0x1FFFFFFCu; break;
    case 0x1D8: m->vid_start = v & 0x1FFFFFFCu; break;
    case 0x1DC: m->vid_init = v & 0x1FFFFFFCu; m->sig++; break;
    case 0x1E0: m->vid_cr = v; break;
    case 0x1C0: m->cur_init = v & 0x1FFFFFFCu; break;
    case 0x180: m->sd0_cura = v & 0x1FFFFFF0u; break;
    case 0x184: {
        bool was_valid = m->sd0_buf_a_valid;
        m->sd0_enda = v;
        m->sd0_buf_a_valid = true;
        if (!(m->sd0_st & 0x01u) && !was_valid) {
            m->sd0_pos = m->sd0_cura;
        }
        m->sd0_st &= (uint8_t)~0x06u; /* clear INT & OVERRUN */
        sd0_update_irq(m);
        break;
    }
    case 0x188: m->sd0_curb = v & 0x1FFFFFF0u; break;
    case 0x18C: {
        bool was_valid = m->sd0_buf_b_valid;
        m->sd0_endb = v;
        m->sd0_buf_b_valid = true;
        if ((m->sd0_st & 0x01u) && !was_valid) {
            m->sd0_pos = m->sd0_curb;
        }
        m->sd0_st &= (uint8_t)~0x06u;
        sd0_update_irq(m);
        break;
    }
    case 0x190:
        m->sd0_cr = v;
        if (v & 0x80u) {
            /* IOMD SD0CR bit 7 = CLEAR (reset channel to buffer A) */
            m->sd0_st = 0;
            m->sd0_buf_a_valid = m->sd0_buf_b_valid = false;
            m->sd0_pos = 0;
            sd0_update_irq(m);
        }
        break;
    default: break;
    }
}

/* ---- Physical Memory Bus ---- */

static inline uint32_t le32_get(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void le32_put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void sync_superio_irqs(riscpc_t *m)
{
    if (ioc.irqa & IRQA_FLOPPY_IDX) {
        ioc.irqa &= (uint8_t)~IRQA_FLOPPY_IDX;
        m->irqa_stat |= IRQA_FLOPPY_IDX;
    }
    /* On IOMD, IDE HDD is IRQB bit 1 (0x02, IRQ 9) instead of IOC's bit 3 (0x08) */
    uint8_t mapped = 0;
    if (ioc.irqb & IRQB_HDD)     mapped |= 0x02u;
    if (ioc.irqb & IRQB_SERIAL)  mapped |= 0x04u;
    if (ioc.irqb & IRQB_DISCCHG) mapped |= 0x10u;
    m->irqb_stat = (uint8_t)((m->irqb_stat & ~0x16u) | mapped);
    m->fiq_stat = (uint8_t)((m->fiq_stat & ~FIQ_FDRQ) | (ioc.fiq & FIQ_FDRQ));
    update_irqs(m);
}

static void sync_superio(riscpc_t *m)
{
    arc.cpu.ticks = now_ticks(m);
    if (c711_next_event() <= arc.cpu.ticks) c711_event();
    if (ide_next_event() <= arc.cpu.ticks) ide_event();
    sync_superio_irqs(m);
}

static uint32_t phys_read32(void *ctx, uint32_t pa)
{
    riscpc_t *m = ctx;
    if (pa < 0x00400000u && m->cfg.rom && m->cfg.rom_size) {
        return le32_get(m->cfg.rom + (pa & (m->cfg.rom_size - 1u)));
    }
    if (pa < 0x01000000u) {
        return 0; /* Empty ROM bank 1 (no factory POST diagnostic link) */
    }
    if (pa >= 0x02000000u && pa < 0x02000000u + m->cfg.vram_size && m->cfg.vram) {
        return le32_get(m->cfg.vram + (pa - 0x02000000u));
    }
    if (pa >= 0x10000000u && pa < 0x10000000u + m->cfg.ram_size && m->cfg.ram) {
        return le32_get(m->cfg.ram + (pa - 0x10000000u));
    }
    if (pa >= 0x03010000u && pa < 0x0302C000u) {
        arc.cpu.ticks = now_ticks(m);
        uint32_t v = c711_read(pa, false);
        sync_superio_irqs(m);
        return v;
    }
    if (pa >= 0x03200000u && pa < 0x03200200u) {
        return iomd_read(m, pa - 0x03200000u);
    }
    return 0xFFFFFFFFu;
}

static uint8_t phys_read8(void *ctx, uint32_t pa)
{
    riscpc_t *m = ctx;
    if (pa < 0x00400000u && m->cfg.rom && m->cfg.rom_size) {
        return m->cfg.rom[pa & (m->cfg.rom_size - 1u)];
    }
    if (pa < 0x01000000u) {
        return 0;
    }
    if (pa >= 0x02000000u && pa < 0x02000000u + m->cfg.vram_size && m->cfg.vram) {
        return m->cfg.vram[pa - 0x02000000u];
    }
    if (pa >= 0x10000000u && pa < 0x10000000u + m->cfg.ram_size && m->cfg.ram) {
        return m->cfg.ram[pa - 0x10000000u];
    }
    if (pa >= 0x03010000u && pa < 0x0302C000u) {
        arc.cpu.ticks = now_ticks(m);
        uint8_t v = (uint8_t)c711_read(pa, true);
        sync_superio_irqs(m);
        return v;
    }
    if (pa >= 0x03200000u && pa < 0x03200200u) {
        return (uint8_t)iomd_read(m, pa - 0x03200000u);
    }
    return 0xFFu;
}

static void phys_write32(void *ctx, uint32_t pa, uint32_t v)
{
    riscpc_t *m = ctx;
    if (pa >= 0x10000000u && pa < 0x10000000u + m->cfg.ram_size && m->cfg.ram) {
        le32_put(m->cfg.ram + (pa - 0x10000000u), v);
        return;
    }
    if (pa >= 0x02000000u && pa < 0x02000000u + m->cfg.vram_size && m->cfg.vram) {
        le32_put(m->cfg.vram + (pa - 0x02000000u), v);
        m->video_dirty = true;
        return;
    }
    if (pa >= 0x03010000u && pa < 0x0302C000u) {
        arc.cpu.ticks = now_ticks(m);
        c711_write(pa, v, false);
        sync_superio_irqs(m);
        return;
    }
    if (pa >= 0x03200000u && pa < 0x03200200u) {
        iomd_write(m, pa - 0x03200000u, v);
        return;
    }
    if (pa >= 0x03400000u && pa < 0x03600000u) {
        vidc20_write(m, v);
        return;
    }
}

static void phys_write8(void *ctx, uint32_t pa, uint8_t v)
{
    riscpc_t *m = ctx;
    if (pa >= 0x10000000u && pa < 0x10000000u + m->cfg.ram_size && m->cfg.ram) {
        m->cfg.ram[pa - 0x10000000u] = v;
        return;
    }
    if (pa >= 0x02000000u && pa < 0x02000000u + m->cfg.vram_size && m->cfg.vram) {
        m->cfg.vram[pa - 0x02000000u] = v;
        m->video_dirty = true;
        return;
    }
    if (pa >= 0x03010000u && pa < 0x0302C000u) {
        arc.cpu.ticks = now_ticks(m);
        c711_write(pa, v, true);
        sync_superio_irqs(m);
        return;
    }
    if (pa >= 0x03200000u && pa < 0x03200200u) {
        iomd_write(m, pa - 0x03200000u, v);
        return;
    }
}

static uint8_t *phys_fast_page(void *ctx, uint32_t pa, bool write)
{
    riscpc_t *m = ctx;
    if (pa >= 0x10000000u && pa + 4096u <= 0x10000000u + m->cfg.ram_size && m->cfg.ram) {
        return m->cfg.ram + (pa - 0x10000000u);
    }
    if (pa >= 0x02000000u && pa + 4096u <= 0x02000000u + m->cfg.vram_size && m->cfg.vram) {
        if (write) m->video_dirty = true;
        return m->cfg.vram + (pa - 0x02000000u);
    }
    if (!write && pa < 0x00400000u && m->cfg.rom && m->cfg.rom_size) {
        return (uint8_t *)m->cfg.rom + (pa & (m->cfg.rom_size - 1u));
    }
    return NULL;
}

/* ---- Lifecycle ---- */

void riscpc_init(riscpc_t *m, const riscpc_config_t *cfg)
{
    memset(m, 0, sizeof(*m));
    m->cfg = *cfg;
    arm32_bus_t bus = {
        .read32 = phys_read32,
        .read8 = phys_read8,
        .write32 = phys_write32,
        .write8 = phys_write8,
        .fast_page = phys_fast_page,
        .coprocessor = NULL,
        .ctx = m,
    };
    arm32_init(&m->cpu, cfg->cpu_id ? cfg->cpu_id : ARM32_ID_ARM610, &bus);
    riscpc_reset(m);
}

void riscpc_reset(riscpc_t *m)
{
    if (m->cfg.ram && m->cfg.ram_size) memset(m->cfg.ram, 0, m->cfg.ram_size);
    if (m->cfg.vram && m->cfg.vram_size) memset(m->cfg.vram, 0, m->cfg.vram_size);
    m->id_lo = 0xE7u;
    m->id_hi = 0xD4u;
    m->version = 0x00u;
    m->irqa_stat = 0;               /* Clear POR so RISC OS skips hardware factory POST */
    m->irqa_mask = 0;
    m->irqb_stat = IRQB_KBD_TX;
    m->irqb_mask = 0;
    m->kbd_q_head = m->kbd_q_tail = 0;
    m->kbd_cmd_expect = 0;
    m->fiq_stat = 0;
    m->fiq_mask = 0;
    m->dmairq_stat = 0;
    m->dmairq_mask = 0;
    m->sd0_cr = m->sd0_st = 0;
    m->sd0_buf_a_valid = m->sd0_buf_b_valid = false;
    m->sd0_pos = 0;
    m->audio_head = m->audio_tail = 0;
    m->audio_rate = 44100u;
    m->audio_in_accum = m->audio_out_accum = 0;
    m->audio_last_l = m->audio_last_r = 0;
    m->sd0_ch = 0;
    for (int i = 0; i < 8; i++) m->vidc_sir[i] = 4;
    m->i2c_scl = m->i2c_sda = m->i2c_sda_out = true;
    m->i2c_state = I2C_IDLE;
    m->width = 640;
    m->height = 480;
    m->bpp = 8;
    m->sig = 1;
    m->frames = 0;
    /* Bridge SMC FDC37C665GT (c711.c + ide.c) for floppy & IDE drives */
    arc.cfg.model = ARC_MODEL_A5000;
    arc.tick_mhz = 30;
    arc.cpu.ticks = 0;
    ioc.irqa = ioc.irqb = ioc.fiq = 0;
    c711_reset();
    c711_set_smc665();
    ide_reset();
    arm32_reset(&m->cpu);
    update_irqs(m);
}

void riscpc_run_frame(riscpc_t *m)
{
    /* 30 MHz ARM610 @ 50 Hz = 600,000 cycles/frame, split into 20 x 1 ms slices */
    for (int s = 0; s < 20; s++) {
        int rem = 30000;
        while (rem > 0) {
            uint64_t now = m->cpu.ticks;
            uint64_t ev = c711_next_event();
            uint64_t iev = ide_next_event();
            if (iev < ev) ev = iev;
            int chunk = rem;
            if (ev < now + (uint64_t)chunk) {
                chunk = (ev > now) ? (int)(ev - now) : 64;
                if (chunk < 64) chunk = 64;
                if (chunk > rem) chunk = rem;
            }
            m->slice_cycles = chunk;
            arm32_run(&m->cpu, chunk);
            m->slice_cycles = 0;
            rem -= chunk;
            if (c711_next_event() <= m->cpu.ticks || ide_next_event() <= m->cpu.ticks) {
                sync_superio(m);
            }
        }
        /* 2 MHz Timer 0: 2000 ticks per 1 ms slice */
        if (m->t0_latch > 0) {
            if (m->t0_count <= 2000u) {
                m->t0_count = m->t0_latch;
                m->irqa_stat |= IRQA_TIMER0;
                update_irqs(m);
            } else {
                m->t0_count -= 2000u;
            }
        }
        sd0_step_ms(m);
        kbd_pump(m);
        sync_superio(m);
    }
    m->irqa_stat |= IRQA_VSYNC;
    update_irqs(m);
    if (m->video_dirty || (m->frames & 3u) == 0) {
        m->video_dirty = false;
        m->sig++;
    }
    m->frames++;
}

uint32_t riscpc_screen_signature(const riscpc_t *m)
{
    return m->sig;
}

void riscpc_screen_mode(const riscpc_t *m, int *w, int *h, int *bpp)
{
    if (w) *w = m->width;
    if (h) *h = m->height;
    if (bpp) *bpp = m->bpp;
}

void riscpc_cmos_defaults(uint8_t cmos[RISCPC_CMOS_SIZE])
{
    static const struct { uint8_t at, value; } s_def[] = {
        { 0x12, 0x03 }, { 0x13, 0x14 }, { 0x15, 0x6F }, { 0x16, 0x40 },
        { 0x41, 0xFE }, { 0x43, 0xEB }, { 0x45, 0x08 }, { 0x4A, 0x10 },
        { 0x4B, 0x50 }, { 0x4C, 0x20 }, { 0x4D, 0x08 }, { 0x4E, 0x0A },
        { 0x4F, 0x2C }, { 0x50, 0x80 }, { 0x51, 0x02 }, { 0x5C, 0x01 },
        { 0xC0, 26   }, { 0xC1, 20   }, { 0xC4, 0x04 }, { 0xC5, 0xFD },
        { 0xC6, 0x08 }, { 0xC7, 0x41 }, { 0xC8, 0xFF }, { 0xC9, 0x01 },
        { 0xD4, 0xF0 }, { 0xF9, 0x0A }, { 0xFA, 0x01 },
    };
    memset(cmos, 0, RISCPC_CMOS_SIZE);
    for (size_t i = 0; i < sizeof(s_def) / sizeof(s_def[0]); i++) {
        cmos[s_def[i].at] = s_def[i].value;
    }
    /* RISC OS 3 checksum at byte 0x3F: 1 + sum of 0x10..0xFF excluding 0x3F */
    unsigned sum = 1;
    for (int i = 0x10; i < 0x100; i++) {
        if (i != 0x3F) sum += cmos[i];
    }
    cmos[0x3F] = (uint8_t)sum;
}

void riscpc_ps2_key(riscpc_t *m, uint8_t scancode, bool extended, bool pressed)
{
    if (extended) kbd_push(m, 0xE0u);
    if (!pressed) kbd_push(m, 0xF0u);
    kbd_push(m, scancode);
}

void riscpc_mouse(riscpc_t *m, int dx, int dy, uint8_t buttons)
{
    m->mouse_x = (uint8_t)(m->mouse_x + dx);
    m->mouse_y = (uint8_t)(m->mouse_y - dy);
    m->mouse_btn = buttons;
}

int riscpc_audio_read(riscpc_t *m, int16_t *dst, int max_frames)
{
    int n = 0;
    while (n < max_frames && m->audio_tail != m->audio_head) {
        dst[n * 2] = m->audio_ring[m->audio_tail * 2u];
        dst[n * 2 + 1] = m->audio_ring[m->audio_tail * 2u + 1u];
        m->audio_tail = (m->audio_tail + 1u) & 4095u;
        n++;
    }
    return n;
}

uint32_t riscpc_audio_rate(const riscpc_t *m)
{
    return m->audio_rate ? m->audio_rate : 44100u;
}

void riscpc_render_line_rgb565(const riscpc_t *m, int y, uint16_t *dst)
{
    int w = m->width;
    if (y < 0 || y >= m->height || w <= 0) return;

    uint32_t base = m->vid_init;
    const uint8_t *mem = NULL;
    uint32_t mem_size = 0;
    if (base >= 0x02000000u && base < 0x02000000u + m->cfg.vram_size && m->cfg.vram) {
        mem = m->cfg.vram;
        mem_size = m->cfg.vram_size;
        base -= 0x02000000u;
    } else if (base >= 0x10000000u && base < 0x10000000u + m->cfg.ram_size && m->cfg.ram) {
        mem = m->cfg.ram;
        mem_size = m->cfg.ram_size;
        base -= 0x10000000u;
    }
    if (!mem) {
        memset(dst, 0, (size_t)w * sizeof(uint16_t));
        return;
    }

    uint32_t stride = (uint32_t)w * (uint32_t)m->bpp / 8u;
    uint32_t row = base + (uint32_t)y * stride;
    uint32_t mem_origin = (mem == m->cfg.vram) ? 0x02000000u : 0x10000000u;
    if (m->vid_end > m->vid_start && m->vid_start >= mem_origin && m->vid_end < mem_origin + mem_size) {
        uint32_t vstart = m->vid_start - mem_origin;
        /* IOMD VEND is programmed to end_of_buffer - 2048 (VRAM SAM) or - 16 (DRAM) */
        uint32_t vend = (m->vid_end - mem_origin) + ((mem == m->cfg.vram) ? 2048u : 16u);
        uint32_t vsize = vend - vstart;
        if (vsize >= stride && row >= vend) {
            row = vstart + ((row - vend) % vsize);
        }
    }
    if (row + stride > mem_size) {
        memset(dst, 0, (size_t)w * sizeof(uint16_t));
        return;
    }

    const uint8_t *p = mem + row;
    switch (m->bpp) {
    case 1:
        for (int x = 0; x < w; x++) dst[x] = m->pal565[(p[x >> 3] >> (x & 7)) & 1u];
        break;
    case 2:
        for (int x = 0; x < w; x++) dst[x] = m->pal565[(p[x >> 2] >> ((x & 3) * 2)) & 3u];
        break;
    case 4:
        for (int x = 0; x < w; x++) dst[x] = m->pal565[(p[x >> 1] >> ((x & 1) * 4)) & 15u];
        break;
    case 8:
        for (int x = 0; x < w; x++) dst[x] = m->pal565[p[x]];
        break;
    case 16:
        for (int x = 0; x < w; x++) {
            uint16_t v = (uint16_t)(p[x * 2] | ((uint16_t)p[x * 2 + 1] << 8));
            uint32_t r = (v & 0x1Fu) << 3;
            uint32_t g = ((v >> 5) & 0x1Fu) << 3;
            uint32_t b = ((v >> 10) & 0x1Fu) << 3;
            dst[x] = (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
        }
        break;
    case 32:
        for (int x = 0; x < w; x++) dst[x] = rgb24_to_565(le32_get(p + x * 4));
        break;
    default:
        memset(dst, 0, (size_t)w * sizeof(uint16_t));
        break;
    }

    /* VIDC20 32-pixel-wide 2bpp hardware pointer overlay (HCSR, VCSR..VCER, cur_init) */
    int cy0 = (int)m->v_reg[6] - (int)m->v_reg[3];
    int cy1 = (int)m->v_reg[7] - (int)m->v_reg[3];
    if (y >= cy0 && y < cy1 && m->cur_init) {
        int cx = (int)m->h_reg[6] - (int)m->h_reg[3] - 6;
        uint32_t cbase = m->cur_init;
        const uint8_t *cmem = NULL;
        uint32_t csize = 0;
        if (cbase >= 0x02000000u && cbase < 0x02000000u + m->cfg.vram_size && m->cfg.vram) {
            cmem = m->cfg.vram; csize = m->cfg.vram_size; cbase -= 0x02000000u;
        } else if (cbase >= 0x10000000u && cbase < 0x10000000u + m->cfg.ram_size && m->cfg.ram) {
            cmem = m->cfg.ram; csize = m->cfg.ram_size; cbase -= 0x10000000u;
        }
        uint32_t crow = cbase + (uint32_t)(y - cy0) * 8u;
        if (cmem && crow + 8u <= csize) {
            for (int px = 0; px < 32; px++) {
                int sx = cx + px;
                if (sx < 0 || sx >= w) continue;
                uint8_t col = (cmem[crow + (uint32_t)(px >> 2)] >> ((px & 3) * 2)) & 3u;
                if (col) {
                    dst[sx] = rgb24_to_565(m->cur_pal[col]);
                }
            }
        }
    }
}

#else
typedef int riscpc_unused;
#endif /* ARC_RISCPC */
