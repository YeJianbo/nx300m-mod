/* View-assist pure logic shared by the ARM overlay daemon (view_assist.c)
 * and the host fixture: lcd_capture frame parsing/gating, effective-area
 * geometry, histogram/zebra statistics and mask rectangles. No X11, no
 * libc calls beyond <string.h> helpers the caller already links.
 *
 * Evidence base, all re-checked at runtime instead of assumed:
 * - runtime/lcd_capture.c publishes /var/run/nx300m-lcd-state.bin (4096 B,
 *   seqlock `sequence`) and /var/run/nx300m-lcd-video-<n>.yuv (64 B video
 *   header, then packed Y rows of `width` bytes, then chroma rows).
 * - A VM stock capture (outputs/firmware-runtime/lcd-video.json) shows the
 *   stills liveview on window 0: 480x720, format 0, dest (0,80) 480x720.
 * - nxui_ximage.h proves the raw->logical rotation: raw_x = H-1-logical_y,
 *   raw_y = logical_x, where the raw panel is portrait (DisplayWidth x
 *   DisplayHeight = 480x800) and the logical canvas is 800x480.
 */
#ifndef NX_VIEW_ASSIST_H
#define NX_VIEW_ASSIST_H
#include <stddef.h>
#include <string.h>

#define VA_LCD_STATE_PATH "/var/run/nx300m-lcd-state.bin"
#define VA_LCD_VIDEO_PREFIX "/var/run/nx300m-lcd-video-"
#define VA_LCD_STATE_MAGIC 0x434c584eU
#define VA_LCD_STATE_SIZE 4096U
#define VA_LCD_WINDOWS 4U
#define VA_LCD_WINDOW_SIZE 92U
#define VA_LCD_HEADER_SIZE 64U
/* Premultiplied ARGB32 canvas values; alpha lives in the top byte and is
 * consumed by the same hardware OSD path the LUT HUD uses. */
#define VA_ARGB(a,r,g,b) \
    (((unsigned)(a) << 24) | ((unsigned)(r) << 16) | ((unsigned)(g) << 8) | (unsigned)(b))

struct va_rect { int x, y, w, h; };
struct va_video {
    unsigned window, on, format, bit, address_mode;
    unsigned stride;
    unsigned width, height, x, display_width, y, display_height;
};
struct va_window {
    struct va_video video;
    unsigned configured, visible, submitted, completed, failed;
};
struct va_stats {
    unsigned hist[64];       /* Y buckets of 4 (0..63) */
    unsigned samples;
    unsigned clip95, clip99; /* sampled pixels at >=242 / >=252 */
    unsigned low_clip;       /* sampled pixels at <=4 */
    unsigned center_sum;
    unsigned center_n;
};
/* One DCIM photo identity for the ghost overlay: path plus the exact
 * (size, mtime sec+nsec) snapshot it was adopted under, so a same-name
 * rewrite and same-second bursts are distinguishable. Ordering is
 * newest-first by (mtime sec, mtime nsec, size). */
struct va_photo_candidate {
    char path[512];
    long long size;
    long mtime_sec;
    long mtime_nsec;
    long seq; /* DCF shooting sequence from the filename, -1 if none */
    int valid;
};
/* DCF sequence: the digit run right before the extension (SAM_5402.SRW
 * -> 5402). Filesystem timestamps on the card are coarse (FAT-class
 * granularity can tie exactly), so the sequence breaks same-time ties
 * before file size ever does: a same-second RAW+JPEG pair or two shots
 * inside one timestamp tick must resolve by shooting order, not by
 * whichever file happens to be larger. */
