/* NX300M SRW develop stage. See srw_develop.h for the colour
 * path, cache/export contracts and fallback policy. Decode itself
 * is srw.c's; this file only adds MakerNote/EXIF parsing on the
 * decoder's reader, demosaic, the shared display stage, the
 * linear preview cache and the single-pass band JPEG export. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#include "srw_develop.h"
#include "../../../runtime/nx_texture.h"
#include "srw_jpeg_libjpeg.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#ifndef _WIN32
#include <sys/file.h>
#endif
#if defined(__linux__)
#include <sys/syscall.h>
#endif

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#endif

/* ------------------------------------------------------------------ */
/* small helpers                                                     */
/* ------------------------------------------------------------------ */

static uint16_t rd16e(const uint8_t *p, int le) {
    return le ? (uint16_t)(p[0] | ((uint16_t)p[1] << 8))
              : (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static uint32_t rd32e(const uint8_t *p, int le) {
    if (le)
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
               ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static void wr16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static void wr32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t type_size(uint16_t type) {
    switch (type) {
    case 1: case 2: case 6: case 7: return 1;
    case 3: case 8: return 2;
    case 4: case 9: case 11: case 13: return 4;
    case 5: case 10: case 12: return 8;
    default: return 0;
    }
}
static float clampf01(float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}
static int read_at(const srw_decoder *decoder, uint64_t offset,
                   void *buffer, size_t length) {
    if (offset > decoder->reader.size ||
        (uint64_t)length > decoder->reader.size - offset)
        return -1;
    return decoder->reader.read_at(decoder->reader.ctx, offset, buffer,
                                   length);
}

/* Orientation point/dimension maps (EXIF 1..8). Sensor-oriented
 * small image (sw x sh) -> display-oriented (dw x dh). */
static int orient_transposed(uint32_t orientation) {
    return orientation >= 5 && orientation <= 8;
}
static void orient_dims(uint32_t sw, uint32_t sh, uint32_t orientation,
                        uint32_t *dw, uint32_t *dh) {
    if (orient_transposed(orientation)) { *dw = sh; *dh = sw; }
    else { *dw = sw; *dh = sh; }
}
static void orient_map(uint32_t x, uint32_t y, uint32_t sw, uint32_t sh,
                       uint32_t orientation, uint32_t *dx, uint32_t *dy) {
    switch (orientation) {
    case 2: *dx = sw - 1 - x; *dy = y; break;
    case 3: *dx = sw - 1 - x; *dy = sh - 1 - y; break;
    case 4: *dx = x; *dy = sh - 1 - y; break;
    case 5: *dx = y; *dy = x; break;
    case 6: *dx = sh - 1 - y; *dy = x; break;
    case 7: *dx = sh - 1 - y; *dy = sw - 1 - x; break;
    case 8: *dx = y; *dy = sw - 1 - x; break;
    default: *dx = x; *dy = y; break;
    }
}
/* Inverse of orient_map (display -> sensor), for crop corners. */
static void orient_unmap(uint32_t dx, uint32_t dy, uint32_t sw,
                         uint32_t sh, uint32_t orientation,
                         uint32_t *x, uint32_t *y) {
    switch (orientation) {
    case 2: *x = sw - 1 - dx; *y = dy; break;
    case 3: *x = sw - 1 - dx; *y = sh - 1 - dy; break;
    case 4: *x = dx; *y = sh - 1 - dy; break;
    case 5: *x = dy; *y = dx; break;
    case 6: *x = dy; *y = sh - 1 - dx; break;
    case 7: *x = sw - 1 - dy; *y = sh - 1 - dx; break;
    case 8: *x = sw - 1 - dy; *y = dx; break;
    default: *x = dx; *y = dy; break;
    }
}

void srw_develop_crop_rect(uint32_t effective_width,
                           uint32_t effective_height,
                           uint32_t orientation, int crop,
                           uint32_t *sensor_x, uint32_t *sensor_y,
                           uint32_t *sensor_width, uint32_t *sensor_height) {
    uint32_t dw, dh, cw, ch, dx, dy, x0, y0, x1, y1, sx, sy;
    orient_dims(effective_width, effective_height, orientation, &dw, &dh);
    cw = dw; ch = dh;
    if (crop == SRW_CROP_65_24) {
        if ((uint64_t)cw * 24 / 65 < ch) ch = (uint32_t)((uint64_t)cw * 24 / 65);
        else cw = (uint32_t)((uint64_t)ch * 65 / 24);
    } else if (crop == SRW_CROP_4_3) {
        if ((uint64_t)cw * 3 / 4 < ch) ch = (uint32_t)((uint64_t)cw * 3 / 4);
        else cw = (uint32_t)((uint64_t)ch * 4 / 3);
    } else if (crop == SRW_CROP_1_1) {
        cw = ch = dw < dh ? dw : dh;
    }
    if (cw > dw) cw = dw;
    if (ch > dh) ch = dh;
    if (cw < 16) cw = dw < 16 ? dw : 16;
    if (ch < 16) ch = dh < 16 ? dh : 16;
    dx = (dw - cw) / 2;
    dy = (dh - ch) / 2;
    orient_unmap(dx, dy, effective_width, effective_height, orientation,
                 &x0, &y0);
    orient_unmap(dx + cw - 1, dy + ch - 1, effective_width,
                 effective_height, orientation, &x1, &y1);
    sx = x0 < x1 ? x0 : x1;
    sy = y0 < y1 ? y0 : y1;
    *sensor_width = (x0 > x1 ? x0 : x1) - sx + 1;
    *sensor_height = (y0 > y1 ? y0 : y1) - sy + 1;
    /* JPEG 4:2:0 needs even dimensions; shrink, keep top-left. */
    *sensor_width &= ~1u;
    *sensor_height &= ~1u;
    if (!*sensor_width) *sensor_width = 2;
    if (!*sensor_height) *sensor_height = 2;
    if (sx + *sensor_width > effective_width)
        *sensor_width = effective_width - sx;
    if (sy + *sensor_height > effective_height)
        *sensor_height = effective_height - sy;
    *sensor_width &= ~1u;
    *sensor_height &= ~1u;
    *sensor_x = sx;
    *sensor_y = sy;
}

/* ------------------------------------------------------------------ */
/* metadata: captures, shooting info, MakerNote colour data          */
/* ------------------------------------------------------------------ */

#define DEV_CAP_MAX_DATA 128
#define DEV_CAP_IFD0 16
#define DEV_CAP_EXIF 40
#define DEV_CAP_GPS 16

typedef struct {
    uint16_t tag, type;
    uint32_t count;
    uint32_t len;              /* captured bytes (<= DEV_CAP_MAX_DATA) */
    uint8_t data[DEV_CAP_MAX_DATA];
} cap_tag;

typedef struct {
    int le;
    cap_tag ifd0[DEV_CAP_IFD0]; uint32_t n_ifd0;
    cap_tag exif[DEV_CAP_EXIF]; uint32_t n_exif;
    cap_tag gps[DEV_CAP_GPS];   uint32_t n_gps;
    int has_gps;
    srw_color_info color;
    srw_shooting_info shooting;
} dev_meta;

static const cap_tag *cap_find(const cap_tag *caps, uint32_t n,
                               uint16_t tag) {
    uint32_t i;
    for (i = 0; i < n; i++)
        if (caps[i].tag == tag) return &caps[i];
    return NULL;
}

enum { DEV_IFD_IFD0 = 0, DEV_IFD_EXIF = 1, DEV_IFD_GPS = 2 };
static int cap_wanted(int which, uint16_t tag) {
    if (which == DEV_IFD_GPS) return tag <= 31;
    if (which == DEV_IFD_IFD0) {
        switch (tag) {
        case 271: case 272: case 274: case 282: case 283: case 296:
        case 305: case 306: case 315: return 1;
        default: return 0;
        }
    }
    switch (tag) {
    case 33434: case 33437: case 34850: case 34855: case 36864:
    case 36867: case 36868: case 37377: case 37378: case 37379:
    case 37380: case 37381: case 37383: case 37384: case 37385:
    case 37386: case 40960: case 40962: case 40963: case 41486:
    case 41487: case 41488: case 41728: case 41730: case 41731:
    case 41985: case 41986: case 41987: case 41989: case 41990:
    case 42033: case 42034: case 42035: return 1;
    default: return 0;
    }
}

typedef struct {
    uint32_t exif_off, gps_off, mn_off, mn_count;
} dev_ifd_ptrs;

/* Parse one TIFF IFD, capturing wanted tags. Tolerant: any failure
 * simply stops capture (fallbacks apply). */
static void parse_ifd(const srw_decoder *decoder, int le, uint32_t off,
                      int which, dev_meta *meta, dev_ifd_ptrs *ptrs) {
    uint8_t head[2];
    uint32_t count, i;
    uint8_t *table;
    size_t table_size;
    cap_tag *caps;
    uint32_t *ncaps, capmax;

    if (which == DEV_IFD_IFD0) { caps = meta->ifd0; ncaps = &meta->n_ifd0; capmax = DEV_CAP_IFD0; }
    else if (which == DEV_IFD_EXIF) { caps = meta->exif; ncaps = &meta->n_exif; capmax = DEV_CAP_EXIF; }
    else { caps = meta->gps; ncaps = &meta->n_gps; capmax = DEV_CAP_GPS; }

    if (read_at(decoder, off, head, 2)) return;
    count = rd16e(head, le);
    if (!count || count > 512) return;
    table_size = 2 + (size_t)count * 12 + 4;
    table = (uint8_t *)malloc(table_size);
    if (!table) return;
    if (read_at(decoder, off, table, table_size)) { free(table); return; }

    for (i = 0; i < count; i++) {
        const uint8_t *e = table + 2 + (size_t)i * 12;
        uint16_t tag = rd16e(e, le), type = rd16e(e + 2, le);
        uint32_t cnt = rd32e(e + 4, le), val = rd32e(e + 8, le);
        uint32_t unit = type_size(type);
        uint64_t total;
        if (ptrs) {
            if (tag == 34665 && unit == 4) ptrs->exif_off = val;
            if (tag == 34853 && unit == 4) ptrs->gps_off = val;
            if (tag == 0x927C) {
                ptrs->mn_count = cnt;
                ptrs->mn_off = (type == 7 && cnt > 4) ? val : 0;
            }
        }
        if (!unit || !cap_wanted(which, tag)) continue;
        total = (uint64_t)unit * cnt;
        if (total > DEV_CAP_MAX_DATA || *ncaps >= capmax) continue;
        {
            cap_tag *c = &caps[*ncaps];
            memset(c, 0, sizeof(*c));
            c->tag = tag; c->type = type; c->count = cnt;
            c->len = (uint32_t)total;
            if (total <= 4) memcpy(c->data, e + 8, (size_t)total);
            else if (read_at(decoder, val, c->data, (size_t)total)) continue;
            (*ncaps)++;
        }
    }
    free(table);
}

/* Samsung MakerNote directory at the 0x927C offset: entries are a
 * TIFF-like IFD in the file endianness, value offsets relative to
 * the MakerNote base. Decodes 0xa020 key, 0xa021 WB, 0xa028 black
 * and 0xa032 colour matrix exactly as LibRaw's samsung.cpp does. */
static void parse_makernote_color(const srw_decoder *decoder, int le,
                                  uint32_t base, srw_color_info *color) {
    static const double rgb_argb[3][3] = {
        {1.39828313770000, -0.3982830047, 9.64980900741708E-8},
        {6.09219200572997E-8, 0.9999999809, 1.33230799934103E-8},
        {2.17237099975343E-8, -0.0429383201, 1.04293828050000}};
    uint32_t key[11];
    uint32_t raw_wb[4], raw_black[4];
    int32_t raw_mat[9];
    int have_key = 0, have_wb = 0, have_black = 0, have_mat = 0;
    uint8_t head[2];
    uint32_t count, i;

    memset(key, 0, sizeof(key));
    memset(raw_wb, 0, sizeof(raw_wb));
    memset(raw_black, 0, sizeof(raw_black));
    memset(raw_mat, 0, sizeof(raw_mat));
    if (!base || read_at(decoder, base, head, 2)) return;
    count = rd16e(head, le);
    if (!count || count > 512) return;
    for (i = 0; i < count; i++) {
        uint8_t entry[12];
        uint16_t tag, type;
        uint32_t cnt, val, unit, total, need, got = 0;
        uint8_t buf[44];
        uint32_t want = 0;
        uint32_t j;
        if (read_at(decoder, (uint64_t)base + 2 + (uint64_t)i * 12,
                    entry, 12))
            return;
        tag = rd16e(entry, le); type = rd16e(entry + 2, le);
        cnt = rd32e(entry + 4, le); val = rd32e(entry + 8, le);
        unit = type_size(type);
        if (!unit) continue;
        total = unit * cnt;
        if (tag == 0xa020 && cnt >= 11 && total >= 44) want = 44;
        else if (tag == 0xa021 && cnt >= 4 && total >= 16) want = 16;
        else if (tag == 0xa028 && cnt >= 4 && total >= 16) want = 16;
        else if (tag == 0xa032 && cnt >= 9 && total >= 36) want = 36;
        else continue;
        need = want;
        if (total <= 4) {
            memcpy(buf, entry + 8, total < need ? total : need);
            got = total < need ? total : need;
        } else {
            if (read_at(decoder, (uint64_t)base + val, buf, need))
                continue;
            got = need;
        }
        if (got < want) continue;
        if (tag == 0xa020) {
            for (j = 0; j < 11; j++) key[j] = rd32e(buf + 4 * j, le);
            have_key = 1;
        } else if (tag == 0xa021) {
            for (j = 0; j < 4; j++) raw_wb[j] = rd32e(buf + 4 * j, le);
            have_wb = 1;
        } else if (tag == 0xa028) {
            for (j = 0; j < 4; j++)
                raw_black[j] = (uint32_t)(int32_t)rd32e(buf + 4 * j, le);
            have_black = 1;
        } else {
            for (j = 0; j < 9; j++)
                raw_mat[j] = (int32_t)rd32e(buf + 4 * j, le);
            have_mat = 1;
        }
    }
    if (!have_key) return;

    if (have_wb) {
        uint32_t rgbb[4], cam_mul[4];
        int ok = 1;
        for (i = 0; i < 4; i++) {
            rgbb[i] = raw_wb[i] - key[i];
            if (rgbb[i] > 65536u) ok = 0;
        }
        /* LibRaw: cam_mul[RGGB_2_RGBG(c)] = value[c], c ^ (c >> 1). */
        for (i = 0; i < 4; i++) cam_mul[i ^ (i >> 1)] = rgbb[i];
        if (ok && cam_mul[1] && cam_mul[0] && cam_mul[2] &&
            cam_mul[0] < 8 * cam_mul[1] && cam_mul[2] < 8 * cam_mul[1] &&
            cam_mul[1] < 8 * cam_mul[0] && cam_mul[1] < 8 * cam_mul[2]) {
            color->wb_gain[0] = (float)cam_mul[0] / (float)cam_mul[1];
            color->wb_gain[1] = 1.0f;
            color->wb_gain[2] = (float)cam_mul[2] / (float)cam_mul[1];
            memcpy(color->wb_raw_rggb, rgbb, sizeof(rgbb));
            color->has_camera_wb = 1;
        }
    }
    if (have_black) {
        int32_t rgbb[4], cb[4];
        int ok = 1;
        for (i = 0; i < 4; i++) {
            rgbb[i] = (int32_t)raw_black[i] - (int32_t)key[i];
            if (rgbb[i] < 0 || rgbb[i] > 4095) ok = 0;
        }
        if (ok) {
            for (i = 0; i < 4; i++) cb[i ^ (i >> 1)] = rgbb[i];
            color->black[0] = (float)cb[0];
            color->black[1] = 0.5f * (float)(cb[1] + cb[3]);
            color->black[2] = (float)cb[2];
            color->has_camera_black = 1;
        }
    }
    if (have_mat) {
        double cam[9];
        int ok = 1;
        for (i = 0; i < 9; i++) {
            uint32_t s = (uint32_t)raw_mat[i] + key[i];
            int32_t lo = (int16_t)(s & 0xffffu);
            if (lo < -4096 || lo > 4096) ok = 0;
            cam[i] = (double)lo / 256.0;
        }
        if (ok) {
            /* rows must sum to ~1 (LibRaw matrix rows do) */
            for (i = 0; i < 3; i++) {
                double sum = cam[3 * i] + cam[3 * i + 1] + cam[3 * i + 2];
                if (sum < 0.9 || sum > 1.1) ok = 0;
            }
        }
        if (ok) {
            uint32_t r, c, k;
            for (i = 0; i < 9; i++) color->a_rgb_cam[i] = (float)cam[i];
            for (r = 0; r < 3; r++)
                for (c = 0; c < 3; c++) {
                    double v = 0;
                    for (k = 0; k < 3; k++) v += rgb_argb[r][k] * cam[k * 3 + c];
                    color->matrix[r * 3 + c] = (float)v;
                }
            color->has_camera_matrix = 1;
        }
    }
}

static double cap_rational_at(const cap_tag *cap, int le, uint32_t off) {
    uint32_t num, den;
    if (!cap || cap->len < off + 8) return 0;
    num = rd32e(cap->data + off, le);
    den = rd32e(cap->data + off + 4, le);
    return den ? (double)num / (double)den : 0;
}
static double cap_rational(const cap_tag *cap, int le, int is_signed) {
    uint32_t num, den;
    if (!cap || cap->len < 8) return 0;
    if (is_signed) {
        int32_t n = (int32_t)rd32e(cap->data, le);
        int32_t d = (int32_t)rd32e(cap->data + 4, le);
        return d ? (double)n / (double)d : 0;
    }
    num = rd32e(cap->data, le); den = rd32e(cap->data + 4, le);
    return den ? (double)num / (double)den : 0;
}
static void fill_shooting(dev_meta *meta, const srw_info *info) {
    srw_shooting_info *s = &meta->shooting;
    const cap_tag *c;
    memset(s, 0, sizeof(*s));
    s->orientation = info->orientation;
    c = cap_find(meta->exif, meta->n_exif, 36867);
    if (!c) c = cap_find(meta->ifd0, meta->n_ifd0, 306);
    if (c) {
        size_t n = c->len < sizeof(s->datetime) - 1 ? c->len
                                                    : sizeof(s->datetime) - 1;
        memcpy(s->datetime, c->data, n);
        s->datetime[n] = '\0';
    }
    s->exposure_time = cap_rational(cap_find(meta->exif, meta->n_exif, 33434), meta->le, 0);
    s->f_number = cap_rational(cap_find(meta->exif, meta->n_exif, 33437), meta->le, 0);
    s->focal_length_mm = cap_rational(cap_find(meta->exif, meta->n_exif, 37386), meta->le, 0);
    c = cap_find(meta->exif, meta->n_exif, 34855);
    if (c && c->len >= 2) s->iso = rd16e(c->data, meta->le);
    {
        const cap_tag *la = cap_find(meta->gps, meta->n_gps, 2);
        const cap_tag *la_r = cap_find(meta->gps, meta->n_gps, 1);
        const cap_tag *lo = cap_find(meta->gps, meta->n_gps, 4);
        const cap_tag *lo_r = cap_find(meta->gps, meta->n_gps, 3);
        if (la && la->len >= 24 && lo && lo->len >= 24) {
            /* DMS: three rationals (deg, min, sec) at +0/+8/+16. */
            double latv = cap_rational_at(la, meta->le, 0) +
                          cap_rational_at(la, meta->le, 8) / 60.0 +
                          cap_rational_at(la, meta->le, 16) / 3600.0;
            double lonv = cap_rational_at(lo, meta->le, 0) +
                          cap_rational_at(lo, meta->le, 8) / 60.0 +
                          cap_rational_at(lo, meta->le, 16) / 3600.0;
            if (la_r && la_r->len >= 1 && la_r->data[0] == 'S') latv = -latv;
            if (lo_r && lo_r->len >= 1 && lo_r->data[0] == 'W') lonv = -lonv;
            s->gps_present = 1;
            s->gps_latitude = latv;
            s->gps_longitude = lonv;
        }
    }
}

static void dev_meta_init(dev_meta *meta) {
    int i;
    memset(meta, 0, sizeof(*meta));
    meta->le = 1;
    meta->color.wb_gain[0] = meta->color.wb_gain[1] =
        meta->color.wb_gain[2] = 1.0f;
    for (i = 0; i < 9; i++) {
        meta->color.matrix[i] = 0;
        meta->color.a_rgb_cam[i] = 0;
    }
    meta->color.matrix[0] = meta->color.matrix[4] =
        meta->color.matrix[8] = 1.0f;
    meta->color.a_rgb_cam[0] = meta->color.a_rgb_cam[4] =
        meta->color.a_rgb_cam[8] = 1.0f;
}

static void dev_meta_read(const srw_decoder *decoder, dev_meta *meta) {
    uint8_t header[8];
    dev_ifd_ptrs ptrs;
    const srw_info *info = &decoder->info;
    memset(&ptrs, 0, sizeof(ptrs));
    dev_meta_init(meta);
    if (read_at(decoder, 0, header, 8)) { fill_shooting(meta, info); return; }
    if (header[0] == 'I' && header[1] == 'I') meta->le = 1;
    else if (header[0] == 'M' && header[1] == 'M') meta->le = 0;
    else { fill_shooting(meta, info); return; }
    {
        uint32_t ifd0 = rd32e(header + 4, meta->le);
        if (ifd0) parse_ifd(decoder, meta->le, ifd0, DEV_IFD_IFD0, meta, &ptrs);
    }
    if (ptrs.exif_off)
        parse_ifd(decoder, meta->le, ptrs.exif_off, DEV_IFD_EXIF, meta, &ptrs);
    if (ptrs.gps_off) {
        meta->has_gps = 1;
        parse_ifd(decoder, meta->le, ptrs.gps_off, DEV_IFD_GPS, meta, NULL);
        if (!meta->n_gps) meta->has_gps = 0;
    }
    if (ptrs.mn_off)
        parse_makernote_color(decoder, meta->le, ptrs.mn_off, &meta->color);
    fill_shooting(meta, info);
}

int srw_color_info_read(const srw_decoder *decoder, srw_color_info *out) {
    dev_meta meta;
    if (!decoder || !out) return SRW_INVALID;
    dev_meta_read(decoder, &meta);
    *out = meta.color;
    return SRW_OK;
}
int srw_shooting_info_read(const srw_decoder *decoder,
                           srw_shooting_info *out) {
    dev_meta meta;
    if (!decoder || !out) return SRW_INVALID;
    dev_meta_read(decoder, &meta);
    *out = meta.shooting;
    return SRW_OK;
}

/* ------------------------------------------------------------------ */
/* display stage                                                     */
/* ------------------------------------------------------------------ */

void srw_develop_params_init(srw_develop_params *params) {
    if (!params) return;
    memset(params, 0, sizeof(*params));
    params->strength = 100;
    params->crop = SRW_CROP_ORIGINAL;
    params->band_rows = 128;
    params->quality = 90;
    params->chroma_smooth = 1;
}

int srw_develop_params_validate(const srw_develop_params *params) {
    uint32_t i;
    if (!params) return SRW_DEV_BAD_PARAMS;
    if (params->strength > 100) return SRW_DEV_BAD_PARAMS;
    if (!nx_tex_valid(params->texture)) return SRW_DEV_BAD_PARAMS;
    if (nx_tex_spatial(params->texture) &&
        (!params->texture_map || !params->texture_width || !params->texture_height))
        return SRW_DEV_BAD_PARAMS;
    for (i = 0; i < SRW_TUNE_FIELDS; i++)
        if (params->tune[i] < -10 || params->tune[i] > 10)
            return SRW_DEV_BAD_PARAMS;
    if (params->crop < 0 || params->crop > SRW_CROP_1_1)
        return SRW_DEV_BAD_PARAMS;
    if (params->band_rows < 32 || params->band_rows > 512 ||
        (params->band_rows & 15u))
        return SRW_DEV_BAD_PARAMS;
    if (params->quality < 1 || params->quality > 100)
        return SRW_DEV_BAD_PARAMS;
    if (params->lut_table && !srw_lut3d_validate(params->lut_table))
        return SRW_DEV_BAD_PARAMS;
    return SRW_DEV_OK;
}

void srw_develop_ctx_init(srw_develop_ctx *ctx) {
    uint32_t i;
    if (!ctx) return;
    for (i = 0; i <= 4096; i++) {
        double x = (double)i / 4096.0;
        double y = x <= 0.0031308 ? 12.92 * x
                                  : 1.055 * pow(x, 1.0 / 2.4) - 0.055;
        ctx->gamma_lut[i] = (float)y;
    }
}

static float gamma_apply(const srw_develop_ctx *ctx, float linear) {
    float pos, frac;
    uint32_t idx;
    linear = clampf01(linear);
    pos = linear * 4096.0f;
    idx = (uint32_t)pos;
    if (idx >= 4096) return ctx->gamma_lut[4096];
    frac = pos - (float)idx;
    return ctx->gamma_lut[idx] +
           (ctx->gamma_lut[idx + 1] - ctx->gamma_lut[idx]) * frac;
}

/* RGB at one grid point, in the same channel order as the D4 planes. */
typedef struct { double rgb[3]; } dev_node;

static inline void lut3d_sample(const uint16_t *table, const dev_node *nodes, const float rgb[3],
                         float marked[3]) {
    uint32_t base[3];
    float frac[3];
    int c;
    double acc[3] = {0, 0, 0};
    for (c = 0; c < 3; c++) {
        float v = clampf01(rgb[c]) * 8.0f;
        uint32_t b = (uint32_t)v;
        if (b > 7) b = 7;
        base[c] = b;
        frac[c] = v - (float)b;
        if (frac[c] < 0) frac[c] = 0;
        if (frac[c] > 1) frac[c] = 1;
    }
    /* D4 strides are 81, 9 and 1. The red/green products are
     * identical on the two blue slices. Keep the sum order and
     * round each corner weight to float before double accumulation. */
    const uint32_t first = base[0] * 81 + base[1] * 9 + base[2];
    const float rg[4] = {
        (1 - frac[0]) * (1 - frac[1]), frac[0] * (1 - frac[1]),
        (1 - frac[0]) * frac[1], frac[0] * frac[1]
    };
    static const uint8_t offset[4] = {0, 81, 9, 90};
    for (int blue = 0; blue < 2; blue++) {
        float bw = blue ? frac[2] : 1 - frac[2];
        for (int k = 0; k < 4; k++) {
            uint32_t idx = first + blue + offset[k];
            double w = rg[k] * bw;
            if (nodes) {
                acc[0] += w * nodes[idx].rgb[0];
                acc[1] += w * nodes[idx].rgb[1];
                acc[2] += w * nodes[idx].rgb[2];
            } else {
                acc[0] += w * (double)table[idx];
                acc[1] += w * (double)table[730 + idx];
                acc[2] += w * (double)table[1460 + idx];
            }
        }
    }
    for (c = 0; c < 3; c++) marked[c] = (float)(acc[c] / 1023.0);
}

void srw_develop_ctx_apply_display(const srw_develop_ctx *ctx,
                                   const srw_develop_params *params,
                                   const float linear_rgb[3],
                                   float display_rgb[3]) {
    float rgb[3];
    for (int c = 0; c < 3; c++) rgb[c] = gamma_apply(ctx, linear_rgb[c]);
    srw_develop_grade_srgb(params,rgb,display_rgb);
}

static inline int dev_has_tune(const srw_develop_params *params) {
    for (int c = 0; c < SRW_TUNE_FIELDS; ++c)
        if (params->tune[c]) return 1;
    return 0;
}

typedef struct {
    float contrast, bright, shadows, highlights, sat;
    float r_add, g_add, b_add;
} dev_tune_vals;

static inline void dev_tune_make(const srw_develop_params *params,
                                 dev_tune_vals *t) {
    t->contrast = 1.0f + 0.05f * (float)params->tune[SRW_TUNE_CONTRAST];
    t->bright = 0.02f * (float)params->tune[SRW_TUNE_BRIGHTNESS];
    t->shadows = 0.02f * (float)params->tune[SRW_TUNE_SHADOWS];
    t->highlights = 0.02f * (float)params->tune[SRW_TUNE_HIGHLIGHTS];
    t->sat = 1.0f + 0.05f * (float)params->tune[SRW_TUNE_SATURATION];
    t->r_add = 0.01f * (float)params->tune[SRW_TUNE_TEMPERATURE] +
               0.005f * (float)params->tune[SRW_TUNE_TINT];
    t->g_add = -0.01f * (0.2126f - 0.0722f) / 0.7152f *
                   (float)params->tune[SRW_TUNE_TEMPERATURE] -
               0.005f * (0.2126f + 0.0722f) / 0.7152f *
                   (float)params->tune[SRW_TUNE_TINT];
    t->b_add = -0.01f * (float)params->tune[SRW_TUNE_TEMPERATURE] +
               0.005f * (float)params->tune[SRW_TUNE_TINT];
}

/* Variant for row/batch callers that prepared the tune constants once. */
static inline void grade_srgb_vals(const srw_develop_params *params,
                                   const dev_node *nodes, float strength,
                                   int any_tune, const dev_tune_vals *tv,
                                   const float base[3], float display_rgb[3]) {
    float rgb[3] = {base[0],base[1],base[2]};
    int c;
    if (params->bake && strength) {
        uint8_t px[3];
        for (c=0;c<3;c++) px[c]=(uint8_t)(clampf01(rgb[c])*255.f+0.5f);
        bake_lut_apply(params->bake,px,1);
        for (c=0;c<3;c++) rgb[c]=px[c]*(1.f/255.f);
    } else if (params->lut_table && strength) {
        float marked[3];
        lut3d_sample(params->lut_table, nodes, rgb, marked);
        for (c = 0; c < 3; c++)
            rgb[c] = rgb[c] + (marked[c] - rgb[c]) * strength;
    }
    if (any_tune) {
        float y = 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
        float low = (1.0f - y) * (1.0f - y), high = y * y;
        float tone = (y - 0.5f) * tv->contrast +
                     0.5f + tv->bright +
                     tv->shadows * low +
                     tv->highlights * high;
        float sat = tv->sat;
        for (c = 0; c < 3; c++) rgb[c] = tone + (rgb[c] - y) * sat;
        rgb[0] += tv->r_add;
        rgb[1] += tv->g_add;
        rgb[2] += tv->b_add;
    }
    for (c = 0; c < 3; c++) display_rgb[c] = clampf01(rgb[c]);
}

static inline void grade_srgb(const srw_develop_params *params, const dev_node *nodes,
                              float strength, int any_tune,
                              const float base[3], float display_rgb[3]) {
    float rgb[3] = {base[0],base[1],base[2]};
    int c;
    if (params->bake && strength) {
        uint8_t px[3];
        for (c=0;c<3;c++) px[c]=(uint8_t)(clampf01(rgb[c])*255.f+0.5f);
        bake_lut_apply(params->bake,px,1);
        for (c=0;c<3;c++) rgb[c]=px[c]*(1.f/255.f);
    } else if (params->lut_table && strength) {
        float marked[3];
        lut3d_sample(params->lut_table, nodes, rgb, marked);
        for (c = 0; c < 3; c++)
            rgb[c] = rgb[c] + (marked[c] - rgb[c]) * strength;
    }
    if (any_tune) {
        /* Same formulae as lut_tune.h nx_tune_table, per pixel. */
        float y = 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
        float low = (1.0f - y) * (1.0f - y), high = y * y;
        float tone = (y - 0.5f) * (1.0f + 0.05f * (float)params->tune[SRW_TUNE_CONTRAST]) +
                     0.5f + 0.02f * (float)params->tune[SRW_TUNE_BRIGHTNESS] +
                     0.02f * (float)params->tune[SRW_TUNE_SHADOWS] * low +
                     0.02f * (float)params->tune[SRW_TUNE_HIGHLIGHTS] * high;
        float sat = 1.0f + 0.05f * (float)params->tune[SRW_TUNE_SATURATION];
        for (c = 0; c < 3; c++) rgb[c] = tone + (rgb[c] - y) * sat;
        rgb[0] += 0.01f * (float)params->tune[SRW_TUNE_TEMPERATURE] +
                  0.005f * (float)params->tune[SRW_TUNE_TINT];
        rgb[1] += -0.01f * (0.2126f - 0.0722f) / 0.7152f *
                      (float)params->tune[SRW_TUNE_TEMPERATURE] -
                  0.005f * (0.2126f + 0.0722f) / 0.7152f *
                      (float)params->tune[SRW_TUNE_TINT];
        rgb[2] += -0.01f * (float)params->tune[SRW_TUNE_TEMPERATURE] +
                  0.005f * (float)params->tune[SRW_TUNE_TINT];
    }
    for (c = 0; c < 3; c++) display_rgb[c] = clampf01(rgb[c]);
}

void srw_develop_grade_srgb(const srw_develop_params *params,
                            const float base[3], float display_rgb[3]) {
    grade_srgb(params, NULL, (float)params->strength / 100.0f,
               dev_has_tune(params), base, display_rgb);
}

void srw_develop_apply_display(const srw_develop_params *params,
                               const float linear_rgb[3],
                               float display_rgb[3]) {
    srw_develop_ctx ctx;
    srw_develop_ctx_init(&ctx);
    srw_develop_ctx_apply_display(&ctx, params, linear_rgb, display_rgb);
}

/* ------------------------------------------------------------------ */
/* 3D LUT loading                                                    */
/* ------------------------------------------------------------------ */

int srw_lut3d_validate(const uint16_t *table) {
    uint32_t i;
    if (!table) return 0;
    if (table[729] || table[1459] || table[2189]) return 0;
    for (i = 0; i < SRW_LUT3D_WORDS; i++)
        if (table[i] > 1023) return 0;
    return 1;
}

void srw_lut3d_identity(uint16_t table[SRW_LUT3D_WORDS]) {
    uint32_t r, g, b;
    memset(table, 0, SRW_LUT3D_WORDS * sizeof(uint16_t));
    for (r = 0; r < 9; r++)
        for (g = 0; g < 9; g++)
            for (b = 0; b < 9; b++) {
                uint32_t idx = (r * 9 + g) * 9 + b;
                table[idx] = (uint16_t)lrint((double)r / 8.0 * 1023.0);
                table[730 + idx] = (uint16_t)lrint((double)g / 8.0 * 1023.0);
                table[1460 + idx] = (uint16_t)lrint((double)b / 8.0 * 1023.0);
            }
}

int srw_lut3d_load_d4(const char *path, uint16_t table[SRW_LUT3D_WORDS]) {
    FILE *f;
    uint8_t raw[4380];
    uint32_t i;
    if (!path || !table) return SRW_INVALID;
    f = fopen(path, "rb");
    if (!f) return SRW_DEV_IO;
    if (fread(raw, 1, sizeof(raw), f) != sizeof(raw) || fgetc(f) != EOF) {
        fclose(f);
        return SRW_INVALID;
    }
    fclose(f);
    for (i = 0; i < SRW_LUT3D_WORDS; i++)
        table[i] = (uint16_t)(raw[2 * i] | ((uint16_t)raw[2 * i + 1] << 8));
    return srw_lut3d_validate(table) ? SRW_OK : SRW_INVALID;
}

static char *dev_strtok(char *line, char **save) {
#if defined(_WIN32)
    (void)save;
    return strtok(line, " \t\r\n");
#else
    return strtok_r(line, " \t\r\n", save);
#endif
}

static int dev_parse_number(const char *text, double *out) {
    char *end = NULL;
    double v;
    if (!text || !*text) return 0;
    errno = 0;
    v = strtod(text, &end);
    if (end == text || *end || errno == ERANGE || !isfinite(v)) return 0;
    if (v > (double)FLT_MAX || v < -(double)FLT_MAX) return 0;
    *out = v;
    return 1;
}

int srw_lut3d_load_cube(const char *path, uint16_t table[SRW_LUT3D_WORDS]) {
    FILE *f;
    char line[2048];
    uint32_t size = 0, count = 0;
    double low[3] = {0, 0, 0}, high[3] = {1, 1, 1};
    float *values = NULL;
    uint32_t cap = 0, r, g, b;
    int status = SRW_OK;
    if (!path || !table) return SRW_INVALID;
    f = fopen(path, "r");
    if (!f) return SRW_DEV_IO;
    while (fgets(line, sizeof(line), f)) {
        char *hash = strchr(line, '#');
        char *tok[4];
        char *save = NULL, *t;
        int ntok = 0;
        if (hash) *hash = '\0';
        for (t = dev_strtok(line, &save); t && ntok < 4;
             t = dev_strtok(NULL, &save))
            tok[ntok++] = t;
        if (!ntok) continue;
        if (!strcmp(tok[0], "TITLE")) continue;
        if (!strcmp(tok[0], "LUT_1D_SIZE")) { status = SRW_UNSUPPORTED; break; }
        if (!strcmp(tok[0], "LUT_3D_SIZE")) {
            char *end;
            long v;
            if (size || ntok != 2) { status = SRW_INVALID; break; }
            v = strtol(tok[1], &end, 10);
            if (end == tok[1] || *end || v < 2 || v > 65) { status = SRW_LIMIT; break; }
            size = (uint32_t)v;
            cap = size * size * size * 3;
            values = (float *)malloc((size_t)cap * sizeof(float));
            if (!values) { status = SRW_NOMEM; break; }
            continue;
        }
        if (!strcmp(tok[0], "DOMAIN_MIN") || !strcmp(tok[0], "DOMAIN_MAX")) {
            double parsed[3];
            int c;
            if (ntok != 4) { status = SRW_INVALID; break; }
            for (c = 0; c < 3; c++)
                if (!dev_parse_number(tok[c + 1], &parsed[c])) { status = SRW_INVALID; break; }
            if (status) break;
            double *dst = !strcmp(tok[0], "DOMAIN_MIN") ? low : high;
            for (c = 0; c < 3; c++) dst[c] = parsed[c];
            continue;
        }
        if (!size || ntok != 3) { status = SRW_INVALID; break; }
        if (count + 3 > cap) { status = SRW_INVALID; break; }
        {
            double parsed[3];
            int c;
            for (c = 0; c < 3; c++)
                if (!dev_parse_number(tok[c], &parsed[c])) { status = SRW_INVALID; break; }
            if (status) break;
            for (c = 0; c < 3; c++) values[count++] = (float)parsed[c];
        }
    }
    fclose(f);
    if (!status) {
        for (r = 0; r < 3; r++)
            if (!isfinite(low[r]) || !isfinite(high[r]) || !(high[r] > low[r])) {
                status = SRW_INVALID;
                break;
            }
    }
    if (!status && (!size || count != cap)) status = SRW_INVALID;
    if (!status) {
        for (r = 0; r < 9 && !status; r++)
            for (g = 0; g < 9 && !status; g++)
                for (b = 0; b < 9; b++) {
                    double p[3];
                    uint32_t base[3], idx3;
                    double frac[3], acc3[3] = {0, 0, 0};
                    int c, dr, dg, db;
                    p[0] = (double)r / 8.0; p[1] = (double)g / 8.0;
                    p[2] = (double)b / 8.0;
                    for (c = 0; c < 3; c++) {
                        double coord = (p[c] - low[c]) / (high[c] - low[c]) *
                                         (double)(size - 1);
                        if (coord < 0) coord = 0;
                        if (coord > (double)(size - 1)) coord = (double)(size - 1);
                        base[c] = (uint32_t)coord;
                        if (base[c] > size - 2) base[c] = size - 2;
                        frac[c] = coord - (double)base[c];
                    }
                    for (db = 0; db <= 1; db++)
                        for (dg = 0; dg <= 1; dg++)
                            for (dr = 0; dr <= 1; dr++) {
                                double w = (dr ? frac[0] : 1 - frac[0]) *
                                           (dg ? frac[1] : 1 - frac[1]) *
                                           (db ? frac[2] : 1 - frac[2]);
                                const float *src =
                                    &values[(((base[2] + db) * size +
                                               (base[1] + dg)) * size +
                                              (base[0] + dr)) * 3];
                                for (c = 0; c < 3; c++) acc3[c] += w * src[c];
                            }
                    idx3 = (r * 9 + g) * 9 + b;
                    for (c = 0; c < 3; c++) {
                        double v = acc3[c] < 0 ? 0 : acc3[c] > 1 ? 1 : acc3[c];
                        table[c * 730 + idx3] =
                            (uint16_t)floor(v * 1023.0 + 1e-9);
                    }
                }
        table[729] = table[1459] = table[2189] = 0;
    }
    free(values);
    return status ? status : SRW_OK;
}

/* ------------------------------------------------------------------ */
/* demosaic + linear conversion (shared by cache and export)         */
/* ------------------------------------------------------------------ */

typedef struct dev_stream dev_stream;
typedef int (*dev_row_fn)(void *ctx, dev_stream *st, uint32_t ey,
                          const float *raw_rgb);

struct dev_stream {
    float inv_white;
    srw_color_info color;
    uint8_t pattern[4];      /* full-frame raster codes 0=R,1=G,2=B */
    uint32_t eff_left, eff_top, eff_w, eff_h;
    uint16_t *ring[3];
    float *rgb_row;          /* eff_w * 3 demosaiced raw samples */
    int status;              /* SRW_* / SRW_DEV_* failure, 0 = ok */
    int cancelled;
    srw_cancel_fn cancel;
    void *cancel_ctx;
    dev_row_fn on_row;
    void *mode_ctx;
    /* Optional export window in eff-relative coords. Rows and columns
     * outside it skip demosaic; decoder reads, cancel ticks and callback
     * order stay unchanged. Zero active means full frame (preview). */
    int active;
    uint32_t active_x0, active_x1, active_y0, active_y1;
};

static int dev_stream_init(dev_stream *st, const srw_decoder *decoder,
                           const srw_color_info *color,
                           srw_cancel_fn cancel, void *cancel_ctx,
                           dev_row_fn on_row, void *mode_ctx) {
    const srw_info *info = &decoder->info;
    uint32_t i, counts[4] = {0, 0, 0, 0};
    memset(st, 0, sizeof(*st));
    st->inv_white = info->white_level ? 1.0f / (float)info->white_level : 0.0f;
    st->color = *color;
    st->eff_left = info->effective_left;
    st->eff_top = info->effective_top;
    st->eff_w = info->effective_width;
    st->eff_h = info->effective_height;
    st->cancel = cancel;
    st->cancel_ctx = cancel_ctx;
    st->on_row = on_row;
    st->mode_ctx = mode_ctx;
    if (info->height == 3714 && info->make[0] &&
        (info->make[0] == 'S' || info->make[0] == 's') &&
        (info->make[1] == 'A' || info->make[1] == 'a')) {
        /* Samsung 3714-row readout: post-transpose GRBG. */
        st->pattern[0] = 1; st->pattern[1] = 0;
        st->pattern[2] = 2; st->pattern[3] = 1;
    } else {
        if (!info->has_cfa || info->cfa_repeat_cols != 2 ||
            info->cfa_repeat_rows != 2)
            return SRW_UNSUPPORTED;
        st->pattern[0] = info->cfa_pattern[0];
        st->pattern[1] = info->cfa_pattern[2];
        st->pattern[2] = info->cfa_pattern[1];
        st->pattern[3] = info->cfa_pattern[3];
    }
    for (i = 0; i < 4; i++) {
        if (st->pattern[i] > 2) return SRW_UNSUPPORTED;
        counts[st->pattern[i]]++;
    }
    if (counts[0] != 1 || counts[1] != 2 || counts[2] != 1)
        return SRW_UNSUPPORTED;
    for (i = 0; i < 3; i++) {
        st->ring[i] = (uint16_t *)malloc((size_t)st->eff_w * sizeof(uint16_t));
        if (!st->ring[i]) return SRW_NOMEM;
    }
    st->rgb_row = (float *)malloc((size_t)st->eff_w * 3 * sizeof(float));
    if (!st->rgb_row) return SRW_NOMEM;
    return SRW_OK;
}

static void dev_stream_free(dev_stream *st) {
    uint32_t i;
    for (i = 0; i < 3; i++) free(st->ring[i]);
    free(st->rgb_row);
    memset(st, 0, sizeof(*st));
}

#define DEV_ADD(cond, val) do { if (cond) { cand[nc++] = (float)(val); } } while (0)

static void dev_demosaic_row(dev_stream *st, uint32_t ey) {
    const uint32_t ew = st->eff_w, eh = st->eff_h;
    const uint32_t fy = st->eff_top + ey;
    const uint16_t *rm = ey > 0 ? st->ring[(ey - 1) % 3] : NULL;
    const uint16_t *r0 = st->ring[ey % 3];
    const uint16_t *rp = ey + 1 < eh ? st->ring[(ey + 1) % 3] : NULL;
    uint32_t ex, ex0 = 0, ex1 = ew;
    if (st->active) {
        ex0 = st->active_x0 < ew ? st->active_x0 : ew;
        ex1 = st->active_x1 < ew ? st->active_x1 : ew;
        if (ex1 < ex0) ex1 = ex0;
    }
    for (ex = ex0; ex < ex1; ex++) {
        uint32_t fx = st->eff_left + ex;
        uint32_t code = st->pattern[(fy & 1) * 2 + (fx & 1)];
        float out[3];
        float cand[4];
        uint32_t nc, c;
        int left = ex > 0, right = ex + 1 < ew;
        int up = rm != NULL, down = rp != NULL;
        float center = (float)r0[ex];
        /* Four uint16 samples fit exactly in binary32. Sum before
         * conversion, keeping the clipped edge neighbourhood below. */
        if (left && right && up && down) {
            float *dst = st->rgb_row + ex * 3;
            unsigned h = r0[ex - 1] + r0[ex + 1];
            unsigned v = rm[ex] + rp[ex];
            dst[code] = center;
            if (code == 1) {
                uint32_t hch = st->pattern[(fy & 1) * 2 + ((fx + 1) & 1)];
                uint32_t vch = st->pattern[((fy + 1) & 1) * 2 + (fx & 1)];
                dst[hch] = (float)h * 0.5f;
                dst[vch] = (float)v * 0.5f;
            } else {
                unsigned diag = rm[ex - 1] + rm[ex + 1] + rp[ex - 1] + rp[ex + 1];
                dst[1] = (float)(h + v) * 0.25f;
                dst[2 - code] = (float)diag * 0.25f;
            }
            continue;
        }
        if (code == 1) { /* green site */
            uint32_t hch = st->pattern[(fy & 1) * 2 + ((fx + 1) & 1)];
            uint32_t vch = st->pattern[((fy + 1) & 1) * 2 + (fx & 1)];
            out[1] = center;
            nc = 0;
            DEV_ADD(left, r0[ex - 1]); DEV_ADD(right, r0[ex + 1]);
            out[hch] = nc ? (cand[0] + (nc > 1 ? cand[1] : 0)) / (float)nc : center;
            nc = 0;
            DEV_ADD(up, rm[ex]); DEV_ADD(down, rp[ex]);
            out[vch] = nc ? (cand[0] + (nc > 1 ? cand[1] : 0)) / (float)nc : center;
        } else {
            uint32_t other = code == 0 ? 2 : 0;
            out[code] = center;
            nc = 0;
            DEV_ADD(left, r0[ex - 1]); DEV_ADD(right, r0[ex + 1]);
            DEV_ADD(up, rm[ex]); DEV_ADD(down, rp[ex]);
            out[1] = center;
            for (c = 0; c < nc; c++) {
                if (c == 0) out[1] = cand[c];
                else out[1] += cand[c];
            }
            if (nc) out[1] /= (float)nc;
            nc = 0;
            DEV_ADD(up && left, rm[ex - 1]); DEV_ADD(up && right, rm[ex + 1]);
            DEV_ADD(down && left, rp[ex - 1]); DEV_ADD(down && right, rp[ex + 1]);
            out[other] = center;
            for (c = 0; c < nc; c++) {
                if (c == 0) out[other] = cand[c];
                else out[other] += cand[c];
            }
            if (nc) out[other] /= (float)nc;
        }
        st->rgb_row[ex * 3] = out[0];
        st->rgb_row[ex * 3 + 1] = out[1];
        st->rgb_row[ex * 3 + 2] = out[2];
    }
}

static inline void dev_to_linear(const dev_stream *st, const float raw[3],
                          float linear[3]) {
    float wbv[3];
    uint32_t c;
    for (c = 0; c < 3; c++) {
        float v = raw[c] - st->color.black[c];
        if (v < 0) v = 0;
        wbv[c] = v * st->color.wb_gain[c];
    }
    for (c = 0; c < 3; c++) {
        const float *m = st->color.matrix + c * 3;
        float acc = m[0] * wbv[0];
        acc += m[1] * wbv[1];
        acc += m[2] * wbv[2];
        linear[c] = acc * st->inv_white;
    }
}

static int dev_emit_row(dev_stream *st, uint32_t ey) {
    if (!st->active || (ey >= st->active_y0 && ey < st->active_y1))
        dev_demosaic_row(st, ey);
    if (st->cancel && st->cancel(st->cancel_ctx)) {
        st->cancelled = 1;
        st->status = SRW_DEV_CANCELLED;
        return 1;
    }
    if (st->on_row(st->mode_ctx, st, ey, st->rgb_row)) {
        if (!st->status) st->status = SRW_DEV_JPEG;
        return 1;
    }
    return 0;
}

static int dev_sensor_row(void *vctx, uint32_t y, const uint16_t *row,
                          uint32_t width) {
    dev_stream *st = (dev_stream *)vctx;
    uint32_t ey;
    (void)width;
    if (y < st->eff_top || y >= st->eff_top + st->eff_h) return 0;
    ey = y - st->eff_top;
    memcpy(st->ring[ey % 3], row + st->eff_left,
           (size_t)st->eff_w * sizeof(uint16_t));
    if (ey >= 1) return dev_emit_row(st, ey - 1);
    return 0;
}

static int dev_stream_finish(dev_stream *st) {
    if (st->status) return st->status;
    if (st->eff_h) dev_emit_row(st, st->eff_h - 1);
    return st->cancelled ? SRW_DEV_CANCELLED : st->status;
}

/* ------------------------------------------------------------------ */
/* preview cache build                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    srw_preview_cache *cache;
    uint32_t factor;
    uint32_t small_w, small_h;
    uint32_t orientation;
    float *acc;              /* small_w * 3 */
    uint32_t *col_count;     /* small_w */
    uint32_t rows_acc;
    uint32_t small_y;
} dev_cache_ctx;

static int dev_cache_row(void *vctx, dev_stream *st, uint32_t ey,
                         const float *raw_rgb) {
    dev_cache_ctx *ctx = (dev_cache_ctx *)vctx;
    /* The last column can be short. Fold each run in sensor order to
     * preserve the float accumulator while avoiding division per pixel. */
    for (uint32_t sx = 0; sx < ctx->small_w; sx++) {
        float *acc = ctx->acc + sx * 3;
        float r = acc[0], g = acc[1], b = acc[2];
        for (uint32_t n = ctx->col_count[sx]; n; --n, raw_rgb += 3) {
            float lin[3];
            dev_to_linear(st, raw_rgb, lin);
            r += lin[0];
            g += lin[1];
            b += lin[2];
        }
        acc[0] = r;
        acc[1] = g;
        acc[2] = b;
    }
    ctx->rows_acc++;
    if (ctx->rows_acc == ctx->factor || ey == st->eff_h - 1) {
        uint32_t sx;
        for (sx = 0; sx < ctx->small_w; sx++) {
            float denom = (float)ctx->col_count[sx] * (float)ctx->rows_acc;
            uint32_t dx, dy;
            uint16_t *dst;
            int c;
            orient_map(sx, ctx->small_y, ctx->small_w, ctx->small_h,
                       ctx->orientation, &dx, &dy);
            dst = &ctx->cache->linear_rgb16[(size_t)dy * ctx->cache->width * 3 +
                                            (size_t)dx * 3];
            for (c = 0; c < 3; c++) {
                float v = ctx->acc[sx * 3 + c] / denom;
                long q = lrint((double)clampf01(v) * 65535.0);
                dst[c] = (uint16_t)(q < 0 ? 0 : q > 65535 ? 65535 : q);
            }
        }
        memset(ctx->acc, 0, (size_t)ctx->small_w * 3 * sizeof(float));
        ctx->rows_acc = 0;
        ctx->small_y++;
    }
    return 0;
}

int srw_preview_cache_key(const char *path, char *out, size_t out_size) {
    struct stat sb;
    int n;
    if (!path || !out || !out_size) return SRW_INVALID;
    if (stat(path, &sb)) return SRW_DEV_IO;
    n = snprintf(out, out_size, "%s|%lld|%lld", path,
                 (long long)sb.st_size, (long long)sb.st_mtime);
    return (n < 0 || (size_t)n >= out_size) ? SRW_INVALID : n;
}

/* libjpeg already supplies display RGB. Invert the transfer curve once
 * per code so JPEG and Bayer can share the oriented linear preview. */
typedef struct {
    srw_preview_cache *cache;
    srw_cancel_fn cancel;
    void *user;
    unsigned w,h,step;
    uint16_t linear[256];
} bake_preview;

static int bake_preview_header(void *user,unsigned w,unsigned h,unsigned orientation,
                               const unsigned char *tiff,size_t n) {
    bake_preview *p=user;
    (void)tiff; (void)n;
    p->w=w; p->h=h;
    p->cache->orientation=orientation;
    return 0;
}

static int bake_preview_row(void *user,unsigned w,unsigned h,unsigned orientation,
                            unsigned y,unsigned char *rgb) {
    bake_preview *p=user;
    srw_preview_cache *c=p->cache;
    if (p->cancel && p->cancel(p->user)) return SRW_DEV_CANCELLED;
    if (!y) {
        p->step=1;
        do {
            orient_dims((w+p->step-1)/p->step,(h+p->step-1)/p->step,
                        orientation,&c->width,&c->height);
            if (c->width<=480 && c->height<=320) break;
            ++p->step;
        } while (1);
        c->bytes=(size_t)c->width*c->height*6;
        c->linear_rgb16=malloc(c->bytes);
        if (!c->linear_rgb16) return SRW_NOMEM;
    }
    if (y%p->step) return 0;
    for (unsigned x=0;x<w;x+=p->step) {
        unsigned dx,dy;
        orient_map(x/p->step,y/p->step,(w+p->step-1)/p->step,
                   (h+p->step-1)/p->step,orientation,&dx,&dy);
        uint16_t *dst=c->linear_rgb16+3*(dy*c->width+dx);
        for (unsigned ch=0;ch<3;ch++) dst[ch]=p->linear[rgb[x*3+ch]];
    }
    return 0;
}

int bake_preview_jpeg(const char *path,unsigned *w,unsigned *h,
                      srw_cancel_fn cancel,void *user,srw_preview_cache *cache) {
    bake_preview p={.cache=cache,.cancel=cancel,.user=user};
    memset(cache,0,sizeof *cache);
    for (int i=0;i<256;i++) {
        double v=i/255.;
        p.linear[i]=(uint16_t)lrint(65535.*(v<=.04045?v/12.92:pow((v+.055)/1.055,2.4)));
    }
    int rc=bake_decode(path,8,bake_preview_row,&p,bake_preview_header);
    if (rc) {
        srw_preview_cache_release(cache);
        return rc;
    }
    *w=p.w; *h=p.h;
    cache->rows_decoded=(p.h+7)/8;
    return SRW_OK;
}

int srw_preview_cache_build(const char *path, uint32_t max_width,
                            uint32_t max_height,
                            const srw_cancel_fn cancel, void *cancel_ctx,
                            srw_preview_cache *cache) {
    srw_decoder decoder;
    dev_meta meta;
    dev_stream st;
    dev_cache_ctx ctx;
    const srw_info *info;
    uint32_t disp_w, disp_h, factor, need, ow, oh, sw, sh;
    int status;
    uint32_t i;

    if (!path || !cache) return SRW_INVALID;
    memset(cache, 0, sizeof(*cache));
    memset(&ctx, 0, sizeof(ctx));
    if (!max_width) max_width = 800;
    if (!max_height) max_height = 480;
    status = srw_preview_cache_key(path, cache->key, sizeof(cache->key));
    if (status < 0) return status;
    status = srw_decoder_open_path(&decoder, path);
    if (status) return status;
    info = srw_decoder_info(&decoder);
    dev_meta_read(&decoder, &meta);
    cache->color = meta.color;
    cache->orientation = info->orientation ? info->orientation : 1;

    orient_dims(info->effective_width, info->effective_height,
                cache->orientation, &disp_w, &disp_h);
    need = 1;
    {
        uint32_t fx = (disp_w + max_width - 1) / max_width;
        uint32_t fy = (disp_h + max_height - 1) / max_height;
        need = fx > fy ? fx : fy;
        if (!need) need = 1;
    }
    factor = need;
    for (;;) {
        sw = (info->effective_width + factor - 1) / factor;
        sh = (info->effective_height + factor - 1) / factor;
        orient_dims(sw, sh, cache->orientation, &ow, &oh);
        if ((uint64_t)ow * oh * 6 <= SRW_PREVIEW_CACHE_MAX_BYTES) break;
        factor++;
    }
    cache->width = ow;
    cache->height = oh;
    cache->bytes = (size_t)ow * oh * 3 * sizeof(uint16_t);
    cache->linear_rgb16 =
        (uint16_t *)calloc((size_t)ow * oh * 3, sizeof(uint16_t));
    if (!cache->linear_rgb16) { srw_decoder_close(&decoder); return SRW_NOMEM; }

    ctx.cache = cache;
    ctx.factor = factor;
    ctx.small_w = sw;
    ctx.small_h = sh;
    ctx.orientation = cache->orientation;
    ctx.acc = (float *)calloc((size_t)sw * 3, sizeof(float));
    ctx.col_count = (uint32_t *)malloc((size_t)sw * sizeof(uint32_t));
    if (!ctx.acc || !ctx.col_count) status = SRW_NOMEM;
    for (i = 0; !status && i < sw; i++) {
        uint32_t x0 = i * factor;
        uint32_t x1 = x0 + factor < info->effective_width
                          ? x0 + factor : info->effective_width;
        ctx.col_count[i] = x1 - x0;
    }
    if (!status) {
        status = dev_stream_init(&st, &decoder, &meta.color, cancel,
                                 cancel_ctx, dev_cache_row, &ctx);
        if (!status) {
            status = srw_decode_rows(&decoder, 0, info->height,
                                     dev_sensor_row, &st);
            if (!status || status == SRW_ABORTED)
                status = dev_stream_finish(&st);
            cache->rows_decoded = decoder.stats.rows_decoded;
            dev_stream_free(&st);
        }
    }
    free(ctx.acc);
    free(ctx.col_count);
    srw_decoder_close(&decoder);
    if (status) {
        int cancelled = status == SRW_DEV_CANCELLED;
        srw_preview_cache_release(cache);
        return cancelled ? SRW_DEV_CANCELLED : status;
    }
    return SRW_OK;
}

void srw_preview_cache_release(srw_preview_cache *cache) {
    if (!cache) return;
    free(cache->linear_rgb16);
    memset(cache, 0, sizeof(*cache));
}

int srw_preview_cache_matches(const srw_preview_cache *cache,
                              const char *path) {
    char key[384];
    if (!cache || !path || !cache->key[0]) return 0;
    if (srw_preview_cache_key(path, key, sizeof(key)) < 0) return 0;
    return !strcmp(key, cache->key);
}

int srw_preview_cache_render(const srw_preview_cache *cache,
                             const srw_develop_params *params,
                             uint16_t *out_display_rgb16) {
    srw_develop_ctx ctx;
    uint32_t i, n;
    if (!cache || !params || !out_display_rgb16 || !cache->linear_rgb16)
        return SRW_INVALID;
    {
        int v = srw_develop_params_validate(params);
        if (v) return v;
    }
    srw_develop_ctx_init(&ctx);
    n = cache->width * cache->height;
    for (i = 0; i < n; i++) {
        float lin[3], disp[3];
        int c;
        for (c = 0; c < 3; c++)
            lin[c] = (float)cache->linear_rgb16[(size_t)i * 3 + c] / 65535.0f;
        srw_develop_ctx_apply_display(&ctx, params, lin, disp);
        for (c = 0; c < 3; c++) {
            long q = lrint((double)clampf01(disp[c]) * 65535.0);
            out_display_rgb16[(size_t)i * 3 + c] =
                (uint16_t)(q < 0 ? 0 : q > 65535 ? 65535 : q);
        }
    }
    return SRW_OK;
}

/* ------------------------------------------------------------------ */
/* EXIF APP1 construction (little-endian TIFF, from source captures) */
/* ------------------------------------------------------------------ */

typedef struct {
    uint16_t tag, type;
    uint32_t count;
    const uint8_t *data;
    uint32_t len;
    uint32_t offset;
    uint32_t *patch;         /* slot to receive this tag's offset */
} btag;

static int btag_cmp(const void *a, const void *b) {
    uint16_t ta = ((const btag *)a)->tag, tb = ((const btag *)b)->tag;
    return ta < tb ? -1 : ta > tb;
}

typedef struct {
    uint8_t *arena;
    size_t cap, used;
} arena_t;
static uint8_t *arena_put(arena_t *a, const uint8_t *src, size_t n) {
    uint8_t *p;
    if (a->used + n > a->cap) return NULL;
    p = a->arena + a->used;
    if (src) memcpy(p, src, n);
    else memset(p, 0, n);
    a->used += n;
    return p;
}
static void convert_value(uint8_t *dst, const uint8_t *src, int src_le,
                          uint16_t type, uint32_t count) {
    uint32_t unit = type_size(type), i, k;
    if (src_le || unit <= 1) { memcpy(dst, src, (size_t)unit * count); return; }
    /* 8-byte types (RATIONAL/SRATIONAL/DOUBLE) are pairs of 4-byte
     * components: reverse each 4-byte half separately, never the
     * whole 8 bytes (that would swap numerator and denominator). */
    if (unit == 8) {
        for (i = 0; i < count * 2; i++)
            for (k = 0; k < 4; k++)
                dst[i * 4 + k] = src[i * 4 + (3 - k)];
        return;
    }
    for (i = 0; i < count; i++)
        for (k = 0; k < unit; k++)
            dst[i * unit + k] = src[i * unit + (unit - 1 - k)];
}

static int add_cap(btag *list, uint32_t *n, uint32_t max, const cap_tag *cap,
                   int src_le, arena_t *arena) {
    uint8_t *copy;
    uint32_t len = cap->len, count = cap->count;
    if (*n >= max) return 0;
    if (cap->type == 2) { /* ASCII: trim at first NUL (source padding junk) */
        uint32_t i;
        for (i = 0; i < len; i++)
            if (!cap->data[i]) { len = i + 1; count = len; break; }
    } else if ((cap->type == 5 || cap->type == 10) && len >= 8) {
        /* drop 0/0 placeholder rationals the camera writes for
         * absent values (manual-lens focal, exposure bias, ...) */
        int allzero = 1;
        uint32_t i;
        for (i = 0; i < 8; i++) if (cap->data[i]) allzero = 0;
        if (allzero) return 0;
    }
    copy = arena_put(arena, NULL, len);
    if (!copy) return 0;
    convert_value(copy, cap->data, src_le, cap->type, count);
    list[*n].tag = cap->tag;
    list[*n].type = cap->type;
    list[*n].count = count;
    list[*n].data = copy;
    list[*n].len = len;
    list[*n].offset = 0;
    list[*n].patch = NULL;
    (*n)++;
    return 1;
}
static int add_synth(btag *list, uint32_t *n, uint32_t max, uint16_t tag,
                     uint16_t type, uint32_t count, const uint8_t *data,
                     uint32_t len, arena_t *arena) {
    uint8_t *copy;
    if (*n >= max) return 0;
    copy = arena_put(arena, NULL, len);
    if (!copy) return 0;
    memcpy(copy, data, len);
    list[*n].tag = tag;
    list[*n].type = type;
    list[*n].count = count;
    list[*n].data = copy;
    list[*n].len = len;
    list[*n].offset = 0;
    list[*n].patch = NULL;
    (*n)++;
    return 1;
}

static const uint16_t exif_copy_tags[] = {
    33434, 33437, 34850, 34855, 36867, 36868, 37377, 37378, 37379,
    37380, 37381, 37383, 37384, 37385, 37386, 41486, 41487, 41488,
    41728, 41730, 41731, 41985, 41986, 41987, 41989, 41990, 42033,
    42034, 42035
};
static const uint16_t ifd0_copy_tags[] = {271, 272, 282, 283, 296, 306, 315};

static uint8_t *srw_dev_build_exif(const dev_meta *meta, uint32_t orient,
                                   uint32_t out_w, uint32_t out_h,
                                   const uint8_t *thumb, uint32_t thumb_len,
                                   size_t *len_out) {
    arena_t arena;
    btag ifd0[24], exif[48], gps[DEV_CAP_GPS];
    uint32_t n0 = 0, ne = 0, ng = 0, i;
    uint8_t tmp[8];
    uint32_t ifd0_off = 8;
    uint32_t exif_off, gps_off = 0, data_off, total, pos;
    uint8_t *out;
    int src_le = meta->le;
    uint32_t *exif_ptr_slot = NULL, *gps_ptr_slot = NULL;
    uint32_t exif_size, gps_size = 0;

    arena.cap = 16384;
    arena.used = 0;
    arena.arena = (uint8_t *)malloc(arena.cap);
    if (!arena.arena) return NULL;

    for (i = 0; i < sizeof(ifd0_copy_tags) / sizeof(ifd0_copy_tags[0]); i++) {
        const cap_tag *c = cap_find(meta->ifd0, meta->n_ifd0, ifd0_copy_tags[i]);
        if (c) add_cap(ifd0, &n0, 24, c, src_le, &arena);
    }
    wr16le(tmp, (uint16_t)orient);
    add_synth(ifd0, &n0, 24, 274, 3, 1, tmp, 2, &arena);
    add_synth(ifd0, &n0, 24, 305, 2, 23,
              (const uint8_t *)"nx300m-mod srw-develop", 23, &arena);
    /* pointer slots patched after layout */
    if (n0 < 24) {
        uint8_t *slot = arena_put(&arena, tmp, 4);
        if (slot) {
            ifd0[n0].tag = 34665; ifd0[n0].type = 4; ifd0[n0].count = 1;
            ifd0[n0].data = slot; ifd0[n0].len = 4; ifd0[n0].offset = 0;
            ifd0[n0].patch = NULL;
            exif_ptr_slot = (uint32_t *)slot;
            n0++;
        }
    }
    if (meta->has_gps && meta->n_gps && n0 < 24) {
        uint8_t *slot = arena_put(&arena, tmp, 4);
        if (slot) {
            ifd0[n0].tag = 34853; ifd0[n0].type = 4; ifd0[n0].count = 1;
            ifd0[n0].data = slot; ifd0[n0].len = 4; ifd0[n0].offset = 0;
            ifd0[n0].patch = NULL;
            gps_ptr_slot = (uint32_t *)slot;
            n0++;
        }
    }

    for (i = 0; i < sizeof(exif_copy_tags) / sizeof(exif_copy_tags[0]); i++) {
        const cap_tag *c = cap_find(meta->exif, meta->n_exif, exif_copy_tags[i]);
        if (c) add_cap(exif, &ne, 48, c, src_le, &arena);
    }
    add_synth(exif, &ne, 48, 36864, 7, 4, (const uint8_t *)"0232", 4, &arena);
    add_synth(exif, &ne, 48, 40960, 7, 4, (const uint8_t *)"0100", 4, &arena);
    wr16le(tmp, 1);
    add_synth(exif, &ne, 48, 40961, 3, 1, tmp, 2, &arena);
    wr32le(tmp, out_w);
    add_synth(exif, &ne, 48, 40962, 4, 1, tmp, 4, &arena);
    wr32le(tmp, out_h);
    add_synth(exif, &ne, 48, 40963, 4, 1, tmp, 4, &arena);

    if (meta->has_gps)
        for (i = 0; i < meta->n_gps; i++)
            add_cap(gps, &ng, DEV_CAP_GPS, &meta->gps[i], src_le, &arena);

    qsort(ifd0, n0, sizeof(btag), btag_cmp);
    qsort(exif, ne, sizeof(btag), btag_cmp);
    if (ng) qsort(gps, ng, sizeof(btag), btag_cmp);

    /* synth pointer entries were added in tag order already? ensure
     * sorting placed them correctly; offsets of their data slots are
     * contents, patched below regardless of position. */
    exif_off = ifd0_off + 2 + n0 * 12 + 4;
    exif_size = 2 + ne * 12 + 4;
    if (ng) {
        gps_off = exif_off + exif_size;
        gps_size = 2 + ng * 12 + 4;
    }
    data_off = exif_off + exif_size + gps_size;
    if (data_off & 1) data_off++;
    pos = data_off;
    {
        btag *lists[3] = {ifd0, exif, gps};
        uint32_t counts[3] = {n0, ne, ng};
        int li;
        for (li = 0; li < 3; li++) {
            uint32_t j;
            for (j = 0; j < counts[li]; j++) {
                btag *t = &lists[li][j];
                if (t->len > 4) {
                    if (pos & 1) pos++;
                    t->offset = pos;
                    pos += t->len;
                }
            }
        }
    }
    uint32_t ifd1_off=(pos+1u)&~1u;
    total = thumb_len ? ifd1_off+54+thumb_len : pos;
    if (total>65533-6) { free(arena.arena); return NULL; }
    out = (uint8_t *)malloc((size_t)total + 6);
    if (!out) { free(arena.arena); return NULL; }
    memset(out, 0, (size_t)total + 6);
    memcpy(out, "Exif\0\0", 6);
    {
        uint8_t *tiff = out + 6;
        btag *lists[3] = {ifd0, exif, gps};
        uint32_t counts[3] = {n0, ne, ng};
        uint32_t offs[3] = {ifd0_off, exif_off, gps_off};
        int li;
        if (exif_ptr_slot) wr32le((uint8_t *)exif_ptr_slot, exif_off);
        if (gps_ptr_slot) wr32le((uint8_t *)gps_ptr_slot, gps_off);
        tiff[0] = 'I'; tiff[1] = 'I';
        wr16le(tiff + 2, 42);
        wr32le(tiff + 4, ifd0_off);
        for (li = 0; li < 3; li++) {
            uint8_t *ifd = tiff + offs[li];
            uint32_t j;
            if (!counts[li]) continue;
            wr16le(ifd, (uint16_t)counts[li]);
            for (j = 0; j < counts[li]; j++) {
                btag *t = &lists[li][j];
                uint8_t *e = ifd + 2 + (size_t)j * 12;
                wr16le(e, t->tag);
                wr16le(e + 2, t->type);
                wr32le(e + 4, t->count);
                if (t->len <= 4) memcpy(e + 8, t->data, t->len);
                else wr32le(e + 8, t->offset);
                if (t->len > 4)
                    memcpy(tiff + t->offset, t->data, t->len);
            }
            wr32le(ifd + 2 + (size_t)counts[li] * 12, 0);
        }
        if (thumb_len) {
            uint8_t *ifd=tiff+ifd1_off;
            wr32le(tiff+ifd0_off+2+12*n0,ifd1_off);
            wr16le(ifd,4);
            const uint16_t tags[]={259,274,513,514};
            const uint32_t vals[]={6,orient,ifd1_off+54,thumb_len};
            for(unsigned j=0;j<4;j++){
                uint8_t *e=ifd+2+12*j;
                wr16le(e,tags[j]); wr16le(e+2,j<2?3:4);
                wr32le(e+4,1); wr32le(e+8,vals[j]);
            }
            memcpy(ifd+54,thumb,thumb_len);
        }
    }
    free(arena.arena);
    *len_out = (size_t)total + 6;
    return out;
}

/* ------------------------------------------------------------------ */
/* band JPEG export                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    const srw_jpeg_sink *sink;
    const srw_develop_params *params;
    srw_develop_ctx dctx;
    dev_node *nodes;
    uint32_t crop_x, crop_y, crop_w, crop_h;
    uint32_t eff_w, eff_h, orientation, tex_dx, tex_dy, grain_dx, grain_dy, grain_shift;
    uint32_t band_rows, chroma_w;
    uint32_t stride_y, stride_c; /* MCU-aligned plane strides */
    uint8_t *band_y, *band_cb, *band_cr;
    uint8_t *row_cb, *row_cr, *prev_cb, *prev_cr;
    uint32_t filled, chroma_filled;
    uint32_t bands;
    uint64_t imcu;
    int failed, begun;
} dev_export_ctx;

static int dev_export_flush(dev_export_ctx *ctx);

/* Exact lrint((double)clampf01(v) * 255.0) for every float in [0,1],
 * without double ops. For positive finite v < 1 the bits give
 * v = M*2^(E-150); lrint(255*v) equals floor(255*v + 0.5) because the
 * only tie (v=0.5) rounds up to the even 128. Keeping the product and
 * rounding in 32 bits avoids the VFP double round-trip. */
static inline uint8_t dev_byte(float v) {
    uint32_t bits, e, m, t, s;
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 255;
    memcpy(&bits, &v, sizeof bits);
    e = bits >> 23;
    if (e < 118u) return 0;
    m = (bits & 0x7fffffu) | 0x800000u;
    t = 255u * m;
    if (e == 118u) return (uint8_t)(t >> 31);
    s = 150u - e;
    return (uint8_t)((t >> s) + ((t >> (s - 1u)) & 1u));
}

static inline int dev_process_row(void *vctx, dev_stream *st, uint32_t ey,
                                  const float *raw_rgb,const uint8_t *jpeg_rgb) {
    dev_export_ctx *ctx = (dev_export_ctx *)vctx;
    uint32_t lx, ry;
    (void)st;
    if (ey < ctx->crop_y || ey >= ctx->crop_y + ctx->crop_h) return 0;
    const float strength = (float)ctx->params->strength / 100.0f;
    const int any_tune = dev_has_tune(ctx->params);
    dev_tune_vals tv;
    if (any_tune) dev_tune_make(ctx->params, &tv);
    const uint32_t tex = ctx->params->texture;
    const int tex_on = nx_tex_active(tex);
    const int tex_mist = (tex & 3u) && (tex & 60u);
    const uint32_t grain_dx = ctx->grain_dx, grain_dy = ctx->grain_dy;
    const uint32_t grain_shift = ctx->grain_shift;
    const uint32_t tex_dx = ctx->tex_dx, tex_dy = ctx->tex_dy;
    const uint32_t tex_seed = ctx->params->texture_seed;
    const struct nx_tex_work *tex_map = ctx->params->texture_map;
    int32_t odx = 0, ody = 0;
    int osdx = 0, osdy = 0;
    if (tex_on) {
        switch (ctx->orientation) {
        case 2: odx = (int32_t)ctx->eff_w - 1 - (int32_t)ctx->crop_x;
                ody = (int32_t)ey; osdx = -1; osdy = 0; break;
        case 3: odx = (int32_t)ctx->eff_w - 1 - (int32_t)ctx->crop_x;
                ody = (int32_t)ctx->eff_h - 1 - (int32_t)ey; osdx = -1; osdy = 0; break;
        case 4: odx = (int32_t)ctx->crop_x;
                ody = (int32_t)ctx->eff_h - 1 - (int32_t)ey; osdx = 1; osdy = 0; break;
        case 5: odx = (int32_t)ey; osdx = 0;
                ody = (int32_t)ctx->crop_x; osdy = 1; break;
        case 6: odx = (int32_t)ctx->eff_h - 1 - (int32_t)ey; osdx = 0;
                ody = (int32_t)ctx->crop_x; osdy = 1; break;
        case 7: odx = (int32_t)ctx->eff_h - 1 - (int32_t)ey; osdx = 0;
                ody = (int32_t)ctx->eff_w - 1 - (int32_t)ctx->crop_x; osdy = -1; break;
        case 8: odx = (int32_t)ey; osdx = 0;
                ody = (int32_t)ctx->eff_w - 1 - (int32_t)ctx->crop_x; osdy = -1; break;
        default: odx = (int32_t)ctx->crop_x; ody = (int32_t)ey; osdx = 1; osdy = 0; break;
        }
    }
    ry = ey - ctx->crop_y;
    for (lx = 0; lx < ctx->crop_w; lx++) {
        float lin[3], disp[3];
        float R, G, B, Y, Cb, Cr;
        float rgb[3];
        if (st) {
            dev_to_linear(st, raw_rgb + (ctx->crop_x + lx) * 3, lin);
            for (int c=0;c<3;c++) rgb[c]=gamma_apply(&ctx->dctx,lin[c]);
        } else {
            const uint8_t *px=jpeg_rgb+(ctx->crop_x+lx)*3;
            for (int c=0;c<3;c++) rgb[c]=px[c]*(1.f/255.f);
        }
        grade_srgb_vals(ctx->params, ctx->nodes, strength, any_tune, &tv, rgb, disp);
        R = disp[0]; G = disp[1]; B = disp[2];
        Y = 0.299f * R + 0.587f * G + 0.114f * B;
        Cb = -0.168736f * R - 0.331264f * G + 0.5f * B;
        Cr = 0.5f * R - 0.418688f * G - 0.081312f * B;
        ctx->band_y[(size_t)ctx->filled * ctx->stride_y + lx] =
            dev_byte(Y);
        if (tex_on) {
            uint32_t dx = (uint32_t)odx, dy = (uint32_t)ody;
            uint8_t *q=ctx->band_y+(size_t)ctx->filled*ctx->stride_y+lx;
            int warm;
            uint32_t gx=grain_dx?(uint32_t)(((uint64_t)dx*grain_dx)>>16):dx;
            uint32_t gy=grain_dy?(uint32_t)(((uint64_t)dy*grain_dy)>>16):dy;
            if(grain_shift) { gx>>=grain_shift; gy>>=grain_shift; }
            unsigned u=(dx*tex_dx)>>12,v=(dy*tex_dy)>>12;
            *q=(uint8_t)nx_tex_pixel(tex,tex_map,u,v,gx,gy,tex_seed,*q,&warm);
            Cb-=((warm+1)>>1)*(1.0f/255.0f);
            Cr+=warm*(1.0f/255.0f);
            if(tex_mist) {
                int mist_cb,mist_cr;
                int core=nx_mist_color(tex_map,u,v,&mist_cb,&mist_cr);
                Cb+=mist_cb*(1.0f/255.0f);
                Cr+=mist_cr*(1.0f/255.0f);
                if(core){
                    float keep=(256-core)*(1.0f/256.0f);
                    Cb*=keep;
                    Cr*=keep;
                }
            }
            odx += osdx; ody += osdy;
        }
        ctx->row_cb[lx] =
            dev_byte(Cb + 0.5f);
        ctx->row_cr[lx] =
            dev_byte(Cr + 0.5f);
    }
    /* Pad the luma row to the MCU-aligned stride by replicating
     * the edge sample: raw_data_in reads full MCU blocks, and a
     * tight stride would make it read past the row (and past the
     * band allocation on the band's last row) for widths that are
     * not multiples of 16. */
    for (lx = ctx->crop_w; lx < ctx->stride_y; lx++)
        ctx->band_y[(size_t)ctx->filled * ctx->stride_y + lx] =
            ctx->band_y[(size_t)ctx->filled * ctx->stride_y + ctx->crop_w - 1];
    if ((ry & 1) == 0) {
        /* Swap the just-filled row into the previous-row role instead of
           copying it; release still frees each of the four buffers once. */
        uint8_t *tmp = ctx->prev_cb;
        ctx->prev_cb = ctx->row_cb;
        ctx->row_cb = tmp;
        tmp = ctx->prev_cr;
        ctx->prev_cr = ctx->row_cr;
        ctx->row_cr = tmp;
    } else {
        uint32_t cx;
        uint8_t *cb = ctx->band_cb + (size_t)ctx->chroma_filled * ctx->stride_c;
        uint8_t *cr = ctx->band_cr + (size_t)ctx->chroma_filled * ctx->stride_c;
        for (cx = 0; cx < ctx->chroma_w; cx++) {
            uint32_t x2 = 2 * cx;
            cb[cx] = (uint8_t)((ctx->prev_cb[x2] + ctx->prev_cb[x2 + 1] +
                                ctx->row_cb[x2] + ctx->row_cb[x2 + 1] + 2) >> 2);
            cr[cx] = (uint8_t)((ctx->prev_cr[x2] + ctx->prev_cr[x2 + 1] +
                                ctx->row_cr[x2] + ctx->row_cr[x2 + 1] + 2) >> 2);
        }
        for (cx = ctx->chroma_w; cx < ctx->stride_c; cx++) {
            cb[cx] = cb[ctx->chroma_w - 1];
            cr[cx] = cr[ctx->chroma_w - 1];
        }
        ctx->chroma_filled++;
    }
    ctx->filled++;
    if (ctx->filled == ctx->band_rows) return dev_export_flush(ctx);
    return ctx->failed ? 1 : 0;
}

static int dev_export_row(void *vctx, dev_stream *st, uint32_t ey,
                          const float *raw_rgb) {
    return dev_process_row(vctx,st,ey,raw_rgb,NULL);
}

static void dev_chroma_smooth_row(uint8_t *row, uint32_t w) {
    uint32_t x;
    uint32_t prev = row[0], cur = row[0];
    for (x = 0; x < w; x++) {
        uint32_t next = x + 1 < w ? row[x + 1] : cur;
        row[x] = (uint8_t)((prev + 2 * cur + next + 2) >> 2);
        prev = cur;
        cur = next;
    }
}

static int dev_export_flush(dev_export_ctx *ctx) {
    uint32_t start, padded, chroma_rows;
    if (!ctx->filled) return 0;
    /* complete an odd trailing row pair by replication */
    if (ctx->filled & 1) {
        uint32_t cx;
        uint8_t *cb = ctx->band_cb + (size_t)ctx->chroma_filled * ctx->stride_c;
        uint8_t *cr = ctx->band_cr + (size_t)ctx->chroma_filled * ctx->stride_c;
        memcpy(ctx->band_y + (size_t)ctx->filled * ctx->stride_y,
               ctx->band_y + (size_t)(ctx->filled - 1) * ctx->stride_y,
               ctx->stride_y);
        for (cx = 0; cx < ctx->chroma_w; cx++) {
            cb[cx] = (uint8_t)((ctx->prev_cb[2 * cx] + ctx->prev_cb[2 * cx + 1] + 1) >> 1);
            cr[cx] = (uint8_t)((ctx->prev_cr[2 * cx] + ctx->prev_cr[2 * cx + 1] + 1) >> 1);
        }
        for (cx = ctx->chroma_w; cx < ctx->stride_c; cx++) {
            cb[cx] = cb[ctx->chroma_w - 1];
            cr[cx] = cr[ctx->chroma_w - 1];
        }
        ctx->filled++;
        ctx->chroma_filled++;
    }
    chroma_rows = ctx->chroma_filled;
    if (ctx->params->chroma_smooth) {
        uint32_t r;
        for (r = 0; r < chroma_rows; r++) {
            dev_chroma_smooth_row(ctx->band_cb + (size_t)r * ctx->stride_c,
                                  ctx->stride_c);
            dev_chroma_smooth_row(ctx->band_cr + (size_t)r * ctx->stride_c,
                                  ctx->stride_c);
        }
    }
    padded = (ctx->filled + 15) & ~15u;
    for (start = 0; start < padded; start += 16) {
        const uint8_t *yp[16], *cbp[8], *crp[8];
        const uint8_t *const *planes[3];
        uint32_t i;
        if (ctx->params->cancel &&
            ctx->params->cancel(ctx->params->cancel_ctx)) {
            ctx->failed = 1;
            return 1;
        }
        for (i = 0; i < 16; i++) {
            uint32_t r = start + i < ctx->filled ? start + i : ctx->filled - 1;
            yp[i] = ctx->band_y + (size_t)r * ctx->stride_y;
        }
        for (i = 0; i < 8; i++) {
            uint32_t cr2 = start / 2 + i < chroma_rows
                               ? start / 2 + i : chroma_rows - 1;
            cbp[i] = ctx->band_cb + (size_t)cr2 * ctx->stride_c;
            crp[i] = ctx->band_cr + (size_t)cr2 * ctx->stride_c;
        }
        planes[0] = yp; planes[1] = cbp; planes[2] = crp;
        if (ctx->sink->write_imcu(ctx->sink->ctx, planes, 16)) {
            ctx->failed = 1;
            return 1;
        }
        ctx->imcu++;
    }
    ctx->bands++;
    ctx->filled = 0;
    ctx->chroma_filled = 0;
    return 0;
}

static void dev_export_release(dev_export_ctx *ctx) {
    free(ctx->nodes);
    free(ctx->band_y); free(ctx->band_cb); free(ctx->band_cr);
    free(ctx->row_cb); free(ctx->row_cr);
    free(ctx->prev_cb); free(ctx->prev_cr);
}

static int dev_export_setup(dev_export_ctx *ctx,unsigned w,unsigned h,unsigned orientation,
                            size_t decoder_bytes,srw_export_stats *stats) {
    const srw_develop_params *params=ctx->params;
    uint32_t band_rows,budget;
    size_t estimate;
    ctx->eff_w=w; ctx->eff_h=h;
    ctx->orientation=orientation;
    if (nx_tex_active(params->texture)) {
        /* Anchor both axes to the uncropped, oriented source. No band seams. */
        uint32_t dw,dh;
        orient_dims(ctx->eff_w,ctx->eff_h,ctx->orientation,&dw,&dh);
        if (nx_tex_spatial(params->texture)) {
            unsigned shift=20-params->texture_map->shift;
            ctx->tex_dx=(params->texture_width<<shift)/dw;
            ctx->tex_dy=(params->texture_height<<shift)/dh;
        }
        if (params->texture_width && params->texture_height && dw && dh) {
            ctx->grain_dx=(uint32_t)(((uint64_t)params->texture_width<<16)/dw);
            ctx->grain_dy=(uint32_t)(((uint64_t)params->texture_height<<16)/dh);
            if(!params->texture_map)
                ctx->grain_shift=nx_tex_scale_shift(params->texture_width,params->texture_height);
        }
    }
    if (!params->input_jpeg) srw_develop_ctx_init(&ctx->dctx);
    srw_develop_crop_rect(w, h,
                         orientation, params->crop,
                         &ctx->crop_x, &ctx->crop_y, &ctx->crop_w, &ctx->crop_h);
    /* crop rect is in effective-area coords; rows arrive eff-relative */
    ctx->chroma_w = ctx->crop_w / 2;
    ctx->stride_y = (ctx->crop_w + 15) & ~15u;
    ctx->stride_c = (ctx->chroma_w + 7) & ~7u;
    band_rows = params->band_rows;
    budget = params->memory_budget_bytes ? params->memory_budget_bytes
                                         : 28u * 1024u * 1024u;
    for (;;) {
        estimate = decoder_bytes +
                   3 * (size_t)w * 2 +
                   (size_t)w * 3 * sizeof(float) +
                   (size_t)band_rows * ctx->stride_y +
                   2 * ((size_t)band_rows / 2) * ctx->stride_c +
                   4 * (size_t)ctx->crop_w + sizeof(ctx->dctx) + 16384;
        if (estimate <= budget || band_rows <= 32) break;
        band_rows -= 32;
    }
    if (stats) {
        stats->output_width = ctx->crop_w;
        stats->output_height = ctx->crop_h;
        stats->crop_x = ctx->crop_x;
        stats->crop_y = ctx->crop_y;
        stats->crop_width = ctx->crop_w;
        stats->crop_height = ctx->crop_h;
    }
    if (estimate > budget) {
        return SRW_LIMIT;
    }
    ctx->band_rows = band_rows;
    ctx->band_y = (uint8_t *)malloc((size_t)band_rows * ctx->stride_y);
    ctx->band_cb = (uint8_t *)malloc((size_t)(band_rows / 2) * ctx->stride_c);
    ctx->band_cr = (uint8_t *)malloc((size_t)(band_rows / 2) * ctx->stride_c);
    ctx->row_cb = (uint8_t *)malloc(ctx->crop_w);
    ctx->row_cr = (uint8_t *)malloc(ctx->crop_w);
    ctx->prev_cb = (uint8_t *)malloc(ctx->crop_w);
    ctx->prev_cr = (uint8_t *)malloc(ctx->crop_w);
    if (!ctx->band_y || !ctx->band_cb || !ctx->band_cr || !ctx->row_cb ||
        !ctx->row_cr || !ctx->prev_cb || !ctx->prev_cr) {
        return SRW_NOMEM;
    }
    /* Optional packed table. Do not shrink a band or reject a tight
     * memory budget just to avoid the per-pixel uint16 conversions. */
    const size_t node_bytes = 729 * sizeof *ctx->nodes;
    if (!params->bake && params->lut_table && params->strength && budget - estimate >= node_bytes) {
        ctx->nodes = (dev_node *)malloc(node_bytes);
        if (ctx->nodes) {
            estimate += node_bytes;
            for (int i = 0; i < 729; ++i)
                for (int c = 0; c < 3; ++c)
                    ctx->nodes[i].rgb[c] = params->lut_table[730 * c + i];
        }
    }
    if (stats) stats->estimated_peak_bytes=estimate;
    return SRW_OK;
}

static int bake_read_meta(void *src,uint64_t off,void *out,size_t n) {
    memcpy(out,(const uint8_t *)src+off,n);
    return 0;
}

typedef struct {
    dev_export_ctx dev;
    srw_export_stats *stats;
} bake_jpeg_job;

/* Stock playback requires a decodable IFD1, even for full-size playback.
 * Letterbox the edited preview, undoing display rotation exactly once. */
static int dev_export_exif(dev_export_ctx *ctx,const dev_meta *meta,
                           uint8_t **exif,size_t *len) {
    const srw_develop_params *p=ctx->params;
    uint8_t *thumb=NULL;
    unsigned long bytes=0;
    unsigned w=ctx->crop_w,h=ctx->crop_h;
    if (p->preview && p->preview_w && p->preview_h) {
        unsigned tw=160,th=120;
        if (w*120>h*160) th=(h*160+w/2)/w;
        else tw=(w*120+h/2)/h;
        if (!th) th=1;
        if (!tw) tw=1;
        uint8_t *rgb=calloc(160*120,3);
        if (!rgb) return SRW_NOMEM;
        uint32_t dw,dh;
        orient_dims(tw,th,ctx->orientation,&dw,&dh);
        for (unsigned y=0;y<th;y++) for(unsigned x=0;x<tw;x++) {
            uint32_t dx,dy;
            orient_map(x,y,tw,th,ctx->orientation,&dx,&dy);
            dx=(2*dx+1)*p->preview_w/(2*dw);
            dy=(2*dy+1)*p->preview_h/(2*dh);
            uint32_t c=p->preview[dy*p->preview_stride+dx];
            uint8_t *q=rgb+3*((y+(120-th)/2)*160+x+(160-tw)/2);
            q[0]=c>>16; q[1]=c>>8; q[2]=c;
        }
        int rc=srw_jpeg_thumbnail(ctx->sink,rgb,&thumb,&bytes);
        free(rgb);
        if (rc || !bytes || bytes>65533) { free(thumb); return SRW_DEV_JPEG; }
    }
    *exif=srw_dev_build_exif(meta,ctx->orientation,w,h,thumb,(uint32_t)bytes,len);
    free(thumb);
    return *exif ? SRW_OK : SRW_NOMEM;
}

static int bake_export_header(void *user,unsigned w,unsigned h,unsigned orientation,
                              const unsigned char *tiff,size_t len) {
    bake_jpeg_job *job=user;
    dev_export_ctx *ctx=&job->dev;
    int status=dev_export_setup(ctx,w,h,orientation,0,job->stats);
    if (status) return status;
    srw_decoder view={0};
    view.reader=(srw_reader){.ctx=(void *)tiff,.size=len,.read_at=bake_read_meta};
    dev_meta meta;
    dev_meta_read(&view,&meta);
    size_t bytes=0;
    uint8_t *exif=NULL;
    status=dev_export_exif(ctx,&meta,&exif,&bytes);
    if (status) return status;
    status=ctx->sink->begin(ctx->sink->ctx,ctx->crop_w,ctx->crop_h,
                            ctx->params->quality,exif,bytes);
    free(exif);
    ctx->begun=!status;
    return status?SRW_DEV_JPEG:0;
}

static int bake_export_row(void *user,unsigned w,unsigned h,unsigned orientation,
                           unsigned y,unsigned char *rgb) {
    bake_jpeg_job *job=user;
    dev_export_ctx *ctx=&job->dev;
    (void)w; (void)h; (void)orientation;
    if (ctx->params->cancel && ctx->params->cancel(ctx->params->cancel_ctx))
        return SRW_DEV_CANCELLED;
    if (job->stats) job->stats->rows_decoded++;
    if (!dev_process_row(ctx,NULL,y,NULL,rgb)) return 0;
    return ctx->params->cancel && ctx->params->cancel(ctx->params->cancel_ctx)
         ? SRW_DEV_CANCELLED:SRW_DEV_JPEG;
}

int srw_develop_export_jpeg(const char *src_path,
                            const srw_develop_params *params,
                            const srw_jpeg_sink *sink,
                            srw_export_stats *stats) {
    srw_decoder decoder;
    dev_meta meta;
    dev_stream st;
    dev_export_ctx ctx;
    const srw_info *info;
    uint8_t *exif = NULL;
    size_t exif_len = 0;
    int status;
    uint64_t rows_done;

    if (stats) memset(stats, 0, sizeof(*stats));
    if (!src_path || !params || !sink || !sink->begin ||
        !sink->write_imcu || !sink->finish)
        return SRW_INVALID;
    status = srw_develop_params_validate(params);
    if (status) return status;
    if (params->input_jpeg) {
        bake_jpeg_job job={.dev={.sink=sink,.params=params},.stats=stats};
        status=bake_decode(src_path,1,bake_export_row,&job,bake_export_header);
        if (!status && (dev_export_flush(&job.dev) || sink->finish(sink->ctx)))
            status=params->cancel && params->cancel(params->cancel_ctx)
                 ? SRW_DEV_CANCELLED:SRW_DEV_JPEG;
        if (status && job.dev.begun && sink->abort) sink->abort(sink->ctx);
        if (stats) {
            stats->bands=job.dev.bands;
            stats->imcu_written=job.dev.imcu;
            stats->cancelled=status==SRW_DEV_CANCELLED;
        }
        dev_export_release(&job.dev);
        return status;
    }
    status = srw_decoder_open_path(&decoder, src_path);
    if (status) return status;
    info = srw_decoder_info(&decoder);
    dev_meta_read(&decoder, &meta);

    memset(&ctx, 0, sizeof(ctx));
    ctx.sink = sink;
    ctx.params = params;
    status=dev_export_setup(&ctx,info->effective_width,info->effective_height,
                            info->orientation,decoder.stats.buffer_bytes,stats);
    if (status) goto cleanup_nomem;
    status=dev_export_exif(&ctx,&meta,&exif,&exif_len);
    if (status) goto cleanup_nomem;

    status = dev_stream_init(&st, &decoder, &meta.color, params->cancel,
                             params->cancel_ctx, dev_export_row, &ctx);
    if (status) goto cleanup_done;
    st.active = 1;
    st.active_x0 = ctx.crop_x;
    st.active_x1 = ctx.crop_x + ctx.crop_w;
    st.active_y0 = ctx.crop_y;
    st.active_y1 = ctx.crop_y + ctx.crop_h;
    if (sink->begin(sink->ctx, ctx.crop_w, ctx.crop_h, params->quality,
                    exif, exif_len)) {
        dev_stream_free(&st);
        status = SRW_DEV_JPEG;
        goto cleanup_done;
    }
    status = srw_decode_rows(&decoder, 0, info->height, dev_sensor_row, &st);
    rows_done = decoder.stats.rows_decoded;
    if (!status || status == SRW_ABORTED) {
        int tail = dev_stream_finish(&st);
        if (status == SRW_ABORTED) {
            if (tail) status = tail;
            else if (st.cancelled) status = SRW_DEV_CANCELLED;
            else if (ctx.failed) status = SRW_DEV_JPEG;
        } else if (tail) {
            status = tail;
        }
        if (!status && !ctx.failed) status = dev_export_flush(&ctx);
        if (ctx.failed) {
            if (params->cancel && params->cancel(params->cancel_ctx))
                status = SRW_DEV_CANCELLED;
            else if (!status || status == SRW_ABORTED)
                status = SRW_DEV_JPEG;
        }
    }
    if (stats) {
        stats->rows_decoded = rows_done;
        stats->bands = ctx.bands;
        stats->imcu_written = ctx.imcu;
        stats->cancelled = status == SRW_DEV_CANCELLED || st.cancelled;
    }
    if (status) {
        if (sink->abort) sink->abort(sink->ctx);
        dev_stream_free(&st);
        goto cleanup_done;
    }
    dev_stream_free(&st);
    if (sink->finish(sink->ctx)) {
        if (sink->abort) sink->abort(sink->ctx);
        status = SRW_DEV_JPEG;
        goto cleanup_done;
    }
    status = SRW_OK;

cleanup_done:
    free(exif);
cleanup_nomem:
    dev_export_release(&ctx);
    srw_decoder_close(&decoder);
    return status;
}

/* ------------------------------------------------------------------ */
/* file-level helpers: publish, next name, file export               */
/* ------------------------------------------------------------------ */

/* Target-state probe: 0 = absent, 1 = something exists there
 * (regular file, directory, symlink incl. dangling, fifo...),
 * -1 = any other error (caller must fail closed). */
static int dst_state(const char *path) {
    struct stat sb;
#ifndef _WIN32
    if (!lstat(path, &sb)) return 1;
#else
    if (!stat(path, &sb)) return 1;
#endif
    return errno == ENOENT ? 0 : -1;
}

#ifndef _WIN32
static void fsync_parent_dir(const char *path) {
    char dirfd_path[4096];
    const char *slash = strrchr(path, '/');
    size_t n = slash ? (size_t)(slash - path) : 1;
    int dfd;
    if (n >= sizeof(dirfd_path)) n = sizeof(dirfd_path) - 1;
    memcpy(dirfd_path, path, n);
    dirfd_path[n] = '\0';
    if (!slash) memcpy(dirfd_path, ".", 2);
    dfd = open(dirfd_path, O_RDONLY);
    if (dfd >= 0) { fsync(dfd); close(dfd); } /* best effort on FAT */
}
#endif

/* Same-app publish lock: a hidden non-photo lock file in the
 * target directory, held for the check+rename window. The NXD_
 * final names are the reserved namespace for developed files,
 * so same-app exports serialized here can never collide with
 * each other or with the factory SAM_ sequence.
 * Acquisition FAILS CLOSED: if no lock can be taken, publishing
 * returns SRW_DEV_IO and never falls through to an unlocked
 * rename. POSIX: flock() first; on filesystems without flock
 * (some FAT builds) an O_EXCL-created lock file with a bounded
 * wait, removed on release (a stale one from a crashed process
 * on such a filesystem must be removed by the caller/UI startup
 * cleanup). A flock holder NEVER unlinks the lock file: the
 * named inode is what every contender locks, so unlinking it
 * (on release, or when a creator's first flock loses to a
 * contender that opened the just-created file) would let a
 * third process create and lock a different inode while the
 * first still holds, or let a late flock succeed on an unnamed
 * inode after the holder released and deleted it. On flock
 * filesystems the file stays as an inert leftover, is reused
 * by the next acquirer, and also recovers a crashed holder's
 * file. Windows (host tests): LockFileEx on the same hidden file.
 * Residual race that no lock here can close: a writer OUTSIDE
 * this app/lock creating the final name in the last gap is only
 * prevented by renameat2(RENAME_NOREPLACE), which the NX300M
 * 1.15 kernel does not provide. */
typedef struct {
    int fd;
    int excl;
    char path[4096];
    void *win_handle;
} publish_lock_t;

static int publish_lock_build_path(const char *final_path, char *out,
                                   size_t out_size) {
    const char *slash = strrchr(final_path, '/');
    size_t n;
    int w;
    if (!slash) { memcpy(out, ".nxd-publish.lock", 18); return (int)out_size > 18 ? 0 : -1; }
    n = (size_t)(slash - final_path);
    if (n + 20 >= out_size) return -1;
    memcpy(out, final_path, n);
    w = snprintf(out + n, out_size - n, "/.nxd-publish.lock");
    return (w < 0 || (size_t)w >= out_size - n) ? -1 : 0;
}

#ifndef _WIN32
/* True while path still names fd's inode. A lock taken on an
 * inode the path no longer names does not exclude anyone. */
static int publish_lock_named(int fd, const char *path) {
    struct stat held, named;
    return !fstat(fd, &held) && !lstat(path, &named) &&
           held.st_dev == named.st_dev && held.st_ino == named.st_ino;
}
#endif

static int publish_lock_acquire(const char *final_path,
                                publish_lock_t *lk) {
    memset(lk, 0, sizeof(*lk));
    lk->fd = -1;
    if (publish_lock_build_path(final_path, lk->path, sizeof(lk->path)))
        return -1;
#ifndef _WIN32
    {
        int attempt;
        for (attempt = 0; attempt < 100; attempt++) {
            int fd = open(lk->path, O_RDWR | O_CREAT | O_EXCL, 0644);
            if (fd >= 0) {
                if (!flock(fd, LOCK_EX | LOCK_NB)) {
                    if (publish_lock_named(fd, lk->path)) {
                        lk->fd = fd;
                        lk->excl = 0;
                        return 0;
                    }
                    /* Our inode is no longer the named lock file
                     * (deleted/replaced under us): never return an
                     * unnamed lock, and never unlink a path that may
                     * now belong to someone else. */
                    close(fd);
                    continue;
                }
                {
                    int err = errno;
                    if (err == EWOULDBLOCK || err == EAGAIN) {
                        /* A contender opened the file we just created
                         * and locked it before our first flock. Do NOT
                         * unlink: the path names the inode they hold.
                         * Close and retry as a contender. */
                        close(fd);
                        usleep(50 * 1000);
                        continue;
                    }
                    if (err != ENOLCK && err != EOPNOTSUPP && err != EINVAL &&
                        err != ENOSYS) {
                        close(fd); /* never unlink another holder's inode */
                        return -1;
                    }
                    /* No flock support: O_EXCL ownership is the lock,
                     * provided the path still names our inode. */
                    if (!publish_lock_named(fd, lk->path)) {
                        close(fd);
                        continue;
                    }
                }
                lk->fd = fd;
                lk->excl = 1;
                return 0;
            }
            if (errno != EEXIST) return -1;
            /* Existing file: recover a leftover on a flock filesystem
             * without deleting a live O_EXCL owner's file. */
            int held_fd = open(lk->path, O_RDWR);
            if (held_fd < 0) {
                if (errno == ENOENT) continue;
                return -1;
            }
            if (!flock(held_fd, LOCK_EX | LOCK_NB)) {
                if (publish_lock_named(held_fd, lk->path)) {
                    lk->fd = held_fd;
                    lk->excl = 0;
                    return 0;
                }
                close(held_fd); /* unnamed/replaced inode: retry, never unlink */
                continue;
            }
            int err = errno;
            close(held_fd);
            if (err != EWOULDBLOCK && err != EAGAIN && err != ENOLCK &&
                err != EOPNOTSUPP && err != EINVAL && err != ENOSYS)
                return -1;
            usleep(50 * 1000);
        }
        return -1;
    }
#else
    {
        HANDLE h = CreateFileA(lk->path, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        OVERLAPPED ov;
        if (h == INVALID_HANDLE_VALUE) return -1;
        memset(&ov, 0, sizeof(ov));
        if (!LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD,
                        &ov)) {
            CloseHandle(h);
            return -1;
        }
        lk->win_handle = (void *)h;
        return 0;
    }
#endif
}

static void publish_lock_release(publish_lock_t *lk) {
    if (!lk) return;
#ifndef _WIN32
    if (lk->fd >= 0) {
        if (lk->excl) {
            /* O_EXCL-only ownership (no flock): remove the lock file
             * only while it still names our inode, never a
             * replacement created by someone else. */
            if (publish_lock_named(lk->fd, lk->path))
                unlink(lk->path);
            close(lk->fd);
        } else {
            /* flock ownership: never unlink. The named inode is the
             * lock; deleting it on release would let a contender
             * that already opened it lock an unnamed inode while a
             * new process locks a fresh one. Closing releases the
             * flock; the file stays for the next contender. */
            flock(lk->fd, LOCK_UN);
            close(lk->fd);
        }
        lk->fd = -1;
    }
#else
    if (lk->win_handle) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        UnlockFileEx((HANDLE)lk->win_handle, 0, MAXDWORD, MAXDWORD, &ov);
        CloseHandle((HANDLE)lk->win_handle);
        lk->win_handle = NULL;
    }
#endif
}

