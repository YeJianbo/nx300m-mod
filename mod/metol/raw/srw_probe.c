/* Diagnostic probe for the NX300M SRW streaming decoder (srw.c).
 *
 * Host and ARM (armv7, soft-float) builds share this source:
 *
 *   srw_probe info    <file.srw>
 *   srw_probe decode  <file.srw> [--raw-out <uint16-le.bin>]
 *   srw_probe band    <file.srw> <y0> <y1> --out <uint16-le.bin>
 *   srw_probe preview <file.srw> --out-prefix <prefix> [--wb r,g,b]
 *       writes <prefix>_preview16.bin  (factor-2 linear RGB16)
 *       and    <prefix>_preview8.ppm   (8-bit, probe-side gamma 1/2.2
 *                                       for viewing only; the decoder
 *                                       itself stays linear)
 *
 * decode/band/preview print one "SRWSTAT ..." line with row/sample
 * checksums, decoder counters, wall time via clock(), and peak RSS
 * (getrusage on POSIX, GetProcessMemoryInfo on Windows) so host and
 * ARM runs can be compared. Exit code is 0 only on SRW_OK.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#include "srw.h"

#include <inttypes.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

static const char *status_name(int status) {
    switch (status) {
    case SRW_OK: return "ok";
    case SRW_IO: return "io";
    case SRW_INVALID: return "invalid";
    case SRW_UNSUPPORTED: return "unsupported";
    case SRW_NOMEM: return "nomem";
    case SRW_LIMIT: return "limit";
    case SRW_ABORTED: return "aborted";
    default: return "unknown";
    }
}

static int64_t peak_rss_kb(void) {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters,
                             sizeof(counters)))
        return (int64_t)(counters.PeakWorkingSetSize / 1024);
    return -1;
#else
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage) == 0)
        return (int64_t)usage.ru_maxrss; /* KiB on Linux */
    return -1;
#endif
}

static double now_seconds(void) {
    return (double)clock() / (double)CLOCKS_PER_SEC;
}

static void print_info(const srw_info *info) {
    printf("SRWINFO make=\"%s\" model=\"%s\" width=%u height=%u "
           "bps=%u compression=0x%x orientation=%u\n",
           info->make, info->model, info->width, info->height,
           info->bits_per_sample, info->compression, info->orientation);
    printf("SRWINFO row_table=0x%x data_base=0x%x strip_bytes=%u "
           "rows_per_strip=%u\n",
           info->row_table_offset, info->data_base_offset,
           info->strip_bytes, info->rows_per_strip);
    printf("SRWINFO cfa_repeat=%ux%u pattern=%u,%u,%u,%u has_cfa=%u\n",
           info->cfa_repeat_cols, info->cfa_repeat_rows,
           info->cfa_pattern[0], info->cfa_pattern[1],
           info->cfa_pattern[2], info->cfa_pattern[3], info->has_cfa);
    printf("SRWINFO black=%u white=%u effective=%u,%u %ux%u\n",
           info->black_level, info->white_level, info->effective_left,
           info->effective_top, info->effective_width,
           info->effective_height);
}

typedef struct {
    uint64_t samples;
    uint64_t sum;
    uint64_t sum_sq;
    uint32_t min_value, max_value;
    uint16_t first_row[16];
    uint16_t last_row[16];
    uint32_t width;
    FILE *out; /* optional raw uint16-LE dump */
    int io_failed;
} stats_ctx;

static void stats_add(stats_ctx *ctx, uint32_t value) {
    ctx->samples++;
    ctx->sum += value;
    ctx->sum_sq += (uint64_t)value * value;
    if (value < ctx->min_value) ctx->min_value = value;
    if (value > ctx->max_value) ctx->max_value = value;
}

static int stats_row(void *vctx, uint32_t y, const uint16_t *row,
                     uint32_t width) {
    stats_ctx *ctx = (stats_ctx *)vctx;
    uint32_t x, n;
    (void)y;
    if (!ctx->width) {
        ctx->width = width;
        ctx->min_value = 0xffffffffu;
        n = width < 16 ? width : 16;
        for (x = 0; x < n; x++) ctx->first_row[x] = row[x];
    }
    for (x = 0; x < width; x++) stats_add(ctx, row[x]);
    n = width < 16 ? width : 16;
    for (x = 0; x < n; x++) ctx->last_row[x] = row[x];
    if (ctx->out) {
        /* Rows are little-endian on host and on ARM Linux targets
         * used here (x86 and armv7 both LE); write host order. */
        if (fwrite(row, sizeof(uint16_t), width, ctx->out) != width)
            ctx->io_failed = 1;
    }
    return ctx->io_failed ? 1 : 0;
}

