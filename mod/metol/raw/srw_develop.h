/* NX300M SRW develop stage (roadmap R02-R06, compute + file output).
 *
 * This layer sits on top of the verified streaming decoder in srw.h
 * (srw_decode_rows / srw_decoder_open_path). It does NOT reimplement
 * SRW decompression and never touches the embedded JPEG.
 *
 * Colour path (shared verbatim by the linear preview cache, the
 * on-screen render and the full-size JPEG export):
 *
 *   Bayer rows (post-transpose, effective area)
 *     -> bilinear demosaic (GRBG for the Samsung 3714-row readout,
 *        pattern parity taken from absolute sensor coordinates)
 *     -> per-channel black subtraction (MakerNote 0xa028)
 *     -> camera white-balance gains (MakerNote 0xa021, RGGB order
 *        mapped through LibRaw's RGGB_2_RGBG; NEVER 0xa022 auto WB)
 *     -> colour matrix (MakerNote 0xa032 /256 = camera->Adobe RGB,
 *        left-multiplied by LibRaw's rgb_aRGB to reach linear sRGB)
 *        normalised by the green gain and the white level
 *     => linear sRGB working values, nominal [0,1]
 *     -> display curve (sRGB electro-optical transfer inverse,
 *        4097-point table with linear interpolation, no powf in the
 *        per-pixel loop)
 *     -> optional 9x9x9 3D LUT (D4 planes, trilinear), blended with
 *        the pre-LUT colour by params.strength (0..100)
 *     -> seven saved adjustments (brightness, contrast, saturation,
 *        temperature, tint, shadows, highlights; -10..10 each, same
 *        formulae as lut_tune.h nx_tune_table) applied to the LUT
 *        output, i.e. after the LUT like the camera tune path.
 *
 * The preview cache stores the *linear* stage (after WB+matrix,
 * before curve/LUT/adjustments) downsampled by an integer box
 * factor to fit the caller's screen box and a hard 2 MiB ceiling,
 * already rotated to display orientation. Switching LUT, strength
 * or any adjustment re-renders from the cache only; the SRW file
 * is decoded exactly once per cache build. The JPEG export does
 * not use the cache: it re-runs the same demosaic/WB/matrix/display
 * code at full resolution in row bands over a single sequential
 * srw_decode_rows pass (no per-band re-decode, band boundaries are
 * multiples of 16 rows so 2x2 chroma pairs are never split).
 *
 * LUT input domain: the camera-native direct table (table.d4lut,
 * compiled from a .cube as an sRGB->sRGB mapping) is the consistent
 * choice for this pipeline, because the display curve above already
 * produces sRGB-referred values. table-stock3d.d4lut instead expects
 * stock-ISP RGB codes, which this software path does not replicate;
 * passing it will still run, but colours will not match the camera
 * look. See SRW_DEVELOP.md in this directory for the full contract.
 *
 * Fallbacks are explicit, never silent: when MakerNote WB/matrix
 * tags are absent or implausible, srw_color_info reports
 * has_camera_wb/has_camera_matrix = 0 and unity gains / identity
 * matrix are used so the caller can warn. Unity is never presented
 * as a real camera white balance.
 */
#ifndef NX_SRW_DEVELOP_H
#define NX_SRW_DEVELOP_H

#include "srw.h"
#include "bake_lut.h"

enum {
    SRW_DEV_OK = 0,
    SRW_DEV_IO = -20,          /* output/temp file I/O failure */
    SRW_DEV_EXISTS = -21,      /* final output already exists (no-overwrite) */
    SRW_DEV_CANCELLED = -22,   /* cancel callback stopped the work */
    SRW_DEV_BAD_PARAMS = -23,  /* invalid develop parameters */
    SRW_DEV_JPEG = -24,        /* JPEG backend failure */
    SRW_DEV_UNSUPPORTED = -25  /* missing MakerNote data handled by caller */
};
#define SRW_DEV_OK_ALIAS SRW_OK

