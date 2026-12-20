/* Diagnostic / verification probe for the SRW develop stage.
 *
 *   srw_develop_probe info   <file.srw>
 *   srw_develop_probe cache  <file.srw> --out-prefix P
 *       [--max-w N --max-h N] [--cancel-after-polls N]
 *       writes P_cache16.bin (linear), P_disp16.bin + P_disp8.ppm
 *       (identity render) and, with --lut/--lut-cube/--strength/
 *       --tune, P_disp_lut16.bin + P_disp_lut8.ppm from the SAME
 *       cache (rows_decoded does not change between renders).
 *   srw_develop_probe export <file.srw> --out FINAL.jpg
 *       [--lut F --lut-cube F --strength N --tune a,b,c,d,e,f,g
 *        --crop original|65:24|4:3|1:1 --band 128 --quality 90
 *        --no-chroma-smooth --jpeg-lib PATH
 *        --cancel-after-polls N --null-sink]
 *   srw_develop_probe nextname <dir> [--prefix XXXX]
 *
 * Every mode prints SRWDEV lines and exits 0 only on success. */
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
#include "srw_jpeg_libjpeg.h"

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

static int64_t peak_rss_kb(void) {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters,
                             sizeof(counters)))
        return (int64_t)(counters.PeakWorkingSetSize / 1024);
    return -1;
#else
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage) == 0) return (int64_t)usage.ru_maxrss;
    return -1;
#endif
}
static double now_seconds(void) { return (double)clock() / CLOCKS_PER_SEC; }

typedef struct {
    long limit;   /* -1 = never */
    long polls;
} cancel_ctx;
static int cancel_cb(void *vctx) {
    cancel_ctx *c = (cancel_ctx *)vctx;
    if (c->limit < 0) return 0;
    return ++c->polls > c->limit;
}

static const char *arg_value(int argc, char **argv, const char *name) {
    int i;
    for (i = 0; i + 1 < argc; i++)
        if (!strcmp(argv[i], name)) return argv[i + 1];
    return NULL;
}
static int arg_flag(int argc, char **argv, const char *name) {
    int i;
    for (i = 0; i < argc; i++)
        if (!strcmp(argv[i], name)) return 1;
    return 0;
}

static int parse_tune(const char *text, int tune[SRW_TUNE_FIELDS]) {
    int i;
    const char *p = text;
    for (i = 0; i < SRW_TUNE_FIELDS; i++) {
        char *end;
        long v = strtol(p, &end, 10);
        if (end == p) return 0;
        tune[i] = (int)v;
        p = end;
        if (i + 1 < SRW_TUNE_FIELDS) {
            if (*p != ',') return 0;
            p++;
        }
    }
    return 1;
}

static int load_lut_from_args(int argc, char **argv,
                              srw_develop_params *params,
                              uint16_t *table_storage) {
    const char *d4 = arg_value(argc, argv, "--lut");
    const char *cube = arg_value(argc, argv, "--lut-cube");
    int status;
    if (d4) status = srw_lut3d_load_d4(d4, table_storage);
    else if (cube) status = srw_lut3d_load_cube(cube, table_storage);
    else return SRW_OK;
    if (status) return status;
    params->lut_table = table_storage;
    return SRW_OK;
}

static void apply_common_args(int argc, char **argv,
                              srw_develop_params *params,
                              cancel_ctx *cctx) {
    const char *text;
    text = arg_value(argc, argv, "--strength");
    if (text) params->strength = (uint32_t)strtoul(text, NULL, 10);
    text = arg_value(argc, argv, "--tune");
    if (text) parse_tune(text, params->tune);
    text = arg_value(argc, argv, "--cancel-after-polls");
    if (text) cctx->limit = strtol(text, NULL, 10);
    params->cancel = cancel_cb;
    params->cancel_ctx = cctx;
}