static void print_stats(const char *mode, int status, const stats_ctx *ctx,
                        const srw_decoder *decoder, double cpu_seconds) {
    const srw_stats *stats = srw_decoder_stats(decoder);
    printf("SRWSTAT mode=%s status=%s(%d) samples=%" PRIu64 " sum=%" PRIu64
           " sum_sq=%" PRIu64 " min=%u max=%u\n",
           mode, status_name(status), status, ctx->samples, ctx->sum,
           ctx->sum_sq, ctx->min_value, ctx->max_value);
    printf("SRWSTAT rows_decoded=%" PRIu64 " blocks=%" PRIu64
           " discarded=%" PRIu64 " bytes_read=%" PRIu64
           " max_len=%u buffer_bytes=%u\n",
           stats->rows_decoded, stats->blocks_decoded,
           stats->values_discarded, stats->bytes_read,
           stats->max_length_seen, stats->buffer_bytes);
    printf("SRWSTAT cpu_seconds=%.3f peak_rss_kb=%" PRId64 "\n", cpu_seconds,
           peak_rss_kb());
    printf("SRWSTAT first_row=");
    {
        uint32_t i, n = ctx->width < 16 ? ctx->width : 16;
        for (i = 0; i < n; i++)
            printf("%s%u", i ? "," : "", ctx->first_row[i]);
    }
    printf(" last_row=");
    {
        uint32_t i, n = ctx->width < 16 ? ctx->width : 16;
        for (i = 0; i < n; i++)
            printf("%s%u", i ? "," : "", ctx->last_row[i]);
    }
    printf("\n");
}

typedef struct {
    FILE *bin16;
    FILE *ppm;
    uint32_t width;
    uint32_t white_level;
    int io_failed;
    uint64_t samples;
    uint64_t sum;
    uint64_t sum_sq;
    uint32_t min_value;
    uint32_t max_value;
    uint16_t first_samples[16];
    uint16_t last_samples[16];
    uint32_t first_seen;
} preview_ctx;

static int preview_row(void *vctx, uint32_t y, const uint16_t *rgb,
                       uint32_t width) {
    preview_ctx *ctx = (preview_ctx *)vctx;
    uint32_t x;
    static uint8_t gamma_lut[4096];
    static int gamma_ready = 0;
    (void)y;
    if (!gamma_ready) {
        uint32_t v;
        for (v = 0; v < 4096; v++) {
            double linear = (double)v / 4095.0;
            long g = lrint(pow(linear, 1.0 / 2.2) * 255.0);
            gamma_lut[v] = (uint8_t)(g < 0 ? 0 : (g > 255 ? 255 : g));
        }
        gamma_ready = 1;
    }
    for (x = 0; x < width * 3; x++) {
        uint32_t v = rgb[x];
        if (!ctx->first_seen && ctx->samples < 16)
            ctx->first_samples[ctx->samples] = (uint16_t)v;
        if (x < 16) ctx->last_samples[x] = (uint16_t)v;
        ctx->samples++;
        ctx->sum += v;
        ctx->sum_sq += (uint64_t)v * v;
        if (v < ctx->min_value) ctx->min_value = v;
        if (v > ctx->max_value) ctx->max_value = v;
    }
    ctx->first_seen = 1;
    if (ctx->bin16 &&
        fwrite(rgb, sizeof(uint16_t), (size_t)width * 3, ctx->bin16) !=
            (size_t)width * 3)
        ctx->io_failed = 1;
    if (ctx->ppm) {
        uint8_t *bytes = (uint8_t *)malloc((size_t)width * 3);
        if (!bytes) {
            ctx->io_failed = 1;
            return 1;
        }
        for (x = 0; x < width * 3; x++) {
            uint32_t v = rgb[x];
            bytes[x] = v <= 4095 ? gamma_lut[v] : 255;
        }
        if (fwrite(bytes, 1, (size_t)width * 3, ctx->ppm) !=
            (size_t)width * 3)
            ctx->io_failed = 1;
        free(bytes);
    }
    return ctx->io_failed ? 1 : 0;
}

