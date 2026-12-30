/*
 * Acorn Archimedes (A305, A310, A440: ARM2, MEMC1a, VIDC1a, IOC, WD1772),
 * platform independent: the board side is ../../main, a host build for
 * testing is in host/.
 *
 * The machine runs in frames of 20 ms of its own time (160,000 ticks of
 * its 8 MHz clock); the VIDC's frames (50 Hz on a TV, 57-60 on VGA and
 * multisync monitors) run inside them as the VIDC is programmed. The
 * picture is the VIDC's display area as it was at the start of the last
 * frame shown, with the hardware pointer on top: its bytes copied out of
 * RAM by arc_copy_picture() while the frame is shown.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ARC_FRAME_HZ        50          /* the frames run_frame() runs */
#define ARC_AUDIO_HZ        31250       /* 1 MHz / 32: the VIDC's sound clock / 32 */
#define ARC_SCREEN_MAX_W    1024
#define ARC_SCREEN_MAX_H    1024
#define ARC_CMOS_SIZE       256         /* the PCF8583: clock (0-15) and RAM */
#define ARC_FLOPPIES        2
#define ARC_ROM_MAX         (2 * 1024 * 1024)

/* The machines */
typedef enum {
    ARC_MODEL_A440,                     /* A305, A310, A440: ARM2 at 8 MHz, WD1772 floppies */
    ARC_MODEL_A3020,                    /* A3020, A4000: ARM250 at 12 MHz, the 82C711 (floppies,
                                           IDE, serial, parallel), the IOEB */
    ARC_MODEL_A5000,                    /* A5000: ARM3 at 25 MHz (its cache), the memory at 12 MHz,
                                           the 82C710 (the A3020's 82C711 to RISC OS), the IOEB;
                                           only where the ARM2 core has the ARM3 (ARM2_ARM3) */
    ARC_MODEL_A3010,                    /* A3010: the A3020 without its hard disc (the 82C711's IDE
                                           not wired), with two joystick ports on the IOEB */
    ARC_MODEL_A540,                     /* A540: ARM3 at 26 MHz (its cache), the memory at 12 MHz, a
                                           MEMC1a for each 4 MB (up to four: 16 MB), the A440's I/O
                                           (the WD1772, the latches), a video clock latch; its SCSI
                                           podule not here. ARM2_ARM3 builds only */
} arc_model_t;

/* The operating systems in ROM */
typedef enum {
    ARC_OS_ARTHUR,                      /* Arthur 1.20, 512 KB */
    ARC_OS_RISCOS2,                     /* RISC OS 2.00, 512 KB */
    ARC_OS_RISCOS3,                     /* RISC OS 3.10, 3.11, 2 MB */
} arc_os_t;

/* What the ROM image is ("RISC OS 3.11 (29 Sep 1992)", into buf), and its
 * OS; NULL if it's none of them
 */
const char *arc_rom_identify(const uint8_t *rom, uint32_t size, arc_os_t *os, char *buf, int len);

/* The CMOS RAM as the OS sets it up itself (Delete-power-on), with two
 * floppy drives (and the A3020's IDE disc)
 */
void arc_cmos_defaults(arc_model_t model, arc_os_t os, uint8_t *cmos);

typedef struct {
    arc_model_t model;
    bool arm3;                          /* the A440 with an ARM3 at 25 MHz (an upgrade's), its
                                           memory at 8 MHz (ARM2_ARM3 builds; the A5000's always) */
    uint8_t *ram;                       /* ram_size bytes, 4 KB aligned */
    uint32_t ram_size;                  /* 512 KB, 1, 2 or 4 MB (the A3010 1 MB and up, the A3020
                                           and A5000 2 MB and up: RISC OS 3); more takes a MEMC for
                                           each 4 MB (the A540's 8 and 16 MB, a second MEMC's 8 on the
                                           A440 and A5000), ARM2_ARM3 builds only */
    const uint8_t *rom;                 /* the OS ROM, 4 KB aligned */
    uint32_t rom_size;                  /* 512 KB (Arthur, RISC OS 2) or 2 MB (RISC OS 3) */
    uintptr_t *page_table;              /* ARM2_PAGES entries (64 KB), internal RAM if it fits */
    uint8_t *cmos;                      /* ARC_CMOS_SIZE bytes, kept by the caller */
    void (*cmos_changed)(void);         /* the program wrote it (from the emulation) */
    void (*picture_ready)(void);        /* a frame's display began: call arc_copy_picture() soon
                                           (before the frame ends; on another core if you like).
                                           NULL: the emulation copies it itself */
    bool copy_by_line;                  /* the emulation copies each line as the raster passes it
                                           (picture_ready unused): what a program draws during
                                           the frame as a display shows it (Poizone's scrolling
                                           message), at the emulation's cost (the desktop) */
    uint16_t cmos_year;                 /* the year now (for RISC OS's two year bytes) */
    const uint8_t *scsi_rom;            /* Acorn's SCSI expansion card in podule slot 0 (its ROM,
                                           32 or 64 KB: the AKA31's, AKA32's, AKA35's); NULL: none.
                                           ARC_PODULES builds only (the desktop's) */
    uint32_t scsi_rom_size;
    const uint8_t *eth_rom;             /* optional EtherH (EtherLan 500/600) podule ROM in slot 1;
                                           NULL uses a built-in Acorn expansion card header */
    uint32_t eth_rom_size;
    void (*net_send)(const uint8_t *frame, int len); /* Ethernet podule TX callback (usernet); NULL: none */
    uint8_t net_mac[6];                 /* Ethernet station MAC (all zero -> 52:54:00:12:34:56) */
} arc_config_t;