static int write_disp_outputs(const char *prefix, const char *suffix,
                              const srw_preview_cache *cache,
                              const srw_develop_params *params) {
    char path[4096];
    uint16_t *disp;
    FILE *f;
    size_t n = (size_t)cache->width * cache->height * 3;
    int status;
    disp = (uint16_t *)malloc(n * sizeof(uint16_t));
    if (!disp) return SRW_NOMEM;
    status = srw_preview_cache_render(cache, params, disp);
    if (status) { free(disp); return status; }
    snprintf(path, sizeof(path), "%s%s_disp16.bin", prefix, suffix);
    f = fopen(path, "wb");
    if (!f) { free(disp); return SRW_DEV_IO; }
    if (fwrite(disp, sizeof(uint16_t), n, f) != n) status = SRW_DEV_IO;
    fclose(f);
    if (!status) {
        uint8_t *bytes = (uint8_t *)malloc(n);
        if (!bytes) status = SRW_NOMEM;
        else {
            size_t i;
            for (i = 0; i < n; i++) bytes[i] = (uint8_t)(disp[i] >> 8);
            snprintf(path, sizeof(path), "%s%s_disp8.ppm", prefix, suffix);
            f = fopen(path, "wb");
            if (!f) status = SRW_DEV_IO;
            else {
                fprintf(f, "P6\n%u %u\n255\n", cache->width, cache->height);
                if (fwrite(bytes, 1, n, f) != n) status = SRW_DEV_IO;
                fclose(f);
            }
            free(bytes);
        }
    }
    free(disp);
    return status;
}

static int mode_info(const char *path) {
    srw_decoder decoder;
    srw_color_info color;
    srw_shooting_info shoot;
    const srw_info *info;
    int status = srw_decoder_open_path(&decoder, path);
    if (status) {
        printf("SRWDEV mode=info status=%d stage=open\n", status);
        return 1;
    }
    info = srw_decoder_info(&decoder);
    srw_color_info_read(&decoder, &color);
    srw_shooting_info_read(&decoder, &shoot);
    printf("SRWDEVINFO make=\"%s\" model=\"%s\" size=%ux%u orientation=%u "
           "effective=%u,%u %ux%u white=%u\n",
           info->make, info->model, info->width, info->height,
           info->orientation, info->effective_left, info->effective_top,
           info->effective_width, info->effective_height,
           info->white_level);
    printf("SRWDEVINFO wb_gain=%.6f,%.6f,%.6f has_wb=%d has_matrix=%d "
           "has_black=%d wb_raw=%u,%u,%u,%u black=%.1f,%.1f,%.1f\n",
           color.wb_gain[0], color.wb_gain[1], color.wb_gain[2],
           color.has_camera_wb, color.has_camera_matrix,
           color.has_camera_black, color.wb_raw_rggb[0],
           color.wb_raw_rggb[1], color.wb_raw_rggb[2],
           color.wb_raw_rggb[3], color.black[0], color.black[1],
           color.black[2]);
    printf("SRWDEVINFO matrix=%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f\n",
           color.matrix[0], color.matrix[1], color.matrix[2],
           color.matrix[3], color.matrix[4], color.matrix[5],
           color.matrix[6], color.matrix[7], color.matrix[8]);
    printf("SRWDEVINFO argb=%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f\n",
           color.a_rgb_cam[0], color.a_rgb_cam[1], color.a_rgb_cam[2],
           color.a_rgb_cam[3], color.a_rgb_cam[4], color.a_rgb_cam[5],
           color.a_rgb_cam[6], color.a_rgb_cam[7], color.a_rgb_cam[8]);
    printf("SRWDEVINFO datetime=\"%s\" iso=%u exposure=%.6f fnumber=%.3f "
           "focal=%.1f gps=%d %.6f,%.6f\n",
           shoot.datetime, shoot.iso, shoot.exposure_time, shoot.f_number,
           shoot.focal_length_mm, shoot.gps_present, shoot.gps_latitude,
           shoot.gps_longitude);
    printf("SRWDEV mode=info status=0 peak_rss_kb=%" PRId64 "\n",
           peak_rss_kb());
    srw_decoder_close(&decoder);
    return 0;
}

