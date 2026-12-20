/* bake_decode: bounded streaming RGB decode of an existing JPEG file
 * for the album "bake" (fast grade of a ready-made JPEG next to the
 * SRW develop path). This file is #included at the end of
 * srw_jpeg_libjpeg.c by the integrator, so it deliberately reuses
 * that TU's srw_lib_open/srw_lib_sym/srw_lib_close loaders and the
 * SRW_DEV_* codes from srw_develop.h (via srw_jpeg_libjpeg.h). It
 * must not be compiled as a standalone TU.
 *
 * Contract:
 * - denom must be 1, 2, 4 or 8; scaling happens inside libjpeg
 *   (scale_num/scale_denom set before jpeg_start_decompress), never
 *   by decoding full size and subsampling here.
 * - Rows are delivered in sensor (stored) order, one output row at a
 *   time, w/h are the scaled stored dimensions, y runs 0..h-1. No
 *   EXIF rotation is applied to pixels (a streaming row callback
 *   cannot transpose); orientation is passed through unchanged so
 *   the caller can interpret/rotate downstream. Orientation is read
 *   from the raw APP1 "Exif\0\0" TIFF IFD0 tag 0x0112 before
 *   decoding; absent or malformed EXIF yields 1, never a decode
 *   failure by itself.
 * - rgb is w*3 bytes, tightly packed R,G,B; the callback may modify
 *   it in place. A nonzero callback return stops decoding at once
 *   and is returned verbatim.
 * - Returns 0 on success. Failures use the existing codes:
 *   SRW_DEV_BAD_PARAMS (NULL path/callback or denom not 1/2/4/8),
 *   SRW_DEV_IO (open/seek/read failure), SRW_DEV_JPEG (library
 *   load/resolve, allocation, malformed/truncated/oversized input,
 *   any libjpeg warning). On any nonzero return the caller must
 *   discard rows already delivered.
 * - Bounds: regular seekable file only, at most 64 MiB (the
 *   NX_TEX_JPEG_MAX_INPUT bound), source dimensions at most
 *   8192x8192 and 8192*8192 pixels (NX_DECODE_MAX_*), checked after
 *   jpeg_read_header and before jpeg_start_decompress allocates
 *   decoder state. This file itself allocates only a 64 KiB source
 *   chunk, one RGB row, and the EXIF segment being parsed; no
 *   whole-image buffer is allocated here.
 * - Truncation: libjpeg grey-pads a short scan instead of failing,
 *   so the custom source manager records every synthetic EOI it is
 *   forced to insert at physical EOF (and any ferror); such input
 *   is rejected after decoding stops. Any libjpeg warning
 *   (emit_message level < 0) also rejects, mirroring view_assist.c.
 *   libjpeg is loaded by name exactly like the encoder sink:
 *   "libjpeg.so.8" on the camera, then the host fallbacks.
 * - CMYK/YCCK input and non-8-bit precision are rejected rather
 *   than converted silently; greyscale expands to RGB by libjpeg.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__arm__) && JPEG_LIB_VERSION == 80
/* Factory libjpeg.so.8.3.0 ABI anchors (runtime/jpeg_decode.c). */
typedef char bake_dec_abi_size[sizeof(struct jpeg_decompress_struct) == 504 ? 1 : -1];
typedef char bake_dec_abi_scale[offsetof(struct jpeg_decompress_struct, scale_denom) == 0x34 ? 1 : -1];
typedef char bake_dec_abi_outw[offsetof(struct jpeg_decompress_struct, output_width) == 0x80 ? 1 : -1];
#endif

#define BAKE_DEC_MAX_FILE_BYTES (64u * 1024u * 1024u)
#define BAKE_DEC_MAX_DIM 8192u
#define BAKE_DEC_MAX_PIXELS (8192ull * 8192ull)
#define BAKE_DEC_SRC_BYTES 65536u

typedef struct {
    struct jpeg_error_mgr pub;
    jmp_buf jump;
    int warnings;
} bake_dec_error;

typedef boolean (*bake_dec_resync_fn)(j_decompress_ptr, int);

typedef struct {
    struct jpeg_source_mgr pub;
    FILE *fp;
    unsigned char *buffer;
    size_t capacity;
    unsigned long long fed;
    int saw_fake_eoi;
    int io_error;
    int oversize;
    bake_dec_resync_fn p_resync; /* NULL when the library lacks it */
} bake_dec_source;

