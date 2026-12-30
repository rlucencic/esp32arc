/*
 * The floppy disc images, for either controller (the A440's WD1772 in
 * fdc.c, the A3020's 82C711 in c711.c): tracks one after the other, the
 * two sides of a track together:
 *   819200   ADFS D/E   80 tracks, 2 sides, 5 sectors of 1024 (IDs 0-4)
 *   655360   ADFS L     80, 2, 16 of 256 (0-15)
 *   327680   ADFS M     80, 1, 16 of 256
 *   163840   ADFS S     40, 1, 16 of 256
 *   737280   DOS 720K   80, 2, 9 of 512 (1-9)
 *   1638400  ADFS F     80, 2, 10 of 1024 (0-9), high density
 *   1474560  DOS 1.44M  80, 2, 18 of 512 (1-18), high density
 * Any other size up to a track over 800 KB is ADFS D/E: images cut short
 * (the unused end left out, at a cylinder, a side or a sector: 814080,
 * 815104, ... in the TOSEC sets) get the rest of their last track and the
 * tracks after it blank; a longer one's surplus (820224: a sector more) is
 * left out and left alone.
 * Kept in memory; written tracks go back to the file at arc_floppy_flush().
 * New 800 KB images come formatted (ADFS E, empty), others blank.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef ARC_HAS_ZLIB
#include <zlib.h>
#endif
#include "arc_internal.h"

floppy_t floppies[ARC_FLOPPIES];
int floppy_light = -1;

long floppy_offset(const floppy_t *d, int track, int side, int sector)
{
    if (!d->data || track < 0 || track >= d->tracks || side >= d->sides) {
        return -1;
    }
    int s = sector - d->first;
    if (s < 0 || s >= d->spt) {
        return -1;
    }
    return (((long)track * d->sides + side) * d->spt + s) * d->ssize;
}

void floppy_mark_dirty(floppy_t *d, int track, int side)
{
    int t = track * d->sides + side;
    if (t < FLOPPY_MAX_TRACKS * 2) {
        d->dirty[t / 8] |= (uint8_t)(1u << (t & 7));
        d->any_dirty = true;
    }
}

static bool geometry(floppy_t *d)
{
    static const struct { uint32_t size; int tracks, sides, spt, ssize, first; bool hd; } formats[] = {
        { 819200, 80, 2, 5, 1024, 0, false },
        { 655360, 80, 2, 16, 256, 0, false },
        { 327680, 80, 1, 16, 256, 0, false },
        { 163840, 40, 1, 16, 256, 0, false },
        { 737280, 80, 2, 9, 512, 1, false },
        { 1638400, 80, 2, 10, 1024, 0, true },
        { 1474560, 80, 2, 18, 512, 1, true },
    };
    d->hd = false;
    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        if (d->size == formats[i].size) {
            d->tracks = formats[i].tracks;
            d->sides = formats[i].sides;
            d->spt = formats[i].spt;
            d->ssize = formats[i].ssize;
            d->first = formats[i].first;
            d->hd = formats[i].hd;
            return true;
        }
    }
    /* ADFS D/E cut short or a little long (see the top) */
    if (d->size <= 819200 + 10240) {
        d->tracks = d->size >= 819200 ? 80 : (int)((d->size + 10239) / 10240);
        d->sides = 2;
        d->spt = 5;
        d->ssize = 1024;
        d->first = 0;
        return true;
    }
    return false;
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