static long va_dcf_sequence(const char *path) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    const char *dot = strrchr(base, '.');
    if (!dot || dot == base) return -1;
    const char *p = dot;
    while (p > base && p[-1] >= '0' && p[-1] <= '9') p--;
    if (p == dot) return -1;
    long v = 0;
    for (const char *q = p; q < dot; q++) v = v * 10 + (*q - '0');
    return v;
}
static int va_photo_newer(const struct va_photo_candidate *a,
                          const struct va_photo_candidate *b) {
    if (a->mtime_sec != b->mtime_sec) return a->mtime_sec > b->mtime_sec;
    if (a->mtime_nsec != b->mtime_nsec) return a->mtime_nsec > b->mtime_nsec;
    if (a->seq != b->seq) return a->seq > b->seq;
    return a->size > b->size;
}
/* Same DCF stem (path without extension): a RAW+JPEG pair of one shot. */
static int va_photo_same_stem(const char *a, const char *b) {
    const char *da = strrchr(a, '.'), *db = strrchr(b, '.');
    size_t la = da ? (size_t)(da - a) : strlen(a);
    size_t lb = db ? (size_t)(db - b) : strlen(b);
    return la == lb && !strncmp(a, b, la);
}
static int va_photo_same(const struct va_photo_candidate *a,
                         const struct va_photo_candidate *b) {
    return a->valid && b->valid && a->size == b->size &&
           a->mtime_sec == b->mtime_sec && a->mtime_nsec == b->mtime_nsec &&
           !strcmp(a->path, b->path);
}
enum va_mask_mode { VA_MASK_OFF = 0, VA_MASK_65_24 = 1, VA_MASK_235 = 2 };
enum va_zebra_mode { VA_ZEBRA_OFF = 0, VA_ZEBRA_95 = 1, VA_ZEBRA_99 = 2 };

static unsigned va_rd32(const unsigned char *p) {
    return (unsigned)p[0] | ((unsigned)p[1] << 8) | ((unsigned)p[2] << 16) |
           ((unsigned)p[3] << 24);
}
static unsigned va_rd16(const unsigned char *p) {
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}
static void va_parse_video(const unsigned char *h, struct va_video *v) {
    v->window = va_rd32(h + 0);
    v->on = va_rd32(h + 4);
    v->format = va_rd32(h + 8);
    v->bit = va_rd32(h + 12);
    v->address_mode = va_rd32(h + 16);
    v->stride = va_rd16(h + 20);
    v->width = va_rd32(h + 24);
    v->height = va_rd32(h + 28);
    v->x = va_rd32(h + 32);
    v->display_width = va_rd32(h + 36);
    v->y = va_rd32(h + 40);
    v->display_height = va_rd32(h + 44);
}
/* Parse one 92-byte window record out of the 4096-byte state block. */
static void va_parse_window(const unsigned char *state, unsigned index,
                            struct va_window *w) {
    const unsigned char *p = state + 16 + index * VA_LCD_WINDOW_SIZE;
    va_parse_video(p, &w->video);
    w->configured = va_rd32(p + 64);
    w->visible = va_rd32(p + 68);
    w->submitted = va_rd32(p + 80);
    w->completed = va_rd32(p + 84);
    w->failed = va_rd32(p + 88);
}
static unsigned va_dest_w(const struct va_video *v) {
    return v->display_width ? v->display_width : v->width;
}
static unsigned va_dest_h(const struct va_video *v) {
    return v->display_height ? v->display_height : v->height;
}
/* The lcd_capture exporter's own acceptance rules (export_video), minus the
 * DMA mapping it does itself: an 8-bit, even-dimensioned, unpadded plane. */
static int va_video_exportable(const struct va_video *v) {
    if (v->window > 3 || v->on > 1 || v->format > 1 || v->bit ||
        v->address_mode > 1 || !v->width || !v->height ||
        v->width > 8192 || v->height > 8192 || ((v->width | v->height) & 1) ||
        (v->stride & 7) || (v->stride / 2) < v->width)
        return 0;
    return 1;
}
static unsigned va_frame_file_size(const struct va_video *v) {
    unsigned chroma_rows = v->height / (v->format == 0 ? 2 : 1);
    return VA_LCD_HEADER_SIZE + v->width * v->height +
           v->width * chroma_rows;
}
/* Stills-liveview gate ("原厂单张取景限定"). Reviews/playback and menus do
 * not keep a full-frame, freshly submitted video plane alive, and movie
 * liveview uses a different dest geometry; requiring the dest to cover at
 * least 85% of the raw panel height and 90% of its width keeps the overlay
 * off in every other stock screen without inventing extra signals. This
 * gate is protective: its movie/review behaviour is unverified on hardware.
 * Returns 1 and fills *out (raw dest rect) plus *index on a match. */