/* Crop ratios for the optional export crop (roadmap R06). */
enum {
    SRW_CROP_ORIGINAL = 0,     /* whole effective area */
    SRW_CROP_65_24 = 1,        /* centered 65:24 */
    SRW_CROP_4_3 = 2,          /* centered 4:3 */
    SRW_CROP_1_1 = 3           /* centered 1:1 */
};

/* Hard ceiling for one cached linear preview, RGB16. */
#define SRW_PREVIEW_CACHE_MAX_BYTES (2u * 1024u * 1024u)

/* Cancel callback: return nonzero to stop. Polled at every
 * demosaiced row (cache build), every output band and every
 * 16-row JPEG MCU group (export). NULL means never cancel. */
typedef int (*srw_cancel_fn)(void *ctx);

/* Camera colour data read from the file's MakerNote. wb_gain and
 * matrix are only meaningful when the matching has_* flag is 1;
 * otherwise unity gain / identity matrix are stored as an explicit
 * fallback. Matrix is row-major camera->linear-sRGB (LibRaw
 * color_matrix equivalent, 3x3; the 4th column is always 0). */
typedef struct {
    float wb_gain[3];       /* R, G, B; G == 1.0 when real */
    float black[3];         /* per-channel black, raw sample units */
    float matrix[9];
    float a_rgb_cam[9];     /* raw 0xa032 values / 256 (diagnostics) */
    uint32_t wb_raw_rggb[4];/* decoded 0xa021 RGGB values */
    int has_camera_wb;
    int has_camera_matrix;
    int has_camera_black;
} srw_color_info;

/* Shooting metadata subset, for UI display. Zero/empty means absent. */
typedef struct {
    uint32_t orientation;       /* EXIF orientation 1..8 */
    char datetime[32];          /* DateTimeOriginal or DateTime, "" if none */
    double exposure_time;       /* seconds */
    double f_number;
    uint32_t iso;
    double focal_length_mm;
    int gps_present;
    double gps_latitude;        /* signed decimal degrees */
    double gps_longitude;
} srw_shooting_info;

/* Read MakerNote WB/black/matrix from an opened decoder's reader.
 * Always returns SRW_OK and fills fallback values; inspect the
 * has_* flags. Returns SRW_INVALID only for a NULL argument. */
int srw_color_info_read(const srw_decoder *decoder, srw_color_info *out);

/* Read the shooting subset above. Same fallback policy. */
int srw_shooting_info_read(const srw_decoder *decoder,
                           srw_shooting_info *out);

/* ------------------------------------------------------------------ */
/* Develop parameters (the eight saved controls: strength + 7 tune)  */
/* ------------------------------------------------------------------ */

#define SRW_TUNE_BRIGHTNESS 0
#define SRW_TUNE_CONTRAST 1
#define SRW_TUNE_SATURATION 2
#define SRW_TUNE_TEMPERATURE 3
#define SRW_TUNE_TINT 4
#define SRW_TUNE_SHADOWS 5
#define SRW_TUNE_HIGHLIGHTS 6
#define SRW_TUNE_FIELDS 7

/* 9x9x9 D4 LUT: three planes of 730 uint16 (729 grid points + pad),
 * index (r*9+g)*9+b in plane c at c*730. Values are 10-bit codes. */
#define SRW_LUT3D_GRID 9
#define SRW_LUT3D_WORDS 2190