#ifdef ARC_HAS_ZLIB
static uint8_t *gzip_inflate(const uint8_t *src, size_t src_len, size_t *out_len)
{
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) {
        return NULL;
    }
    size_t cap = 256 * 1024;
    uint8_t *out = arc_malloc(cap);
    if (!out) {
        inflateEnd(&zs);
        return NULL;
    }
    zs.next_in = (Bytef *)src;
    zs.avail_in = (uInt)src_len;
    size_t used = 0;
    for (;;) {
        if (used >= cap) {
            if (cap >= 8 * 1024 * 1024) {
                free(out);
                inflateEnd(&zs);
                return NULL;
            }
            cap *= 2;
            uint8_t *nb = realloc(out, cap);
            if (!nb) {
                free(out);
                inflateEnd(&zs);
                return NULL;
            }
            out = nb;
        }
        zs.next_out = out + used;
        zs.avail_out = (uInt)(cap - used);
        int rc = inflate(&zs, Z_NO_FLUSH);
        used = zs.total_out;
        if (rc == Z_STREAM_END) {
            break;
        }
        if (rc != Z_OK) {
            free(out);
            inflateEnd(&zs);
            return NULL;
        }
    }
    inflateEnd(&zs);
    *out_len = used;
    return out;
}
#endif

typedef struct {
    uint8_t *buf;
    int tracks, sides, spt, ssize, first;
    int decoded;
} mfm_sink_t;

/* Decode MFM bitstream for one track/side (lsb_first=true for HFE, false for APD) */
static void decode_mfm_track(const uint8_t *bits, uint32_t bit_count, bool lsb_first,
                             int trk, int side, mfm_sink_t *sink)
{
    uint16_t shift = 0;
    int syncs = 0;
    int state = 0;              /* 0=seek, 1=mark, 2=idam(4), 3=data */
    uint8_t id[4] = {0};
    int id_pos = 0;
    int cur_sec = -1, cur_ssize = 0;
    int data_pos = 0;
    uint8_t sec_buf[1024];
    int bit_idx = 0;
    uint8_t cur_byte = 0;
    bool synced = false;

    for (uint32_t i = 0; i < bit_count; i++) {
        uint8_t b = bits[i >> 3];
        uint8_t bit = lsb_first ? ((b >> (i & 7)) & 1) : ((b >> (7 - (i & 7))) & 1);
        shift = (uint16_t)((shift << 1) | bit);
        if (shift == 0x4489) {
            syncs++;
            bit_idx = 0;
            cur_byte = 0;
            synced = true;
            state = 1;
            continue;
        }
        if (!synced) {
            continue;
        }
        bit_idx++;
        if ((bit_idx & 1) == 0) {
            cur_byte = (uint8_t)((cur_byte << 1) | bit);
        }
        if (bit_idx < 16) {
            continue;
        }
        bit_idx = 0;
        uint8_t val = cur_byte;
        cur_byte = 0;
        if (state == 1) {
            if (val == 0xA1) {
                syncs++;
            } else if (val == 0xFE && syncs >= 2) {
                state = 2;
                id_pos = 0;
                syncs = 0;
            } else if ((val == 0xFB || val == 0xF8) && syncs >= 2 && cur_sec >= 0 && cur_ssize > 0 && cur_ssize <= 1024) {
                state = 3;
                data_pos = 0;
                syncs = 0;
            } else {
                synced = false;
                syncs = 0;
                state = 0;
            }
        } else if (state == 2) {
            id[id_pos++] = val;
            if (id_pos == 4) {
                int s = id[2];
                int sz = 128 << (id[3] & 3);
                if (sink->ssize == 0) {
                    sink->ssize = sz;
                    sink->first = (sz == 512) ? 1 : 0;
                    sink->spt = sz == 1024 ? 5 : sz == 256 ? 16 : 9;
                }
                if (sz == sink->ssize) {
                    int idx = s - sink->first;
                    if (idx >= 0 && idx < 18) {
                        if (idx + 1 > sink->spt) {
                            sink->spt = idx + 1;
                        }
                        cur_sec = idx;
                        cur_ssize = sz;
                    }
                }
                synced = false;
                state = 0;
            }
        } else if (state == 3) {
            sec_buf[data_pos++] = val;
            if (data_pos >= cur_ssize) {
                if (sink->buf && trk < sink->tracks && side < sink->sides && cur_sec < sink->spt) {
                    uint32_t off = ((uint32_t)(trk * sink->sides + side) * (uint32_t)sink->spt + (uint32_t)cur_sec) *
                                   (uint32_t)sink->ssize;
                    memcpy(sink->buf + off, sec_buf, (size_t)cur_ssize);
                    sink->decoded++;
                }
                cur_sec = -1;
                synced = false;
                state = 0;
            }
        }
    }
}