/* The ARM3's cache (zeros without one): on, and the share of its reads
 * that hit since the last call
 */
typedef struct {
    bool cache_on;
    double hit_percent;
} arc_arm3_t;

void arc_get_arm3(arc_arm3_t *a);

/* Set up and cold reset (call again to start over with another config) */
bool arc_init(const arc_config_t *cfg);
void arc_reset(void);

/* 20 ms of the machine */
void arc_run_frame(void);

/* ---- The picture ---- */

/* The picture's bytes, copied out of RAM while its frame is shown (a
 * program flipping between two screen buffers draws into the other one,
 * and clears this one when the next frame starts)
 */
void arc_copy_picture(void);

/* The presenter's: arc_screen_signature() takes the last picture copied,
 * which the others then draw
 */
void arc_screen_size(int *width, int *height);
uint32_t arc_screen_signature(void);
void arc_render_line_rgb565(int y, uint16_t *dst);

/* ---- Sound: 16-bit stereo at ARC_AUDIO_HZ ---- */

void arc_audio_enable(bool on);
int arc_audio_render(int16_t *dst, int frames);
int arc_audio_pending(void);

/* ---- Keyboard and mouse ---- */

/* Archimedes key numbers: row << 4 | column (0x00 Escape ... 0x67 keypad
 * Enter; 0x70-0x72 the mouse's Select, Menu, Adjust)
 */
void arc_key(uint8_t key, bool down);
void arc_mouse(int dx, int dy);         /* pixels of the host's mouse; down positive */
void arc_mouse_buttons(uint8_t buttons);/* bit 0 Select, 1 Menu, 2 Adjust */
/* The pointer to a place on the picture (pixels): moved there by the
 * mouse's quadrature counts; buttons as arc_mouse_buttons()
 */
void arc_pointer(int x, int y, uint8_t buttons);
/* Type text on the UK keyboard ('\n' Return); still typing? */
void arc_type(const char *text);
bool arc_typing(void);

/* The A3010's joysticks (port 0, 1; Atari-style, one button), held until
 * the next call: bit 0 up, 1 down, 2 left, 3 right, 4 fire. The IOEB
 * reads them at 0x3350078 and 0x335007C (active low, bits 5-7 011: RISC OS
 * 3.11's Joystick module finds them by anything but FF there); the other
 * models have none
 */
void arc_joystick(int port, uint8_t bits);

/* ---- Floppy disks (.adf, .adl, .img) ---- */

bool arc_floppy_insert(int drive, const char *path);
void arc_floppy_eject(int drive);
const char *arc_floppy_path(int drive);
bool arc_floppy_write_protected(int drive);
/* A blank image of this size (819200: ADFS E, 655360: L, 737280: DOS) */
bool arc_floppy_create(const char *path, uint32_t bytes);
bool arc_floppy_dirty(void);
void arc_floppy_flush(void);

/* ---- The A3020's and A5000's IDE hard disc (.hdf: raw 512-byte sectors; the A3010 has
 * none) ---- */

bool arc_hd_insert(const char *path);
void arc_hd_eject(void);
const char *arc_hd_path(void);
uint64_t arc_hd_size(void);
/* A blank disc; formatted (empty, as HForm leaves it) at the sizes
 * arc_hd_blank_size(0, 1, 2) gives (40, 81, 162 cylinders: 20, 40, 80 MB).
 * arc_hd_create_named() sets its ADFS disc name (up to 10 characters;
 * NULL keeps the template's "IDEDisc4")
 */
bool arc_hd_create(const char *path, uint32_t bytes);
bool arc_hd_create_named(const char *path, uint32_t bytes, const char *name);
uint32_t arc_hd_blank_size(int i);
bool arc_hd_dirty(void);
void arc_hd_flush(void);
void arc_hd_status(uint32_t *reads, uint32_t *writes, bool *active);