static int va_find_liveview(const unsigned char *state, unsigned raw_w,
                            unsigned raw_h, struct va_window *out,
                            struct va_rect *out_rect, unsigned *index) {
    if (va_rd32(state) != VA_LCD_STATE_MAGIC) return 0;
    for (unsigned i = 0; i < VA_LCD_WINDOWS; i++) {
        struct va_window w;
        va_parse_window(state, i, &w);
        if (!w.configured || !w.visible || !w.video.on || !w.completed ||
            !va_video_exportable(&w.video))
            continue;
        unsigned dw = va_dest_w(&w.video), dh = va_dest_h(&w.video);
        if (!dw || !dh || w.video.x + dw > raw_w || w.video.y + dh > raw_h)
            continue;
        if (dh * 100 < raw_h * 85 || dw * 100 < raw_w * 90) continue;
        *out = w;
        out_rect->x = (int)w.video.x;
        out_rect->y = (int)w.video.y;
        out_rect->w = (int)dw;
        out_rect->h = (int)dh;
        *index = i;
        return 1;
    }
    return 0;
}
/* Geometry-only variant for the static aids: a configured, visible plane
 * covering the same fractions counts even when no fresh frame is being
 * submitted, so grid/mask can align to the liveview dest without a frame
 * source. Visibility of the overlay itself is decided by the stock
 * shooting-state check, never by this geometry alone. */
static int va_find_liveview_geometry(const unsigned char *state,
                                     unsigned raw_w, unsigned raw_h,
                                     struct va_rect *out_rect,
                                     unsigned *index) {
    if (va_rd32(state) != VA_LCD_STATE_MAGIC) return 0;
    for (unsigned i = 0; i < VA_LCD_WINDOWS; i++) {
        struct va_window w;
        va_parse_window(state, i, &w);
        if (!w.configured || !w.visible || !va_video_exportable(&w.video))
            continue;
        unsigned dw = va_dest_w(&w.video), dh = va_dest_h(&w.video);
        if (!dw || !dh || w.video.x + dw > raw_w || w.video.y + dh > raw_h)
            continue;
        if (dh * 100 < raw_h * 85 || dw * 100 < raw_w * 90) continue;
        out_rect->x = (int)w.video.x;
        out_rect->y = (int)w.video.y;
        out_rect->w = (int)dw;
        out_rect->h = (int)dh;
        *index = i;
        return 1;
    }
    return 0;
}
/* Raw portrait panel -> logical landscape canvas (the nxui rotation):
 * logical_x = raw_y, logical_y = panel_raw_w - (raw_x + raw_w), where
 * panel_raw_w is the raw panel width (= the logical canvas height). */
static struct va_rect va_raw_to_logical(struct va_rect r, int panel_raw_w) {
    struct va_rect o;
    o.x = r.y;
    o.y = panel_raw_w - (r.x + r.w);
    o.w = r.h;
    o.h = r.w;
    return o;
}
/* Largest rect of the given aspect (num:den, landscape given) that fits
 * inside *box*, centred. Used for 65:24 and 2.35 masks. Integer math only:
 * the framebuffer path never needs float. */
static struct va_rect va_fit_aspect(struct va_rect box, unsigned num,
                                    unsigned den) {
    struct va_rect o = box;
    if (box.w <= 0 || box.h <= 0 || !num || !den) return o;
    /* box is landscape when it can hold the aspect without shrinking the
     * long side; portrait boxes fit by height instead. */
    if ((unsigned)box.w * den >= (unsigned)box.h * num) {
        o.w = (int)((unsigned)box.h * num / den);
        o.x = box.x + (box.w - o.w) / 2;
    } else {
        o.h = (int)((unsigned)box.w * den / num);
        o.y = box.y + (box.h - o.h) / 2;
    }
    if (o.w < 1) o.w = 1;
    if (o.h < 1) o.h = 1;
    return o;
}
/* EXIF orientations 5-8 transpose the stored pixels: the displayed
 * aspect swaps width and height. */
static int va_display_swapped(int orientation) {
    return orientation >= 5 && orientation <= 8;
}
/* Ghost destination rect: the photo fitted by aspect (never stretched)
 * and centred inside the effective liveview area, using its displayed
 * (orientation-applied) aspect. */
static struct va_rect va_thumb_rect(struct va_rect eff, unsigned tw,
                                    unsigned th, int orientation) {
    if (!tw || !th) return (struct va_rect){eff.x, eff.y, 0, 0};
    unsigned dw = va_display_swapped(orientation) ? th : tw;
    unsigned dh = va_display_swapped(orientation) ? tw : th;
    return va_fit_aspect(eff, dw, dh);
}
/* Dest->source sampling for one ghost pixel: dx,dy inside the dest rect
 * (dw,dh) map into stored pixels (tw,th) with the EXIF orientation
 * applied exactly once. Kept in the header so the corner mapping is
 * fixture-testable; the draw loop is a pure application of this. */