static bool load_hfe(floppy_t *d, const uint8_t *buf, size_t size)
{
    if (size < 1024 || (memcmp(buf, "HXCPICFE", 8) != 0 && memcmp(buf, "HXCHFEV3", 8) != 0)) {
        return false;
    }
    int tracks = buf[9], sides = buf[10];
    uint32_t lut_off = (uint32_t)le16(buf + 18) * 512u;
    if (tracks < 1 || tracks > 84 || sides < 1 || sides > 2 || lut_off + (uint32_t)tracks * 4u > size) {
        return false;
    }
    mfm_sink_t probe = { .tracks = tracks, .sides = sides };
    /* Pass 1: probe geometry on first few tracks */
    for (int t = 0; t < tracks && t < 4 && probe.ssize == 0; t++) {
        uint32_t toff = (uint32_t)le16(buf + lut_off + t * 4) * 512u;
        uint32_t tlen = le16(buf + lut_off + t * 4 + 2);
        if (tlen < 512 || toff + tlen > size) continue;
        uint32_t half = (tlen + 1) / 2;
        uint8_t *sbuf = malloc(half);
        if (!sbuf) return false;
        for (int s = 0; s < sides; s++) {
            uint32_t dst = 0;
            for (uint32_t blk = 0; blk * 512 < tlen && dst < half; blk++) {
                uint32_t src = toff + blk * 512 + (uint32_t)s * 256;
                uint32_t n = half - dst < 256 ? half - dst : 256;
                if (src + n <= size) {
                    memcpy(sbuf + dst, buf + src, n);
                    dst += n;
                }
            }
            decode_mfm_track(sbuf, dst * 8, true, t, s, &probe);
        }
        free(sbuf);
    }
    if (probe.ssize == 0) {
        return false;
    }
    uint32_t disc = (uint32_t)tracks * (uint32_t)sides * (uint32_t)probe.spt * (uint32_t)probe.ssize;
    probe.buf = arc_calloc(1, disc);
    if (!probe.buf) {
        return false;
    }
    for (int t = 0; t < tracks; t++) {
        uint32_t toff = (uint32_t)le16(buf + lut_off + t * 4) * 512u;
        uint32_t tlen = le16(buf + lut_off + t * 4 + 2);
        if (tlen < 512 || toff + tlen > size) continue;
        uint32_t half = (tlen + 1) / 2;
        uint8_t *sbuf = malloc(half);
        if (!sbuf) {
            free(probe.buf);
            return false;
        }
        for (int s = 0; s < sides; s++) {
            uint32_t dst = 0;
            for (uint32_t blk = 0; blk * 512 < tlen && dst < half; blk++) {
                uint32_t src = toff + blk * 512 + (uint32_t)s * 256;
                uint32_t n = half - dst < 256 ? half - dst : 256;
                if (src + n <= size) {
                    memcpy(sbuf + dst, buf + src, n);
                    dst += n;
                }
            }
            decode_mfm_track(sbuf, dst * 8, true, t, s, &probe);
        }
        free(sbuf);
    }
    if (probe.decoded == 0) {
        free(probe.buf);
        return false;
    }
    d->data = probe.buf;
    d->size = disc;
    d->tracks = tracks;
    d->sides = sides;
    d->spt = probe.spt;
    d->ssize = probe.ssize;
    d->first = probe.first;
    d->hd = (probe.spt >= 10 && probe.ssize == 1024) || (probe.spt >= 18 && probe.ssize == 512);
    return true;
}