/* Publish tmp_path (same directory, already fsynced by the caller)
 * to final_path without ever overwriting anything, and without
 * ever creating a placeholder at the final name (an O_EXCL empty
 * .JPG would be picked up by the factory lister/phone as a real
 * zero-byte photo and risks exFAT same-name directory damage).
 * Sequence, under the same-app lock above:
 *   1. lstat(final_path): only ENOENT may proceed; any existing
 *      entry (file, dir, symlink incl. dangling) is EXISTS and
 *      any other error fails closed;
 *   2. renameat2(RENAME_NOREPLACE) where offered (host Linux;
 *      absent on the camera kernel);
 *   3. link()+unlink() where hard links exist;
 *   4. plain rename() -- at this instant the target was just
 *      verified absent under the same-app lock; rename() failure
 *      leaves final_path untouched (never deleted here).
 * SRW_DEV_FORCE_NO_LINK skips steps 2-3 (FAT fixture on hosts). */
int srw_develop_publish_no_overwrite(const char *tmp_path,
                                     const char *final_path) {
    int st, status = -100; /* -100: try plain rename next */
    publish_lock_t lk;
    if (!tmp_path || !final_path) return SRW_INVALID;
    if (publish_lock_acquire(final_path, &lk))
        return SRW_DEV_IO; /* fail closed: never rename unlocked */
    st = dst_state(final_path);
    if (st > 0) { publish_lock_release(&lk); return SRW_DEV_EXISTS; }
    if (st < 0) { publish_lock_release(&lk); return SRW_DEV_IO; }
#ifndef _WIN32
#if defined(__linux__) && defined(SYS_renameat2) && \
    !defined(SRW_DEV_FORCE_NO_LINK)
    {
        long rc = syscall(SYS_renameat2, AT_FDCWD, tmp_path, AT_FDCWD,
                          final_path, 1u /* RENAME_NOREPLACE */);
        if (!rc) status = SRW_OK;
        else if (errno == EEXIST) status = SRW_DEV_EXISTS;
        else if (errno == ENOSYS || errno == EINVAL) status = -100;
        else status = SRW_DEV_IO;
    }
    if (status == -100) {
#endif
#ifndef SRW_DEV_FORCE_NO_LINK
        if (!link(tmp_path, final_path)) {
            unlink(tmp_path);
            status = SRW_OK;
        } else if (errno == EEXIST) status = SRW_DEV_EXISTS;
        else if (errno == EPERM || errno == EXDEV ||
                 errno == EOPNOTSUPP || errno == ENOTSUP ||
                 errno == EMLINK)
            status = -100; /* no hard links here (FAT/exFAT): rename */
        else status = SRW_DEV_IO;
#endif
        if (status == -100) {
            /* Plain rename to a just-verified-absent target. On
             * failure final_path is NOT touched or deleted: if it
             * appeared meanwhile it belongs to someone else. */
            if (!rename(tmp_path, final_path)) status = SRW_OK;
            else status = dst_state(final_path) > 0 ? SRW_DEV_EXISTS
                                                    : SRW_DEV_IO;
        }
#if defined(__linux__) && defined(SYS_renameat2) && \
    !defined(SRW_DEV_FORCE_NO_LINK)
    }
#endif
    if (status == SRW_OK) fsync_parent_dir(final_path);
#else
    if (!rename(tmp_path, final_path)) status = SRW_OK;
    else {
        struct stat sb;
        status = !stat(final_path, &sb) ? SRW_DEV_EXISTS : SRW_DEV_IO;
    }
#endif
    publish_lock_release(&lk);
    return status;
}