int main(int argc, char **argv) {
    srw_decoder decoder;
    const srw_info *info;
    int status;

    if (argc < 3) {
        fprintf(stderr,
                "usage: %s info|decode|band|preview <file.srw> ...\n",
                argv[0]);
        return 2;
    }
    status = srw_decoder_open_path(&decoder, argv[2]);
    if (status) {
        printf("SRWSTAT mode=%s status=%s(%d) stage=open\n", argv[1],
               status_name(status), status);
        return 1;
    }
    info = srw_decoder_info(&decoder);
    print_info(info);

    if (!strcmp(argv[1], "info")) {
        srw_decoder_close(&decoder);
        return 0;
    }

    if (!strcmp(argv[1], "decode") || !strcmp(argv[1], "band")) {
        stats_ctx ctx;
        double start = now_seconds();
        uint32_t y0 = 0, y1 = info->height;
        const char *out_path = NULL;
        int i;
        memset(&ctx, 0, sizeof(ctx));
        if (!strcmp(argv[1], "band")) {
            if (argc < 5) {
                fprintf(stderr, "band needs <y0> <y1>\n");
                srw_decoder_close(&decoder);
                return 2;
            }
            y0 = (uint32_t)strtoul(argv[3], NULL, 0);
            y1 = (uint32_t)strtoul(argv[4], NULL, 0);
        }
        for (i = 3; i + 1 < argc; i++) {
            if (!strcmp(argv[i], "--raw-out") ||
                !strcmp(argv[i], "--out"))
                out_path = argv[i + 1];
        }
        if (out_path) {
            ctx.out = fopen(out_path, "wb");
            if (!ctx.out) {
                fprintf(stderr, "cannot open output %s\n", out_path);
                srw_decoder_close(&decoder);
                return 1;
            }
        }
        status = srw_decode_rows(&decoder, y0, y1, stats_row, &ctx);
        if (ctx.out) {
            fclose(ctx.out);
            ctx.out = NULL;
        }
        if (ctx.io_failed && status == SRW_ABORTED) status = SRW_IO;
        print_stats(argv[1], status, &ctx, &decoder,
                    now_seconds() - start);
        srw_decoder_close(&decoder);
        return status == SRW_OK ? 0 : 1;
    }

    if (!strcmp(argv[1], "preview")) {
        preview_ctx ctx;
        float wb[3] = {1.0f, 1.0f, 1.0f};
        /* gamma LUT is built for 12-bit values (4095) in preview_row */
        const float *wb_ptr = NULL;
        const char *prefix = NULL;
        char path16[4096], path8[4096];
        double start = now_seconds();
        uint64_t samples = 0;
        int i;
        memset(&ctx, 0, sizeof(ctx));
        ctx.white_level = info->white_level ? info->white_level : 1;
        ctx.min_value = 0xffffffffu;
        for (i = 3; i + 1 < argc; i++) {
            if (!strcmp(argv[i], "--out-prefix")) prefix = argv[i + 1];
            if (!strcmp(argv[i], "--wb")) {
                if (sscanf(argv[i + 1], "%f,%f,%f", &wb[0], &wb[1],
                           &wb[2]) == 3)
                    wb_ptr = wb;
            }
        }
        if (!prefix) {
            fprintf(stderr, "preview needs --out-prefix <prefix>\n");
            srw_decoder_close(&decoder);
            return 2;
        }
        if (snprintf(path16, sizeof(path16), "%s_preview16.bin",
                     prefix) >= (int)sizeof(path16) ||
            snprintf(path8, sizeof(path8), "%s_preview8.ppm",
                     prefix) >= (int)sizeof(path8)) {
            fprintf(stderr, "output prefix too long\n");
            srw_decoder_close(&decoder);
            return 1;
        }
        ctx.bin16 = fopen(path16, "wb");
        ctx.ppm = fopen(path8, "wb");
        if (!ctx.bin16 || !ctx.ppm) {
            fprintf(stderr, "cannot open preview outputs\n");
            if (ctx.bin16) fclose(ctx.bin16);
            if (ctx.ppm) fclose(ctx.ppm);
            srw_decoder_close(&decoder);
            return 1;
        }
        fprintf(ctx.ppm, "P6\n%u %u\n255\n", info->width / 2,
                info->height / 2);
        status = srw_decode_preview_rgb16(&decoder, wb_ptr, preview_row,
                                          &ctx);
        if (ctx.bin16) fclose(ctx.bin16);
        if (ctx.ppm) fclose(ctx.ppm);
        if (ctx.io_failed && status == SRW_ABORTED) status = SRW_IO;
        (void)samples;
        {
            stats_ctx shown;
            uint32_t i;
            memset(&shown, 0, sizeof(shown));
            shown.samples = ctx.samples;
            shown.sum = ctx.sum;
            shown.sum_sq = ctx.sum_sq;
            shown.min_value = ctx.min_value == 0xffffffffu ? 0 : ctx.min_value;
            shown.max_value = ctx.max_value;
            shown.width = info->width / 2 * 3;
            for (i = 0; i < 16; i++) shown.first_row[i] = ctx.first_samples[i];
            for (i = 0; i < 16; i++) shown.last_row[i] = ctx.last_samples[i];
            print_stats("preview", status, &shown, &decoder,
                        now_seconds() - start);
        }
        srw_decoder_close(&decoder);
        return status == SRW_OK ? 0 : 1;
    }

    fprintf(stderr, "unknown mode %s\n", argv[1]);
    srw_decoder_close(&decoder);
    return 2;
}