static bool load_apd(floppy_t *d, const uint8_t *buf, size_t size)
{
    if (size < 8 + 160 * 12 || memcmp(buf, "APDX0001", 8) != 0) {
        return false;
    }
    mfm_sink_t sink = { .tracks = 80, .sides = 2 };
    uint32_t pos = 8 + 160 * 12;
    /* Pass 1: probe geometry */
    for (int i = 0; i < 8 && pos < size && sink.ssize == 0; i++) {
        uint32_t sd = le32(buf + 8 + i * 12);
        uint32_t dd = le32(buf + 8 + i * 12 + 4);
        uint32_t qd = le32(buf + 8 + i * 12 + 8);
        uint32_t sd_b = (sd + 7) / 8, dd_b = (dd + 7) / 8, qd_b = (qd + 7) / 8;
        if (pos + sd_b + dd_b + qd_b > size) break;
        if (dd >= 1024) decode_mfm_track(buf + pos + sd_b, dd, false, i / 2, i & 1, &sink);
        else if (qd >= 1024) decode_mfm_track(buf + pos + sd_b + dd_b, qd, false, i / 2, i & 1, &sink);
        pos += sd_b + dd_b + qd_b;
    }
    if (sink.ssize == 0) {
        return false;
    }
    uint32_t disc = (uint32_t)sink.tracks * (uint32_t)sink.sides * (uint32_t)sink.spt * (uint32_t)sink.ssize;
    sink.buf = arc_calloc(1, disc);
    if (!sink.buf) {
        return false;
    }
    pos = 8 + 160 * 12;
    for (int i = 0; i < 160 && pos < size; i++) {
        uint32_t sd = le32(buf + 8 + i * 12);
        uint32_t dd = le32(buf + 8 + i * 12 + 4);
        uint32_t qd = le32(buf + 8 + i * 12 + 8);
        uint32_t sd_b = (sd + 7) / 8, dd_b = (dd + 7) / 8, qd_b = (qd + 7) / 8;
        if (pos + sd_b + dd_b + qd_b > size) break;
        if (dd >= 1024) decode_mfm_track(buf + pos + sd_b, dd, false, i / 2, i & 1, &sink);
        else if (qd >= 1024) decode_mfm_track(buf + pos + sd_b + dd_b, qd, false, i / 2, i & 1, &sink);
        pos += sd_b + dd_b + qd_b;
    }
    if (sink.decoded == 0) {
        free(sink.buf);
        return false;
    }
    d->data = sink.buf;
    d->size = disc;
    d->tracks = sink.tracks;
    d->sides = sink.sides;
    d->spt = sink.spt;
    d->ssize = sink.ssize;
    d->first = sink.first;
    d->hd = (sink.spt >= 10 && sink.ssize == 1024) || (sink.spt >= 18 && sink.ssize == 512);
    return true;
}