typedef struct {
    const bake_lut *bake;       /* prepared at the selected strength */
    int input_jpeg;             /* explicit JPEG edit, never inferred from a sibling */
    const uint16_t *lut_table;  /* SRW_LUT3D_WORDS entries, or NULL = identity */
    uint32_t strength;          /* 0..100, blend toward the LUT; ignored without LUT */
    int tune[SRW_TUNE_FIELDS];  /* each -10..10, lut_tune.h semantics */
    int crop;                   /* SRW_CROP_* (export only) */
    uint32_t band_rows;         /* export band height: multiple of 16, 32..512 */
    uint32_t quality;           /* JPEG quality 1..100 (export only) */
    uint32_t memory_budget_bytes; /* 0 = default 28 MiB export budget */
    int chroma_smooth;          /* export: light horizontal chroma binomial */
    uint32_t texture, texture_seed;
    const struct nx_tex_work *texture_map;
    uint32_t texture_width, texture_height; /* oriented map input, before crop */
    srw_cancel_fn cancel;
    void *cancel_ctx;
    /* Explicit temp sibling for srw_develop_export_jpeg_file, or NULL
     * to derive "<dst>.tmp<pid>[.n]" as before. When set, that exact
     * path is created O_EXCL (never truncated) and is the only temp
     * this call may unlink; if creation fails because it exists, the
     * call fails without touching it. The caller owns choosing a free
     * name (same directory as dst for same-volume publish). A caller
     * that kills a stuck worker must not unlink this name afterwards:
     * the file at it may not be the worker's without a verified
     * identity (dev+ino reported by the creator), so a killed call's
     * temp is retained unsettled rather than guessed at. */
    const char *temp_path;
    /* Graded, cropped display pixels. Encode in sensor order for IFD1. */
    const uint32_t *preview;
    uint32_t preview_w, preview_h, preview_stride;
} srw_develop_params;

/* Fill defaults: no LUT, strength 100, zero tune, original crop,
 * 128-row bands, quality 90, chroma smoothing on, no cancel. */
void srw_develop_params_init(srw_develop_params *params);

/* 0 when valid, SRW_DEV_BAD_PARAMS otherwise. */
int srw_develop_params_validate(const srw_develop_params *params);

/* ------------------------------------------------------------------ */
/* Display stage (curve + LUT + strength + adjustments)              */
/* ------------------------------------------------------------------ */

/* Per-session display context (holds the gamma table, 16 KiB).
 * Heap/static allocate one; init once, reuse for every pixel/row.
 * Do not put several on a small thread stack. */
typedef struct {
    float gamma_lut[4097];      /* linear [0,1] -> sRGB [0,1] */
} srw_develop_ctx;

void srw_develop_ctx_init(srw_develop_ctx *ctx);

/* Apply curve->LUT->strength->adjustments to one linear RGB pixel
 * (nominal [0,1], may exceed or go negative coming out of the
 * matrix; values are clipped to [0,1] for the curve/LUT). Output is
 * display-referred sRGB in [0,1]. */
void srw_develop_ctx_apply_display(const srw_develop_ctx *ctx,
                                   const srw_develop_params *params,
                                   const float linear_rgb[3],
                                   float display_rgb[3]);

/* Same LUT and controls for a preview whose sRGB curve is already cached. */
void srw_develop_grade_srgb(const srw_develop_params *params,
                            const float base[3], float display_rgb[3]);

/* One-shot convenience (single-threaded callers; builds a context
 * on the stack). Prefer the ctx form in loops. */
void srw_develop_apply_display(const srw_develop_params *params,
                               const float linear_rgb[3],
                               float display_rgb[3]);

/* ------------------------------------------------------------------ */
/* 3D LUT loading                                                    */
/* ------------------------------------------------------------------ */

/* Read a native 4380-byte .d4lut table (exactly 2190 little-endian
 * uint16, pads must be zero, values <= 1023). */
int srw_lut3d_load_d4(const char *path, uint16_t table[SRW_LUT3D_WORDS]);

/* Load a .cube (LUT_3D_SIZE 2..65) resampled onto the 9x9x9 grid
 * with trilinear interpolation, grid point (r,g,b)/8 sampled and
 * stored floor(v*1023 + 1e-9) to match tools/cube_to_d4.py legacy.
 * DOMAIN_MIN/MAX are honoured. LUT_1D_SIZE files are rejected. */
int srw_lut3d_load_cube(const char *path, uint16_t table[SRW_LUT3D_WORDS]);

void srw_lut3d_identity(uint16_t table[SRW_LUT3D_WORDS]);

/* 1 when words are in range (pads zero, all values <= 1023). */
int srw_lut3d_validate(const uint16_t *table);