static int mode_cache(int argc, char **argv, const char *path) {
    const char *prefix = arg_value(argc, argv, "--out-prefix");
    const char *text;
    srw_preview_cache cache;
    srw_develop_params params, identity;
    uint16_t *table = NULL;
    cancel_ctx cctx;
    double start;
    int status;
    char pathbuf[4096];
    FILE *f;

    if (!prefix) {
        fprintf(stderr, "cache needs --out-prefix\n");
        return 2;
    }
    memset(&cctx, 0, sizeof(cctx));
    cctx.limit = -1;
    srw_develop_params_init(&params);
    apply_common_args(argc, argv, &params, &cctx);
    table = (uint16_t *)malloc(SRW_LUT3D_WORDS * sizeof(uint16_t));
    if (table) {
        status = load_lut_from_args(argc, argv, &params, table);
        if (status) {
            printf("SRWDEV mode=cache status=%d stage=lut\n", status);
            free(table);
            return 1;
        }
    }
    {
        uint32_t max_w = 800, max_h = 480;
        text = arg_value(argc, argv, "--max-w");
        if (text) max_w = (uint32_t)strtoul(text, NULL, 10);
        text = arg_value(argc, argv, "--max-h");
        if (text) max_h = (uint32_t)strtoul(text, NULL, 10);
        start = now_seconds();
        status = srw_preview_cache_build(path, max_w, max_h, params.cancel,
                                         params.cancel_ctx, &cache);
    }
    printf("SRWDEV mode=cache status=%d width=%u height=%u bytes=%zu "
           "rows_decoded=%" PRIu64 " key=\"%s\" cpu_seconds=%.3f "
           "peak_rss_kb=%" PRId64 "\n",
           status, cache.width, cache.height, cache.bytes,
           cache.rows_decoded, cache.key, now_seconds() - start,
           peak_rss_kb());
    if (status) {
        free(table);
        return 1;
    }
    snprintf(pathbuf, sizeof(pathbuf), "%s_cache16.bin", prefix);
    f = fopen(pathbuf, "wb");
    if (!f ||
        fwrite(cache.linear_rgb16, sizeof(uint16_t),
               (size_t)cache.width * cache.height * 3, f) !=
            (size_t)cache.width * cache.height * 3) {
        if (f) fclose(f);
        srw_preview_cache_release(&cache);
        free(table);
        printf("SRWDEV mode=cache status=io stage=write-cache\n");
        return 1;
    }
    fclose(f);
    srw_develop_params_init(&identity);
    status = write_disp_outputs(prefix, "", &cache, &identity);
    if (!status && params.lut_table)
        status = write_disp_outputs(prefix, "_lut", &cache, &params);
    printf("SRWDEV mode=cache-render status=%d rows_decoded=%" PRIu64 "\n",
           status, cache.rows_decoded);
    srw_preview_cache_release(&cache);
    free(table);
    return status ? 1 : 0;
}

/* Counting sink used with --null-sink (bands still fully processed). */
static int null_begin(void *ctx, uint32_t w, uint32_t h, uint32_t q,
                      const uint8_t *exif, size_t exif_len) {
    (void)ctx; (void)w; (void)h; (void)q; (void)exif; (void)exif_len;
    return 0;
}
static int null_write(void *ctx, const uint8_t *const *planes[], uint32_t lines) {
    uint64_t *count = (uint64_t *)ctx;
    (void)planes;
    *count += lines;
    return 0;
}
static int null_finish(void *ctx) { (void)ctx; return 0; }
static void null_abort(void *ctx) { (void)ctx; }