static bool load_jfd(floppy_t *d, const uint8_t *buf, size_t size)
{
    if (size < 64 || memcmp(buf, "JFDI", 4) != 0) {
        return false;
    }
    uint32_t trk_off = le32(buf + 20);
    uint32_t sec_off = le32(buf + 24);
    uint32_t dat_off = le32(buf + 28);
    if (trk_off >= size || sec_off >= size || dat_off >= size) {
        return false;
    }
    int tracks = 80, sides = 2, spt = 5, ssize = 1024, first = 0;
    /* Probe first valid sector descriptor */
    for (int t = 0; t < 160 && trk_off + (uint32_t)(t + 1) * 4 <= size; t++) {
        uint32_t so = le32(buf + trk_off + t * 4);
        if (so == 0xFFFFFFFFu || sec_off + so + 8 > size) continue;
        const uint8_t *se = buf + sec_off + so;
        if (se[0] != 0xFF) {
            ssize = 128 << (se[3] & 3);
            first = ssize == 512 ? 1 : 0;
            spt = ssize == 1024 ? 5 : ssize == 256 ? 16 : 9;
            break;
        }
    }
    uint32_t disc = (uint32_t)tracks * (uint32_t)sides * (uint32_t)spt * (uint32_t)ssize;
    uint8_t *img = arc_calloc(1, disc);
    if (!img) {
        return false;
    }
    int decoded = 0;
    for (int t = 0; t < 160 && trk_off + (uint32_t)(t + 1) * 4 <= size; t++) {
        uint32_t so = le32(buf + trk_off + t * 4);
        if (so == 0xFFFFFFFFu) continue;
        uint32_t p = sec_off + so;
        while (p + 8 <= size && buf[p] != 0xFF) {
            int trk = buf[p], side = buf[p + 1] & 1, sec = buf[p + 2];
            int sz = 128 << (buf[p + 3] & 3);
            uint32_t doff = le32(buf + p + 4);
            if (trk < tracks && side < sides && sz == ssize && sec >= first && sec < first + spt &&
                dat_off + doff + (uint32_t)sz <= size) {
                uint32_t dst = ((uint32_t)(trk * sides + side) * (uint32_t)spt + (uint32_t)(sec - first)) *
                               (uint32_t)ssize;
                memcpy(img + dst, buf + dat_off + doff, (size_t)sz);
                decoded++;
            }
            p += 8;
        }
    }
    if (decoded == 0) {
        free(img);
        return false;
    }
    d->data = img;
    d->size = disc;
    d->tracks = tracks;
    d->sides = sides;
    d->spt = spt;
    d->ssize = ssize;
    d->first = first;
    d->hd = false;
    return true;
}

bool arc_floppy_insert(int drive, const char *path)
{
    if (drive < 0 || drive >= ARC_FLOPPIES) {
        return false;
    }
    floppy_t *d = &floppies[drive];
    arc_floppy_eject(drive);
    bool ro = false;
    FILE *f = fopen(path, "r+b");
    if (!f) {
        f = fopen(path, "rb");
        ro = true;
    }
    if (!f) {
        return false;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 4 * 1024 * 1024) {
        fclose(f);
        return false;
    }
    uint8_t magic[8] = {0};
    size_t mgot = fread(magic, 1, sizeof(magic), f);
    fseek(f, 0, SEEK_SET);
    bool is_special = (mgot >= 8 && (memcmp(magic, "HXCPICFE", 8) == 0 || memcmp(magic, "HXCHFEV3", 8) == 0 ||
                                     memcmp(magic, "APDX0001", 8) == 0 || memcmp(magic, "JFDI", 4) == 0)) ||
                      (mgot >= 2 && magic[0] == 0x1F && magic[1] == 0x8B);
    if (is_special) {
        uint8_t *raw = arc_malloc((size_t)size);
        if (!raw || fread(raw, 1, (size_t)size, f) != (size_t)size) {
            free(raw);
            fclose(f);
            return false;
        }
        fclose(f);
        uint8_t *work = raw;
        size_t wsize = (size_t)size;
#ifdef ARC_HAS_ZLIB
        if (wsize >= 2 && raw[0] == 0x1F && raw[1] == 0x8B) {
            work = gzip_inflate(raw, wsize, &wsize);
            free(raw);
            if (!work) {
                return false;
            }
        }
#endif
        bool ok = load_hfe(d, work, wsize) || load_apd(d, work, wsize) || load_jfd(d, work, wsize);
        free(work);
        if (!ok) {
            return false;
        }
        d->read_only = true;
        d->changed = true;
        snprintf(d->path, sizeof(d->path), "%s", path);
        memset(d->dirty, 0, sizeof(d->dirty));
        d->any_dirty = false;
        ARC_LOG("drive %d: %s (protected image), %d tracks, %d sides, %d x %d, read only",
                drive, path, d->tracks, d->sides, d->spt, d->ssize);
        space_forget(drive);
        return true;
    }
    if (size > 2 * 1024 * 1024) {
        fclose(f);
        return false;
    }
    d->size = (uint32_t)size;
    if (!geometry(d)) {
        ARC_LOG("drive %d: %s: %ld bytes is no floppy format known here", drive, path, size);
        fclose(f);
        return false;
    }
    /* The whole disc in memory: a short image's missing end blank, a long
     * one's surplus not read
     */
    uint32_t disc = (uint32_t)d->tracks * d->sides * d->spt * d->ssize;
    uint32_t have = (uint32_t)size < disc ? (uint32_t)size : disc;
    d->data = arc_malloc(disc);
    if (!d->data) {
        fclose(f);
        return false;
    }
    bool ok = fread(d->data, 1, have, f) == have;
    memset(d->data + have, 0, disc - have);
    d->size = disc;
    fclose(f);
    if (!ok) {
        free(d->data);
        d->data = NULL;
        return false;
    }
    d->read_only = ro;
    d->changed = true;
    snprintf(d->path, sizeof(d->path), "%s", path);
    memset(d->dirty, 0, sizeof(d->dirty));
    d->any_dirty = false;
    ARC_LOG("drive %d: %s, %d tracks, %d side%s, %d x %d%s", drive, path, d->tracks, d->sides,
            d->sides > 1 ? "s" : "", d->spt, d->ssize, ro ? ", read only" : "");
    space_forget(drive);
    return true;
}