/* ---- The SCSI card's disc (SCSI ID 0; .hdf as the IDE's: raw 512-byte
 * blocks; arc_hd_create_named() makes blank ones) and CD-ROM (SCSI ID 4;
 * .iso: 2048-byte blocks, CDFS with the AKA32/AKA35 ROM). ARC_PODULES builds:
 * the others have no card and take none ---- */

bool arc_scsi_fitted(void);             /* a card in the machine running */
bool arc_scsi_insert(const char *path);
void arc_scsi_eject(void);
const char *arc_scsi_path(void);
uint64_t arc_scsi_size(void);
bool arc_scsi_dirty(void);
void arc_scsi_flush(void);
void arc_scsi_status(uint32_t *reads, uint32_t *writes, bool *active);

bool arc_cd_insert(const char *path);
void arc_cd_eject(void);
const char *arc_cd_path(void);
uint64_t arc_cd_size(void);
void arc_cd_status(uint32_t *reads, bool *active);

/* ---- Ethernet podule (i-cubed EtherLan 500 / EtherH in podule slot 1,
 * DP8390/NS8390 backed by usernet; ARC_PODULES builds only) ---- */

bool arc_net_fitted(void);
int arc_net_receive(const uint8_t *frame, int len);
void arc_net_counts(uint32_t *sent, uint32_t *received);

typedef struct {
    int light;                          /* the drive being read or written, -1 */
    uint32_t reads[ARC_FLOPPIES], writes[ARC_FLOPPIES];
    uint8_t track[ARC_FLOPPIES];
} arc_floppy_status_t;

void arc_floppy_status(arc_floppy_status_t *status);

/* A disc's free space and size in bytes, as its filesystem counts them
 * (ADFS old or new map; DOS FAT on floppies): drives 0 and 1, ARC_FLOPPIES
 * the IDE disc, ARC_FLOPPIES + 1 the SCSI card's. Worked out on the emulation's task once a second (when the
 * disc went in, or a second after its last write); false while it isn't
 * known (no disc, no filesystem known here, not worked out yet).
 */
bool arc_disc_space(int drive, uint64_t *free_bytes, uint64_t *size);

/* ---- State ---- */

typedef struct {
    uint32_t frames;
    uint32_t pc, psr;
    uint32_t insns;                     /* instructions in the last frame */
    int width, height, bpp, hz100;      /* the VIDC's display: pixels, bits, frames a second x 100 */
    int dma_percent;                    /* bus time the video takes */
    bool sound_on;
    uint32_t sample_rate;               /* the VIDC's bytes a second */
} arc_status_t;

void arc_get_status(arc_status_t *status);

/* The web page's machine card: the chips' state now, plain copies (read
 * from another task while the machine runs: now and then a moment's mix;
 * nothing here changes the machine)
 */
typedef struct {
    /* MEMC */
    int page_kb;                        /* 4, 8, 16, 32 */
    int pages, mapped;                  /* physical pages, those the CAM maps */
    bool os_mode, video_dma, sound_dma;
    bool rom_at_0;                      /* after a reset, until RAM or the CAM is used */
    int rom_ns;                         /* the ROM's access time: 450, 325, 200 */
    uint32_t vinit, vstart, vend, cinit;    /* physical addresses */
    uint32_t sstart, sendn;             /* the next sound buffer (Sstart, SendN) */
    /* VIDC */
    uint16_t palette[16];               /* bit 12 supremacy, B 11-8, G 7-4, R 3-0 */
    uint16_t border, pointer_colour[3];
    uint32_t control;                   /* register E0: pixel rate, bits a pixel, interlace */
    uint32_t clock_khz;                 /* its clock (the A3020's IOEB picks it) */
    bool pointer;                       /* the pointer shown */
    uint32_t sound_us;                  /* a sound byte's time: SFR + 2 */
    uint8_t stereo[8];                  /* the stereo images (1 left, 4 centre, 7 right) */
    /* IOC */
    uint8_t irqa, irqa_mask, irqb, irqb_mask, fiq, fiq_mask;
    uint16_t timer_latch[4];
    /* the keyboard */
    uint8_t leds;                       /* bit 0 Caps Lock, 1 Num Lock, 2 Scroll Lock */
} arc_chips_t;

void arc_get_chips(arc_chips_t *chips);

/* Memory free for applications, bytes: the application space pages no
 * task has (RISC OS 2 and 3 keep them at protection level 2: the Task
 * Manager's Free and Next together). Arthur gives all of it to the one
 * program running: 0 there.
 */
uint32_t arc_ram_free(void);

/* Memory as the CPU sees it in a privileged mode, no side effects */
uint32_t arc_peek32(uint32_t addr);
uint8_t arc_peek8(uint32_t addr);