/* ------------------------------------------------------------------ */
/* Linear preview cache (R02)                                        */
/* ------------------------------------------------------------------ */

/* Display-oriented linear RGB16 cache for one SRW file. linear_rgb16
 * holds post-WB/matrix linear sRGB scaled to [0,65535] (clamped);
 * width/height are the display-oriented dimensions. */
typedef struct {
    char key[384];              /* path|size|mtime identity */
    uint32_t width;
    uint32_t height;
    uint32_t orientation;
    srw_color_info color;       /* colour data used at build time */
    uint16_t *linear_rgb16;     /* width*height*3 samples */
    size_t bytes;               /* buffer size in bytes (<= 2 MiB) */
    uint64_t rows_decoded;      /* decoder rows consumed (build only) */
} srw_preview_cache;

/* Identity key for a file ("path|size|mtime"), for cache matching.
 * Returns buffer length or a negative SRW_DEV_IO. */
int srw_preview_cache_key(const char *path, char *out, size_t out_size);

/* Build the cache for path, fitting the effective area (in display
 * orientation) inside max_width x max_height and the 2 MiB ceiling
 * by integer box downsampling after demosaic+WB+matrix. The file
 * is decoded exactly once (srw_decode_rows full pass). On failure
 * the cache is zeroed. Caller owns cache->linear_rgb16. */
int srw_preview_cache_build(const char *path, uint32_t max_width,
                            uint32_t max_height,
                            const srw_cancel_fn cancel, void *cancel_ctx,
                            srw_preview_cache *cache);

int bake_preview_jpeg(const char *path, unsigned *w, unsigned *h,
                      srw_cancel_fn cancel, void *user, srw_preview_cache *cache);
void srw_preview_cache_release(srw_preview_cache *cache);

/* 1 when the cache still matches the file's current identity. */
int srw_preview_cache_matches(const srw_preview_cache *cache,
                              const char *path);

/* Render the whole cache through the shared display stage into a
 * caller buffer of width*height*3 uint16 display-sRGB values.
 * No file access and no re-decode: LUT/strength/tune changes are
 * free. params.crop/band/quality are ignored here. */
int srw_preview_cache_render(const srw_preview_cache *cache,
                             const srw_develop_params *params,
                             uint16_t *out_display_rgb16);

/* ------------------------------------------------------------------ */
/* Crop geometry                                                     */
/* ------------------------------------------------------------------ */

/* Centered crop rectangle for a crop ratio, computed in display
 * space and returned in sensor-effective coordinates (origin at the
 * effective area corner, axes along the sensor). Width/height are
 * forced even (JPEG 4:2:0) and clamped inside the effective area. */
void srw_develop_crop_rect(uint32_t effective_width,
                           uint32_t effective_height,
                           uint32_t orientation, int crop,
                           uint32_t *sensor_x, uint32_t *sensor_y,
                           uint32_t *sensor_width, uint32_t *sensor_height);

/* ------------------------------------------------------------------ */
/* Full-size JPEG export (R04-R06)                                   */
/* ------------------------------------------------------------------ */

/* JPEG encoder sink: the develop core produces 4:2:0 Y/Cb/Cr planes
 * in 16-row MCU groups and hands them over in order. lines is
 * always 16; row pointers may repeat the edge row for padding.
 * begin() may emit the EXIF APP1 segment (exif, exif_len bytes;
 * NULL/0 = none). All callbacks return 0 on success. */
typedef struct {
    void *ctx;
    int (*begin)(void *ctx, uint32_t width, uint32_t height,
                 uint32_t quality, const uint8_t *exif, size_t exif_len);
    /* planes[c] points to `lines` row pointers for component c
     * (Y rows then Cb rows then Cr rows per the 2x2 sampling). */
    int (*write_imcu)(void *ctx, const uint8_t *const *planes[],
                      uint32_t lines);
    int (*finish)(void *ctx);
    void (*abort)(void *ctx);
} srw_jpeg_sink;