/* Resolved decompress entry points (sink-style dlsym table). */
typedef struct jpeg_error_mgr *(*bake_dec_std_error_fn)(struct jpeg_error_mgr *);
typedef void (*bake_dec_create_fn)(j_decompress_ptr, int, size_t);
typedef void (*bake_dec_destroy_fn)(j_decompress_ptr);
typedef int (*bake_dec_read_header_fn)(j_decompress_ptr, boolean);
typedef boolean (*bake_dec_start_fn)(j_decompress_ptr);
typedef JDIMENSION (*bake_dec_read_lines_fn)(j_decompress_ptr, JSAMPARRAY,
                                             JDIMENSION);
typedef boolean (*bake_dec_finish_fn)(j_decompress_ptr);

typedef struct {
    struct jpeg_decompress_struct cinfo;
    bake_dec_error error;
    bake_dec_source src;
    void *lib;
    unsigned char *rowbuf, *app1;
    size_t app1_bytes;
    int created;
    bake_dec_std_error_fn p_std_error;
    bake_dec_create_fn p_create;
    bake_dec_destroy_fn p_destroy;
    bake_dec_read_header_fn p_read_header;
    bake_dec_start_fn p_start;
    bake_dec_read_lines_fn p_read_lines;
    bake_dec_finish_fn p_finish;
} bake_dec_ctx;

static void bake_dec_error_exit(j_common_ptr cinfo) {
    bake_dec_error *err = (bake_dec_error *)cinfo->err;
    longjmp(err->jump, 1);
}
static void bake_dec_silent(j_common_ptr cinfo) { (void)cinfo; }
static void bake_dec_emit_message(j_common_ptr cinfo, int level) {
    if (level < 0) {
        bake_dec_error *err = (bake_dec_error *)cinfo->err;
        err->warnings++;
    }
}

/* Insert the fake EOI libjpeg expects from a source manager at EOF
 * and remember that we had to: a stream that needed one was cut
 * short, no matter how plausible the padded rows look. */
static void bake_dec_insert_fake_eoi(bake_dec_source *src) {
    src->saw_fake_eoi = 1;
    src->buffer[0] = 0xff;
    src->buffer[1] = 0xd9;
    src->pub.next_input_byte = src->buffer;
    src->pub.bytes_in_buffer = 2;
}
static void bake_dec_refill(bake_dec_source *src) {
    size_t n;
    src->pub.next_input_byte = src->buffer;
    src->pub.bytes_in_buffer = 0;
    if (src->io_error || src->oversize) {
        bake_dec_insert_fake_eoi(src);
        return;
    }
    n = fread(src->buffer, 1, src->capacity, src->fp);
    if (n == 0) {
        if (ferror(src->fp)) src->io_error = 1;
        bake_dec_insert_fake_eoi(src);
        return;
    }
    src->fed += (unsigned long long)n;
    if (src->fed > (unsigned long long)BAKE_DEC_MAX_FILE_BYTES) {
        src->oversize = 1;
        bake_dec_insert_fake_eoi(src);
        return;
    }
    if (n < src->capacity && ferror(src->fp)) src->io_error = 1;
    src->pub.next_input_byte = src->buffer;
    src->pub.bytes_in_buffer = n;
}
static void bake_dec_init_source(j_decompress_ptr cinfo) {
    bake_dec_source *src = (bake_dec_source *)cinfo->src;
    src->pub.next_input_byte = src->buffer;
    src->pub.bytes_in_buffer = 0;
}
static boolean bake_dec_fill_input(j_decompress_ptr cinfo) {
    bake_dec_refill((bake_dec_source *)cinfo->src);
    return TRUE;
}
static void bake_dec_skip_input(j_decompress_ptr cinfo, long num_bytes) {
    bake_dec_source *src = (bake_dec_source *)cinfo->src;
    if (num_bytes <= 0) return;
    while (num_bytes > 0) {
        size_t chunk;
        if (src->pub.bytes_in_buffer == 0) {
            bake_dec_refill(src);
            if (src->saw_fake_eoi) return;
            continue;
        }
        chunk = src->pub.bytes_in_buffer;
        if ((unsigned long)chunk > (unsigned long)num_bytes)
            chunk = (size_t)num_bytes;
        src->pub.next_input_byte += chunk;
        src->pub.bytes_in_buffer -= chunk;
        num_bytes -= (long)chunk;
    }
}
static boolean bake_dec_resync(j_decompress_ptr cinfo, int desired) {
    bake_dec_source *src = (bake_dec_source *)cinfo->src;
    if (src->p_resync) return src->p_resync(cinfo, desired);
    return FALSE;
}
static void bake_dec_term_source(j_decompress_ptr cinfo) { (void)cinfo; }