static int mode_export(int argc, char **argv, const char *path) {
    const char *out_path = arg_value(argc, argv, "--out");
    const char *text;
    srw_develop_params params;
    srw_export_stats stats;
    uint16_t *table = NULL;
    cancel_ctx cctx;
    double start;
    int status;

    if (!out_path && !arg_flag(argc, argv, "--null-sink")) {
        fprintf(stderr, "export needs --out (or --null-sink)\n");
        return 2;
    }
    memset(&cctx, 0, sizeof(cctx));
    cctx.limit = -1;
    srw_develop_params_init(&params);
    apply_common_args(argc, argv, &params, &cctx);
    text = arg_value(argc, argv, "--crop");
    if (text) {
        if (!strcmp(text, "65:24")) params.crop = SRW_CROP_65_24;
        else if (!strcmp(text, "4:3")) params.crop = SRW_CROP_4_3;
        else if (!strcmp(text, "1:1")) params.crop = SRW_CROP_1_1;
        else if (!strcmp(text, "original")) params.crop = SRW_CROP_ORIGINAL;
        else { fprintf(stderr, "unknown crop %s\n", text); return 2; }
    }
    text = arg_value(argc, argv, "--band");
    if (text) params.band_rows = (uint32_t)strtoul(text, NULL, 10);
    text = arg_value(argc, argv, "--quality");
    if (text) params.quality = (uint32_t)strtoul(text, NULL, 10);
    if (arg_flag(argc, argv, "--no-chroma-smooth")) params.chroma_smooth = 0;
    table = (uint16_t *)malloc(SRW_LUT3D_WORDS * sizeof(uint16_t));
    if (table) {
        status = load_lut_from_args(argc, argv, &params, table);
        if (status) {
            printf("SRWDEV mode=export status=%d stage=lut\n", status);
            free(table);
            return 1;
        }
    }
    start = now_seconds();
    if (arg_flag(argc, argv, "--null-sink")) {
        srw_jpeg_sink sink;
        uint64_t lines = 0;
        memset(&sink, 0, sizeof(sink));
        sink.ctx = &lines;
        sink.begin = null_begin;
        sink.write_imcu = null_write;
        sink.finish = null_finish;
        sink.abort = null_abort;
        status = srw_develop_export_jpeg(path, &params, &sink, &stats);
        printf("SRWDEV mode=export-null lines=%" PRIu64 "\n", lines);
    } else {
        status = srw_develop_export_jpeg_file(
            path, out_path, &params, arg_value(argc, argv, "--jpeg-lib"),
            &stats);
    }
    printf("SRWDEV mode=export status=%d out=%ux%u crop=%u,%u %ux%u "
           "rows_decoded=%" PRIu64 " bands=%u imcu=%" PRIu64
           " peak_est=%zu cancelled=%d cpu_seconds=%.3f peak_rss_kb=%" PRId64
           "\n",
           status, stats.output_width, stats.output_height, stats.crop_x,
           stats.crop_y, stats.crop_width, stats.crop_height,
           stats.rows_decoded, stats.bands, stats.imcu_written,
           stats.estimated_peak_bytes, stats.cancelled,
           now_seconds() - start, peak_rss_kb());
    free(table);
    return status == SRW_OK ? 0 : 1;
}

static int mode_nextname(int argc, char **argv, const char *dir) {
    char out[4096];
    const char *prefix = arg_value(argc, argv, "--prefix");
    int status = prefix ? srw_develop_next_jpeg_path_ex(dir, prefix, out,
                                                        sizeof(out))
                         : srw_develop_next_jpeg_path(dir, out, sizeof(out));
    printf("SRWDEV mode=nextname status=%d path=%s\n", status,
           status == SRW_OK ? out : "");
    return status == SRW_OK ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr,
                "usage: %s info|cache|export|nextname "
                "<file.srw|dir> ...\n",
                argv[0]);
        return 2;
    }
    if (!strcmp(argv[1], "info")) return mode_info(argv[2]);
    if (!strcmp(argv[1], "cache")) return mode_cache(argc, argv, argv[2]);
    if (!strcmp(argv[1], "export")) return mode_export(argc, argv, argv[2]);
    if (!strcmp(argv[1], "nextname")) return mode_nextname(argc, argv, argv[2]);
    fprintf(stderr, "unknown mode %s\n", argv[1]);
    return 2;
}