/* DCF stem check (factory CheckFileNameSyntax shape): exactly
 * 8 stem characters, characters 4..7 are the file number. Any
 * prefix counts; extensions that reserve a number in the same
 * directory are the photo/video set below. */
static int dcf_number_of(const char *name, uint32_t *num) {
    const char *dot, *ext;
    uint32_t v = 0;
    int i;
    if (!name) return 0;
    dot = strchr(name, '.');
    if (!dot || dot - name != 8) return 0;
    for (i = 4; i < 8; i++) {
        if (!isdigit((unsigned char)name[i])) return 0;
        v = v * 10 + (uint32_t)(name[i] - '0');
    }
    ext = dot + 1;
    if (strcasecmp(ext, "JPG") && strcasecmp(ext, "JPEG") &&
        strcasecmp(ext, "SRW") && strcasecmp(ext, "MP4") &&
        strcasecmp(ext, "MOV") && strcasecmp(ext, "MPO") &&
        strcasecmp(ext, "WAV"))
        return 0;
    *num = v;
    return 1;
}

int srw_develop_next_jpeg_path_ex(const char *dir, const char *prefix4,
                                  char *out, size_t out_size) {
    DIR *d;
    struct dirent *e;
    uint8_t *used;
    uint32_t n, newest=0;
    struct stat sb;
    int status = SRW_DEV_IO;
    if (!dir || !prefix4 || !out || !out_size) return SRW_INVALID;
    if (strlen(prefix4) != 4 || strchr(prefix4, '/') ||
        strchr(prefix4, '.'))
        return SRW_DEV_BAD_PARAMS;
    used = (uint8_t *)calloc(10000, 1);
    if (!used) return SRW_NOMEM;
    d = opendir(dir);
    if (!d) { free(used); return SRW_DEV_IO; }
    errno=0;
    while ((e = readdir(d)) != NULL) {
        uint32_t v;
        if (dcf_number_of(e->d_name, &v) && v >= 1 && v <= 9999) {
            used[v] = 1;
            if (v>newest) newest=v;
        }
    }
    int scan_error=errno;
    closedir(d);
    if (scan_error) { free(used); return SRW_DEV_IO; }
    /* Stock 1.15 allocates the next capture from its cached last index.
     * Fill the nearest hole behind that index before extending the range.
     * Different prefixes do not disambiguate a repeated DCF number. */
    for (uint32_t i=0;i<9999;i++) {
        n = i < newest ? newest - i : i + 1;
        char cand[4096];
        int w;
        if (used[n]) continue;
        w = snprintf(cand, sizeof(cand), "%s/%.4s%04u.JPG", dir, prefix4, n);
        if (w < 0 || (size_t)w >= sizeof(cand)) { status = SRW_INVALID; break; }
        if (!stat(cand, &sb)) continue; /* raced into existence */
        if (errno != ENOENT) break;
        w = snprintf(out, out_size, "%s", cand);
        status = (w < 0 || (size_t)w >= out_size) ? SRW_INVALID : SRW_OK;
        break;
    }
    free(used);
    return status;
}