static void va_thumb_sample(int orientation, int dx, int dy, int dw, int dh,
                            unsigned tw, unsigned th, unsigned *sx_out,
                            unsigned *sy_out) {
    long long sx, sy;
    switch (orientation) {
        case 2:
            sx = (long long)(dw - 1 - dx) * (long long)tw / dw;
            sy = (long long)dy * (long long)th / dh;
            break;
        case 3:
            sx = (long long)(dw - 1 - dx) * (long long)tw / dw;
            sy = (long long)(dh - 1 - dy) * (long long)th / dh;
            break;
        case 4:
            sx = (long long)dx * (long long)tw / dw;
            sy = (long long)(dh - 1 - dy) * (long long)th / dh;
            break;
        case 5:
            sx = (long long)dy * (long long)tw / dh;
            sy = (long long)dx * (long long)th / dw;
            break;
        case 6:
            sx = (long long)dy * (long long)tw / dh;
            sy = (long long)(dw - 1 - dx) * (long long)th / dw;
            break;
        case 7:
            sx = (long long)(dh - 1 - dy) * (long long)tw / dh;
            sy = (long long)(dw - 1 - dx) * (long long)th / dw;
            break;
        case 8:
            sx = (long long)(dh - 1 - dy) * (long long)tw / dh;
            sy = (long long)dx * (long long)th / dw;
            break;
        default:
            sx = (long long)dx * (long long)tw / dw;
            sy = (long long)dy * (long long)th / dh;
            break;
    }
    if (sx < 0) sx = 0;
    if (sy < 0) sy = 0;
    if (sx >= (long long)tw) sx = (long long)tw - 1;
    if (sy >= (long long)th) sy = (long long)th - 1;
    *sx_out = (unsigned)sx;
    *sy_out = (unsigned)sy;
}
static struct va_rect va_mask_rect(struct va_rect eff, int mode) {
    if (mode == VA_MASK_65_24) return va_fit_aspect(eff, 65, 24);
    if (mode == VA_MASK_235) return va_fit_aspect(eff, 235, 100);
    return eff;
}
/* 95% / 99% of full-range luma. */
static unsigned va_zebra_threshold(int mode) {
    return mode == VA_ZEBRA_99 ? 252U : 242U;
}
/* Sampled statistics over the packed Y plane (width*height bytes, rows of
 * `stride`). Step 3 in each axis keeps a 480x720 plane near 38k samples,
 * about a millisecond of ARM time; the centre box is the middle sixth in
 * each axis. */
static void va_compute_stats(const unsigned char *y, unsigned stride,
                             unsigned w, unsigned h, unsigned step,
                             struct va_stats *s) {
    memset(s, 0, sizeof *s);
    if (!y || !stride || !w || !h || stride < w || !step) return;
    unsigned cx0 = w / 3, cx1 = (2 * w) / 3, cy0 = h / 3, cy1 = (2 * h) / 3;
    for (unsigned row = 0; row < h; row += step) {
        const unsigned char *line = y + (size_t)row * stride;
        int in_y = row >= cy0 && row < cy1;
        for (unsigned col = 0; col < w; col += step) {
            unsigned v = line[col];
            s->hist[v >> 2]++;
            s->samples++;
            if (v >= 242) s->clip95++;
            if (v >= 252) s->clip99++;
            if (v <= 4) s->low_clip++;
            if (in_y && col >= cx0 && col < cx1) {
                s->center_sum += v;
                s->center_n++;
            }
        }
    }
}
/* Percentage x10 (e.g. 3.2% -> 32) with plain integer rounding. */
static unsigned va_percent_x10(unsigned part, unsigned total) {
    if (!total) return 0;
    return (part * 1000 + total / 2) / total;
}
/* BT.601 full-range YCbCr -> RGB, the same viewing reference the LUT
 * panel's live mailbox uses (nxui_live_frame.h). Colour encoding of the
 * stock preview still needs on-camera calibration; values here are for
 * the check-focus magnifier and ghost only, never for metering claims. */
static unsigned char va_clamp8(int n) {
    return n < 0 ? 0 : n > 255 ? 255 : (unsigned char)n;
}
static void va_yuv_to_rgb(unsigned y, int cb, int cr, unsigned char *rgb) {
    rgb[0] = va_clamp8((int)y + ((359 * cr) >> 8));
    rgb[1] = va_clamp8((int)y - ((88 * cb + 183 * cr) >> 8));
    rgb[2] = va_clamp8((int)y + ((454 * cb) >> 8));
}
#endif