/* ------------------------------------------------------------------ */
/* APP1 EXIF orientation (IFD0 tag 0x0112), 1 when absent/malformed  */
/* ------------------------------------------------------------------ */

static unsigned bake_dec_rd16(const unsigned char *p, int le) {
    return le ? (unsigned)p[0] | ((unsigned)p[1] << 8)
              : ((unsigned)p[0] << 8) | (unsigned)p[1];
}
static unsigned bake_dec_rd32(const unsigned char *p, int le) {
    if (le)
        return (unsigned)p[0] | ((unsigned)p[1] << 8) |
               ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
    return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) |
           ((unsigned)p[2] << 8) | (unsigned)p[3];
}
static unsigned bake_dec_tiff_orientation(const unsigned char *tiff,
                                          size_t tiff_len) {
    int le;
    unsigned ifd_off, count, i;
    size_t remaining;
    if (tiff_len < 8) return 1;
    if (tiff[0] == 'I' && tiff[1] == 'I') le = 1;
    else if (tiff[0] == 'M' && tiff[1] == 'M') le = 0;
    else return 1;
    if (bake_dec_rd16(tiff + 2, le) != 42) return 1;
    ifd_off = bake_dec_rd32(tiff + 4, le);
    if ((size_t)ifd_off > tiff_len) return 1;
    remaining = tiff_len - (size_t)ifd_off;
    if (remaining < 2) return 1;
    count = bake_dec_rd16(tiff + ifd_off, le);
    if ((size_t)count > (remaining - 2) / 12) return 1;
    for (i = 0; i < count; i++) {
        const unsigned char *entry = tiff + ifd_off + 2 + (size_t)i * 12;
        unsigned type, cnt;
        if (bake_dec_rd16(entry, le) != 274) continue;
        type = bake_dec_rd16(entry + 2, le);
        cnt = bake_dec_rd32(entry + 4, le);
        if (cnt == 0) return 1;
        /* First value: inline when it fits the 4-byte field, else an
         * offset from the TIFF base. Each branch returns its own
         * validated value directly. v is volatile: bake_decode
         * setjmps and gcc inlining this parser into it otherwise
         * warns (-Wclobbered) on these locals. */
        if (type == 3) {          /* SHORT */
            volatile unsigned v;
            if (cnt > 2) {
                unsigned off = bake_dec_rd32(entry + 8, le);
                if ((size_t)off > tiff_len || tiff_len - (size_t)off < 2)
                    return 1;
                v = bake_dec_rd16(tiff + off, le);
            } else {
                v = bake_dec_rd16(entry + 8, le);
            }
            return (v >= 1 && v <= 8) ? v : 1;
        } else if (type == 4) {   /* LONG */
            volatile unsigned v;
            if (cnt > 1) {
                unsigned off = bake_dec_rd32(entry + 8, le);
                if ((size_t)off > tiff_len || tiff_len - (size_t)off < 4)
                    return 1;
                v = bake_dec_rd32(tiff + off, le);
            } else {
                v = bake_dec_rd32(entry + 8, le);
            }
            return (v >= 1 && v <= 8) ? v : 1;
        } else {
            return 1;
        }
    }
    return 1;
}
/* Walk markers before SOS looking for an Exif APP1. Bounded by the
 * caller-side 64 MiB file cap and by segment lengths; any failure
 * simply yields orientation 1 (the decoder judges the file). */
static unsigned bake_dec_exif_orientation(FILE *fp, bake_dec_ctx *ctx) {
    unsigned char soi[2];
    if (fread(soi, 1, 2, fp) != 2 || soi[0] != 0xff || soi[1] != 0xd8)
        return 1;
    for (;;) {
        int c;
        unsigned marker, seglen, payload;
        unsigned char lenbuf[2];
        do {
            c = fgetc(fp);
            if (c == EOF) return 1;
        } while (c != 0xff);
        do {
            c = fgetc(fp);
            if (c == EOF) return 1;
        } while (c == 0xff);
        marker = (unsigned)c;
        if (marker == 0xd9 || marker == 0xda) return 1; /* EOI / SOS */
        if (marker == 0x01 || (marker >= 0xd0 && marker <= 0xd8))
            continue; /* standalone: TEM, RSTn, SOI */
        if (fread(lenbuf, 1, 2, fp) != 2) return 1;
        seglen = ((unsigned)lenbuf[0] << 8) | (unsigned)lenbuf[1];
        if (seglen < 2) return 1;
        payload = seglen - 2;
        if (marker == 0xe1 && payload >= 6) { /* APP1 */
            unsigned char *seg = (unsigned char *)malloc(payload);
            unsigned orientation;
            if (!seg) return 1;
            if (fread(seg, 1, payload, fp) != payload) {
                free(seg);
                return 1;
            }
            if (memcmp(seg, "Exif\0\0", 6) != 0) {
                free(seg);
                continue; /* XMP/other APP1: keep looking */
            }
            orientation = bake_dec_tiff_orientation(seg + 6, payload - 6);
            ctx->app1 = seg;
            ctx->app1_bytes = payload;
            return orientation;
        }
        if (fseek(fp, (long)payload, SEEK_CUR) != 0) return 1;
    }
}