int srw_develop_next_jpeg_path(const char *dir, char *out, size_t out_size) {
    return srw_develop_next_jpeg_path_ex(dir, "NXD_", out, out_size);
}

int srw_develop_export_jpeg_file(const char *src_path,
                                 const char *dst_path,
                                 const srw_develop_params *params,
                                 const char *jpeg_lib_path,
                                 srw_export_stats *stats) {
    char tmpl[4096];
    srw_jpeg_file_sink *sink = NULL;
    int err = 0, status, attempt;
    if (!src_path || !dst_path || !params) return SRW_INVALID;
    if (stats) memset(stats, 0, sizeof(*stats));
    if (dst_state(dst_path) > 0) return SRW_DEV_EXISTS;
    /* Temporary sibling in the same directory with a non-photo
     * suffix ("<final>.tmp<pid>[.n]"): the factory lister ignores
     * it, and the backend creates it O_EXCL so a stale or raced
     * temp name is never truncated. Same-app exports to one
     * directory must be serialized by the caller (single camera
     * UI thread); the pid+attempt suffix keeps concurrent
     * processes from colliding mid-write. */
    if (params->temp_path) {
        /* Caller-chosen sibling: one O_EXCL attempt at exactly this
         * name. On failure the file is not ours — never unlink it. */
        if (snprintf(tmpl, sizeof(tmpl), "%s", params->temp_path)
            >= (int)sizeof(tmpl))
            return SRW_INVALID;
        sink = srw_jpeg_file_sink_open(tmpl, jpeg_lib_path, &err);
        if (!sink) return err == 3 ? SRW_DEV_JPEG : SRW_DEV_IO;
    } else {
        for (attempt = 0; attempt < 128 && !sink; attempt++) {
            int w = attempt == 0
                        ? snprintf(tmpl, sizeof(tmpl), "%s.tmp%ld", dst_path,
                                   (long)getpid())
                        : snprintf(tmpl, sizeof(tmpl), "%s.tmp%ld.%d", dst_path,
                                   (long)getpid(), attempt);
            if (w < 0 || (size_t)w >= sizeof(tmpl)) return SRW_INVALID;
            sink = srw_jpeg_file_sink_open(tmpl, jpeg_lib_path, &err);
            if (!sink) {
                if (err == 1) continue;
                return err == 3 ? SRW_DEV_JPEG : SRW_DEV_IO;
            }
        }
    }
    if (!sink) return SRW_DEV_IO;
    status = srw_develop_export_jpeg(src_path, params,
                                     srw_jpeg_file_sink_iface(sink), stats);
    if (status) {
        srw_jpeg_file_sink_destroy(sink);
        unlink(tmpl);
        return status;
    }
    if (srw_jpeg_file_sink_finalize(sink)) {
        srw_jpeg_file_sink_destroy(sink);
        unlink(tmpl);
        return SRW_DEV_IO;
    }
    {
        struct stat sb;
        if (stat(tmpl, &sb) || sb.st_size == 0) {
            srw_jpeg_file_sink_destroy(sink);
            unlink(tmpl);
            return SRW_DEV_IO;
        }
    }
    /* Final cancel gate: a cancel arriving during finish/fsync must
     * still publish nothing (the temp is ours and is removed). */
    if (params->cancel && params->cancel(params->cancel_ctx)) {
        srw_jpeg_file_sink_destroy(sink);
        unlink(tmpl);
        return SRW_DEV_CANCELLED;
    }
    status = srw_develop_publish_no_overwrite(tmpl, dst_path);
    srw_jpeg_file_sink_destroy(sink);
    if (status) unlink(tmpl);
    return status;
}