static void flush_drive(floppy_t *d)
{
    if (!d->data || !d->any_dirty || d->read_only) {
        return;
    }
    FILE *f = fopen(d->path, "r+b");
    if (!f) {
        return;
    }
    uint32_t track_bytes = (uint32_t)d->spt * d->ssize;
    for (int t = 0; t < d->tracks * d->sides; t++) {
        if (d->dirty[t / 8] & (1u << (t & 7))) {
            long off = (long)t * track_bytes;
            fseek(f, off, SEEK_SET);
            fwrite(d->data + off, 1, track_bytes, f);
        }
    }
    fclose(f);
    memset(d->dirty, 0, sizeof(d->dirty));
    d->any_dirty = false;
}

void arc_floppy_eject(int drive)
{
    if (drive < 0 || drive >= ARC_FLOPPIES) {
        return;
    }
    floppy_t *d = &floppies[drive];
    flush_drive(d);
    free(d->data);
    d->data = NULL;
    d->path[0] = 0;
    d->changed = true;
    space_forget(drive);
}

const char *arc_floppy_path(int drive)
{
    return drive >= 0 && drive < ARC_FLOPPIES && floppies[drive].data ? floppies[drive].path : NULL;
}

bool arc_floppy_write_protected(int drive)
{
    return drive >= 0 && drive < ARC_FLOPPIES && floppies[drive].read_only;
}

/* An empty ADFS E disc called "Blank", as RISC OS 3.11's *Format makes it:
 * the map's two copies (one zone, the disc record in it) and the root
 * directory, the rest zeros. Each blank disc gets a disc ID of its own
 * (bytes 18-19 of the map), and the map its check byte again.
 */
typedef struct {
    uint16_t at;
    uint8_t value;
} image_byte_t;

static const image_byte_t s_e_map[] = {
    { 0x001, 0x18 }, { 0x002, 0x82 }, { 0x003, 0xFF }, { 0x004, 0x0A }, { 0x005, 0x05 }, { 0x006, 0x02 },
    { 0x007, 0x02 }, { 0x008, 0x0F }, { 0x009, 0x07 }, { 0x00A, 0x01 }, { 0x00D, 0x01 }, { 0x00E, 0x20 },
    { 0x00F, 0x05 }, { 0x010, 0x03 }, { 0x011, 0x02 }, { 0x015, 0x80 }, { 0x016, 0x0C }, { 0x01A, 0x42 },
    { 0x01B, 0x6C }, { 0x01C, 0x61 }, { 0x01D, 0x6E }, { 0x01E, 0x6B }, { 0x01F, 0x20 }, { 0x020, 0x20 },
    { 0x021, 0x20 }, { 0x022, 0x20 }, { 0x023, 0x20 }, { 0x040, 0x02 }, { 0x043, 0x80 }, { 0x35F, 0x80 },
};

