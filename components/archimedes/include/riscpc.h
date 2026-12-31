/*
 * Acorn RiscPC 600 / 700 (ARM610 / ARM710 + IOMD + VIDC20) machine core.
 * Desktop-only (ARC_RISCPC); not compiled on ESP32 boards.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "arm32.h"

#define RISCPC_CMOS_SIZE    256
#define RISCPC_VRAM_SIZE    (2u * 1024u * 1024u)
#define RISCPC_MAX_W        1280
#define RISCPC_MAX_H        1024

typedef struct {
    uint32_t cpu_id;                /* ARM32_ID_ARM610 or ARM32_ID_ARM710 */
    uint8_t *ram;                   /* DRAM bank 0 at 0x10000000 */
    uint32_t ram_size;              /* e.g. 16 MB or 32 MB */
    uint8_t *vram;                  /* optional 2 MB VRAM at 0x02000000 (NULL: DRAM video) */
    uint32_t vram_size;
    const uint8_t *rom;             /* 2 MB (RISC OS 3.50) or 4 MB (3.60/3.70) */
    uint32_t rom_size;
    uint8_t *cmos;                  /* 256-byte PCF8583 CMOS/RTC */
    void (*cmos_changed)(void);
} riscpc_config_t;

typedef struct {
    riscpc_config_t cfg;
    arm32_t cpu;

    /* IOMD (0x03200000) */
    uint8_t io_ctrl;
    uint8_t irqa_stat, irqa_mask;
    uint8_t irqb_stat, irqb_mask;
    uint8_t fiq_stat, fiq_mask;
    uint8_t dmairq_stat, dmairq_mask;
    uint16_t t0_latch, t0_count, t0_read;
    uint16_t t1_latch, t1_count, t1_read;
    uint64_t t0_base_tick, t1_base_tick;
    int slice_cycles;
    uint8_t mouse_x, mouse_y;
    uint8_t mouse_btn;              /* bits 0..2: L/M/R pressed */
    uint8_t kbd_rx, kbd_tx, kbd_ctrl;
    uint8_t kbd_q[32];
    uint8_t kbd_q_head, kbd_q_tail;
    uint8_t kbd_cmd_expect;         /* multi-byte PS/2 command parameter pending */
    uint8_t id_lo, id_hi, version;
    uint8_t romcr0, romcr1, vrefcr, dramcr;

    /* IOMD Video / Cursor / Sound DMA */
    uint32_t vid_cur, vid_end, vid_start, vid_init, vid_cr;
    uint32_t cur_init;
    uint32_t sd0_cura, sd0_enda, sd0_curb, sd0_endb, sd0_cr, sd0_st;
    uint32_t sd0_pos;
    bool sd0_buf_a_valid, sd0_buf_b_valid;

    /* 16-bit stereo audio output ring buffer (interleaved L, R at ARC_AUDIO_HZ) */
    int16_t audio_ring[4096 * 2];
    uint32_t audio_head, audio_tail;
    uint32_t audio_rate;
    uint32_t audio_in_accum, audio_out_accum;
    int16_t audio_last_l, audio_last_r;
    uint8_t sd0_ch;
    uint8_t vidc_sir[8];

    /* I2C CMOS (PCF8583) state machine */
    bool i2c_scl, i2c_sda;
    int i2c_state, i2c_bit;
    uint8_t i2c_byte, i2c_addr;
    bool i2c_read, i2c_sda_out;

    /* VIDC20 (0x03400000) */
    uint32_t pal[256];
    uint16_t pal565[256];
    uint8_t pal_idx;
    uint32_t border_rgb;
    uint32_t cur_pal[4];
    uint16_t h_reg[16];             /* HCR, HSWR, HBSR, HDSR, HDER, HBER, HCSR, HIR */
    uint16_t v_reg[16];             /* VCR, VSWR, VBSR, VDSR, VDER, VBER, VCSR, VCER */
    uint32_t vidc_ctrl;             /* 0xE0xxxxxx: bpp in bits 7:5, pixel rate */
    uint32_t vidc_fsyn;
    uint32_t vidc_ext;
    uint32_t vidc_sfr;
    uint32_t vidc_scr;

    /* Derived display geometry */
    int width, height, bpp;
    uint32_t sig;
    bool video_dirty;
    uint32_t frames;
} riscpc_t;

void riscpc_init(riscpc_t *m, const riscpc_config_t *cfg);
void riscpc_reset(riscpc_t *m);
void riscpc_run_frame(riscpc_t *m);
void riscpc_screen_mode(const riscpc_t *m, int *w, int *h, int *bpp);
uint32_t riscpc_screen_signature(const riscpc_t *m);
void riscpc_render_line_rgb565(const riscpc_t *m, int y, uint16_t *dst);
void riscpc_cmos_defaults(uint8_t cmos[RISCPC_CMOS_SIZE]);
void riscpc_ps2_key(riscpc_t *m, uint8_t scancode, bool extended, bool pressed);
void riscpc_mouse(riscpc_t *m, int dx, int dy, uint8_t buttons);
int riscpc_audio_read(riscpc_t *m, int16_t *dst, int max_frames);
uint32_t riscpc_audio_rate(const riscpc_t *m);