typedef struct {
    uint32_t output_width;      /* JPEG dims (sensor orientation) */
    uint32_t output_height;
    uint32_t crop_x, crop_y;    /* in effective-area sensor coords */
    uint32_t crop_width, crop_height;
    uint64_t rows_decoded;      /* must equal the frame height: one pass */
    uint32_t bands;
    uint64_t imcu_written;
    size_t estimated_peak_bytes;
    int cancelled;
} srw_export_stats;

/* Encode src_path to the sink as a full-size JPEG through a single
 * sequential srw_decode_rows pass. EXIF (built from the source
 * tags: make/model/datetime/exposure/ISO/focal/GPS plus output
 * pixel dimensions, orientation preserved because output pixels
 * stay sensor-oriented) is passed to sink->begin. On any failure
 * after begin, sink->abort is called. */
int srw_develop_export_jpeg(const char *src_path,
                            const srw_develop_params *params,
                            const srw_jpeg_sink *sink,
                            srw_export_stats *stats);

/* Convenience file export built on srw_jpeg_libjpeg (see
 * srw_jpeg_libjpeg.h): encodes to an exclusively-created
 * temporary sibling of dst_path (dst_path + ".tmp<pid>[.n]",
 * never a photo suffix), fsyncs, verifies a non-empty result,
 * then publishes with no-overwrite semantics (see below). On
 * cancel/error/EXISTS the temporary file is removed and
 * dst_path is never created or modified. Same-directory exports
 * are serialized with a hidden flock file ("/.nxd-publish.lock");
 * callers must still not run concurrent exports racing the same
 * final name from outside this layer. jpeg_lib_path may be NULL
 * to use the backend library search order ("libjpeg.so.8" on
 * the camera). params->temp_path, when set, replaces the derived
 * temp name (single O_EXCL attempt; see the field). The cancel
 * callback is polled one final time after encoding, before
 * publishing: a cancel there unlinks the temp and publishes
 * nothing, exactly like a mid-encode cancel. */
int srw_develop_export_jpeg_file(const char *src_path,
                                 const char *dst_path,
                                 const srw_develop_params *params,
                                 const char *jpeg_lib_path,
                                 srw_export_stats *stats);

/* Publish tmp_path to final_path without ever overwriting an
 * existing entry and without ever creating a placeholder at the
 * final name: under a same-app flock in the target directory,
 * lstat must show ENOENT (any existing file/dir/symlink is
 * SRW_DEV_EXISTS, other errors fail closed), then
 * renameat2(RENAME_NOREPLACE) where available, else link+unlink,
 * else plain rename() to the verified-absent target. On rename
 * failure final_path is left untouched. Residual race: a writer
 * outside this app/lock creating the name in the final gap is
 * only prevented by renameat2, which the NX300M 1.15 kernel
 * does not provide -- developed files use the reserved NXD_
 * namespace (see srw_develop_next_jpeg_path) so factory SAM_
 * files are never the racing party. */
int srw_develop_publish_no_overwrite(const char *tmp_path,
                                     const char *final_path);

/* DCF-compatible auto naming (8.3: 4-char prefix + 0001..9999 +
 * .JPG), per the factory CSDCFDir::Listup rules (fixed length,
 * last four stem characters are the number). Prefer the closest free
 * number below the highest media number, then continue above it.
 * Occupied numbers include other prefixes and paired stills. The prefix defaults
 * to "NXD_"; _ex takes an explicit exactly-4-char prefix.
 * SRW_DEV_IO when no number is free. The export temp file
 * ("<final>.tmp<pid>") deliberately has no photo suffix, so an
 * interrupted export leaves nothing the factory lister can
 * mistake for a photo; note the factory maintains its own file
 * list, so a file written here is not claimed to appear in the
 * stock playback list until the UI reconciles it. */
int srw_develop_next_jpeg_path_ex(const char *dir, const char *prefix4,
                                  char *out, size_t out_size);
int srw_develop_next_jpeg_path(const char *dir, char *out,
                               size_t out_size);

#endif