static const image_byte_t s_e_root[] = {
    { 0x001, 0x4E }, { 0x002, 0x69 }, { 0x003, 0x63 }, { 0x004, 0x6B }, { 0x7DA, 0x03 }, { 0x7DB, 0x02 },
    { 0x7DD, 0x42 }, { 0x7DE, 0x6C }, { 0x7DF, 0x61 }, { 0x7E0, 0x6E }, { 0x7E1, 0x6B }, { 0x7E2, 0x0D },
    { 0x7F0, 0x42 }, { 0x7F1, 0x6C }, { 0x7F2, 0x61 }, { 0x7F3, 0x6E }, { 0x7F4, 0x6B }, { 0x7F5, 0x0D },
    { 0x7FB, 0x4E }, { 0x7FC, 0x69 }, { 0x7FD, 0x63 }, { 0x7FE, 0x6B }, { 0x7FF, 0xB7 },
};

/* A new map zone's check byte (byte 0), as FileCore works it out */
static uint8_t zone_check(const uint8_t *zone, uint32_t size)
{
    uint32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
    uint32_t i = size - 4;
    for (; i > 0; i -= 4) {
        s0 += zone[i] + (s3 >> 8);
        s3 &= 0xFF;
        s1 += zone[i + 1] + (s0 >> 8);
        s0 &= 0xFF;
        s2 += zone[i + 2] + (s1 >> 8);
        s1 &= 0xFF;
        s3 += zone[i + 3] + (s2 >> 8);
        s2 &= 0xFF;
    }
    s0 += s3 >> 8;                      /* the check byte itself left out */
    s1 += zone[1] + (s0 >> 8);
    s2 += zone[2] + (s1 >> 8);
    s3 += zone[3] + (s2 >> 8);
    return (uint8_t)(s0 ^ s1 ^ s2 ^ s3);
}

bool arc_floppy_create(const char *path, uint32_t bytes)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        return false;
    }
    static uint32_t serial;
    uint16_t id = (uint16_t)(time(NULL) * 31 + ++serial * 977 + (uintptr_t)path);
    uint8_t buf[1024];
    bool ok = true;
    for (uint32_t done = 0; ok && done < bytes; done += sizeof(buf)) {
        memset(buf, 0, sizeof(buf));
        if (bytes == 819200 && done < 0x1000) {
            if (done < 0x800) {
                /* the map, twice */
                for (size_t i = 0; i < sizeof(s_e_map) / sizeof(s_e_map[0]); i++) {
                    buf[s_e_map[i].at] = s_e_map[i].value;
                }
                buf[0x18] = (uint8_t)id;
                buf[0x19] = (uint8_t)(id >> 8);
                buf[0] = zone_check(buf, sizeof(buf));
            } else {
                for (size_t i = 0; i < sizeof(s_e_root) / sizeof(s_e_root[0]); i++) {
                    uint32_t at = 0x800 + s_e_root[i].at;
                    if (at >= done && at < done + sizeof(buf)) {
                        buf[at - done] = s_e_root[i].value;
                    }
                }
            }
        }
        uint32_t n = bytes - done < sizeof(buf) ? bytes - done : (uint32_t)sizeof(buf);
        ok = fwrite(buf, 1, n, f) == n;
    }
    return fclose(f) == 0 && ok;
}

bool arc_floppy_dirty(void)
{
    for (int i = 0; i < ARC_FLOPPIES; i++) {
        if (floppies[i].any_dirty) {
            return true;
        }
    }
    return false;
}

void arc_floppy_flush(void)
{
    for (int i = 0; i < ARC_FLOPPIES; i++) {
        flush_drive(&floppies[i]);
    }
}

void arc_floppy_status(arc_floppy_status_t *s)
{
    s->light = floppy_light;
    for (int i = 0; i < ARC_FLOPPIES; i++) {
        s->reads[i] = floppies[i].reads;
        s->writes[i] = floppies[i].writes;
        s->track[i] = (uint8_t)floppies[i].head;
    }
}