/* ------------------------------------------------------------------ */
/* bake_decode                                                         */
/* ------------------------------------------------------------------ */

/* Row callback: w/h are the scaled stored dimensions, y is the
 * sensor-order row index, rgb holds w*3 tightly packed bytes the
 * callback may modify in place. Nonzero return stops the decode
 * immediately and is returned verbatim. */
int bake_decode(const char *path, unsigned denom,
                int (*row)(void *user, unsigned w, unsigned h,
                           unsigned orientation, unsigned y,
                           unsigned char *rgb),
                void *user, int (*header)(void *, unsigned, unsigned, unsigned,
                                          const unsigned char *, size_t)) {
    FILE *volatile fp;
    bake_dec_ctx *volatile ctx = NULL;
    volatile int status = SRW_DEV_JPEG;
    long file_size;
    unsigned orientation;
    unsigned src_w, src_h, out_w = 0, out_h = 0, y;
    size_t i;

    if (!path || !row || (denom != 1 && denom != 2 && denom != 4 && denom != 8))
        return SRW_DEV_BAD_PARAMS;

    fp = fopen(path, "rb");
    if (!fp) return SRW_DEV_IO;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return SRW_DEV_IO;
    }
    file_size = ftell(fp);
    if (file_size < 0 ||
        (unsigned long long)file_size >
            (unsigned long long)BAKE_DEC_MAX_FILE_BYTES) {
        fclose(fp);
        return SRW_DEV_JPEG;
    }
    if (file_size == 0) {
        fclose(fp);
        return SRW_DEV_JPEG;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return SRW_DEV_IO;
    }

    ctx = (bake_dec_ctx *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        fclose(fp);
        return SRW_DEV_JPEG;
    }
    orientation = bake_dec_exif_orientation(fp, ctx);
    if (fseek(fp, 0, SEEK_SET)) { status = SRW_DEV_IO; goto cleanup; }
    ctx->src.fp = fp;
    ctx->src.capacity = BAKE_DEC_SRC_BYTES;
    ctx->src.buffer = (unsigned char *)malloc(ctx->src.capacity);
    if (!ctx->src.buffer) goto cleanup;
    {
        static const char *names[] = {"libjpeg.so.8", "jpeg8.dll",
                                      "libjpeg.so.62", "libjpeg.dll"};
        for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            ctx->lib = srw_lib_open(names[i]);
            if (ctx->lib) break;
        }
    }
    if (!ctx->lib) goto cleanup;
    ctx->p_std_error = (bake_dec_std_error_fn)(void *)srw_lib_sym(ctx->lib, "jpeg_std_error");
    ctx->p_create = (bake_dec_create_fn)(void *)srw_lib_sym(ctx->lib, "jpeg_CreateDecompress");
    ctx->p_destroy = (bake_dec_destroy_fn)(void *)srw_lib_sym(ctx->lib, "jpeg_destroy_decompress");
    ctx->p_read_header = (bake_dec_read_header_fn)(void *)srw_lib_sym(ctx->lib, "jpeg_read_header");
    ctx->p_start = (bake_dec_start_fn)(void *)srw_lib_sym(ctx->lib, "jpeg_start_decompress");
    ctx->p_read_lines = (bake_dec_read_lines_fn)(void *)srw_lib_sym(ctx->lib, "jpeg_read_scanlines");
    ctx->p_finish = (bake_dec_finish_fn)(void *)srw_lib_sym(ctx->lib, "jpeg_finish_decompress");
    ctx->src.p_resync = (bake_dec_resync_fn)(void *)srw_lib_sym(ctx->lib, "jpeg_resync_to_restart");
    if (!ctx->p_std_error || !ctx->p_create || !ctx->p_destroy ||
        !ctx->p_read_header || !ctx->p_start || !ctx->p_read_lines ||
        !ctx->p_finish)
        goto cleanup;

    if (setjmp(ctx->error.jump)) {
        status = ctx->src.io_error ? SRW_DEV_IO : SRW_DEV_JPEG;
        goto cleanup;
    }
    ctx->cinfo.err = ctx->p_std_error(&ctx->error.pub);
    ctx->error.pub.error_exit = bake_dec_error_exit;
    ctx->error.pub.emit_message = bake_dec_emit_message;
    ctx->error.pub.output_message = bake_dec_silent;
    ctx->error.pub.trace_level = 0;
    ctx->p_create(&ctx->cinfo, JPEG_LIB_VERSION, sizeof(ctx->cinfo));
    ctx->created = 1;
    ctx->src.pub.init_source = bake_dec_init_source;
    ctx->src.pub.fill_input_buffer = bake_dec_fill_input;
    ctx->src.pub.skip_input_data = bake_dec_skip_input;
    ctx->src.pub.resync_to_restart = bake_dec_resync;
    ctx->src.pub.term_source = bake_dec_term_source;
    ctx->cinfo.src = &ctx->src.pub;
    if (ctx->p_read_header(&ctx->cinfo, TRUE) != JPEG_HEADER_OK)
        goto cleanup;
    src_w = (unsigned)ctx->cinfo.image_width;
    src_h = (unsigned)ctx->cinfo.image_height;
    if (!src_w || !src_h || src_w > BAKE_DEC_MAX_DIM ||
        src_h > BAKE_DEC_MAX_DIM ||
        (unsigned long long)src_w * (unsigned long long)src_h >
            BAKE_DEC_MAX_PIXELS)
        goto cleanup;
    if (ctx->cinfo.data_precision != 8 ||
        ctx->cinfo.jpeg_color_space == JCS_CMYK ||
        ctx->cinfo.jpeg_color_space == JCS_YCCK ||
        ctx->cinfo.num_components < 1 || ctx->cinfo.num_components > 4)
        goto cleanup;
    if (src_w < 2 || src_h < 2 || ctx->cinfo.progressive_mode ||
        ctx->cinfo.comps_in_scan != ctx->cinfo.num_components) goto cleanup;
    if (header) {
        int rc = header(user, src_w, src_h, orientation,
                        ctx->app1 ? ctx->app1 + 6 : NULL,
                        ctx->app1 ? ctx->app1_bytes - 6 : 0);
        if (rc) { status = rc; goto cleanup; }
    }
    ctx->cinfo.scale_num = 1;
    ctx->cinfo.scale_denom = denom;
    ctx->cinfo.out_color_space = JCS_RGB;
    if (!ctx->p_start(&ctx->cinfo)) goto cleanup;
    out_w = (unsigned)ctx->cinfo.output_width;
    out_h = (unsigned)ctx->cinfo.output_height;
    if (!out_w || !out_h || out_w > src_w || out_h > src_h ||
        ctx->cinfo.output_components != 3)
        goto cleanup;
    /* out_w <= src_w <= BAKE_DEC_MAX_DIM above, so *3 cannot wrap. */
    ctx->rowbuf = (unsigned char *)malloc((size_t)out_w * 3u);
    if (!ctx->rowbuf) goto cleanup;
    {
        JSAMPROW rows[1];
        rows[0] = ctx->rowbuf;
        for (y = 0; y < out_h; y++) {
            int rc;
            if (ctx->p_read_lines(&ctx->cinfo, rows, 1) != 1)
                goto cleanup;
            /* A synthetic EOI here means this row (and the rest)
             * was fabricated from a truncated stream: stop before
             * handing it to the caller. */
            if (ctx->src.io_error) {
                status = SRW_DEV_IO;
                goto cleanup;
            }
            if (ctx->src.saw_fake_eoi || ctx->src.oversize)
                goto cleanup;
            rc = row(user, out_w, out_h, orientation, y, ctx->rowbuf);
            if (rc != 0) {
                status = rc;
                goto cleanup;
            }
        }
    }
    if (!ctx->p_finish(&ctx->cinfo)) goto cleanup;
    if (ctx->src.io_error)
        status = SRW_DEV_IO;
    else if (ctx->src.saw_fake_eoi || ctx->src.oversize ||
             ctx->error.warnings > 0)
        status = SRW_DEV_JPEG;
    else
        status = SRW_DEV_OK;

cleanup:
    if (ctx) {
        if (ctx->created && ctx->lib && ctx->p_destroy) {
            if (!setjmp(ctx->error.jump)) ctx->p_destroy(&ctx->cinfo);
        }
        free(ctx->app1);
        free(ctx->rowbuf);
        free(ctx->src.buffer);
        srw_lib_close(ctx->lib);
        free(ctx);
    }
    if (fp) fclose(fp);
    return status;
}
