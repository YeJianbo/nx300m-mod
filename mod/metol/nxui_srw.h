/* In-camera SRW develop page (mfw_preview==12): pick a DCIM SRW, dial a
 * LUT + the eight saved controls, compare against the un-LUT develop, and
 * explicitly save a full-size JPEG. All colour work is the develop layer's
 * (raw/srw_develop.h); this header owns only selection, state, rendering
 * of the cached preview into the panel image, and the save transaction.
 *
 * Entry and its limits, stated plainly:
 * - Two entries share this page. The MOD home menu gains "SRW 换色"
 *   (gui_mfw.NX300M, action "srw") and always lands on the file list.
 *   Playback Fn hold boots it directly (nxui --mfw-services --srw):
 *   --mfw-services does not take the liveview gate, so entering never
 *   force-exits playback. Both entries make a read-only, double-read
 *   of the stock playback identity (playback state, single-photo media,
 *   folder/number globals 0x4db3b4/0x4db3b8 — see
 *   srwui_preselect_from_playback) and, only when the 1.15 accessors
 *   validate and both reads agree, match the unique DCF SRW in the
 *   full DCIM scan. Direct entry then decodes that photo at once;
 *   no match, an ambiguous match or any read failure falls back to
 *   the plain list and never auto-opens the newest file. The menu
 *   entry only highlights the match and still needs OK. The stock
 *   process is never written. MENU in direct develop exits to the
 *   stock camera; MENU from the menu path returns to the file list
 *   (MENU inside the tune drawer only closes the drawer).
 * - Isolation: the SRW LUT index, strength and seven adjustments live only
 *   in this header's state. Nothing here calls choose()/confirm_lut() or
 *   writes any lut-tune/lut-choice store, so the shooting LUT is never
 *   changed by browsing or discarding here. Leaving without saving writes
 *   nothing to the card.
 * - Cold start (--mfw-services) never loads the shooting catalogue:
 *   count==0 and root is the RAM stage. So this page takes its own
 *   snapshot from nx_ui_data_root() (card source root): looks.txt parsed
 *   with the same strict reader as the shooting panel, up to 256 looks
 *   plus an independent off at index 0, tables from
 *   <data_root>/looks/<key>/table.d4lut. It never reads recipes[]/count.
 * - Save: a forked worker runs srw_develop_export_jpeg_file, which
 *   publishes NXD_####.JPG with no-overwrite semantics next to the source
 *   SRW (the develop layer picks the number). The stock camera keeps its
 *   own file list. Request a rescan in idle liveview; the JPEG picker
 *   can show the new file immediately.
 *   The original SRW is opened read-only by the decoder and never written.
 *
 * Core helpers (scan/open/render/params/export) are UI-independent and are
 * exercised by the host probe in scratch/opt/srw/ (NX_SRW_NO_DRAW); the
 * key/draw/fork wiring is compiled only into nxui and needs on-camera
 * confirmation (see SRW_DEVELOP.md "nxui 接线").
 */
#ifndef NXUI_SRW_H
#define NXUI_SRW_H

#include "raw/srw_develop.h"
#include "nxui_texture.h"
#include <stddef.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#ifndef _WIN32
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <windows.h>
#include <process.h>
#endif

#ifndef NXUI_PATH
#define NXUI_PATH 512
#endif
#define SRWUI_MAX_FILES 128
#define SRWUI_PREVIEW_W 360
#define SRWUI_PREVIEW_H 240
#define SRWUI_CACHE_BOX_W 480
#define SRWUI_CACHE_BOX_H 320
/* Refuse to start a save under this much free space (a full-size q90 JPEG
 * of a 20 MP frame is well above 1 MiB and the temp file needs the same
 * room again until publish). Shown to the user before starting. */
#define SRWUI_MIN_FREE_MB 16

enum {
    SRWUI_PICK = 0,     /* choose a DCIM SRW file */
    SRWUI_DEVELOP,      /* cached preview + LUT/eight controls */
    SRWUI_DISCARD,
    SRWUI_CONFIRM,      /* explicit save confirmation */
    SRWUI_EXPORTING,    /* worker running; MENU cancels */
    SRWUI_DONE          /* result screen */
};
enum {
    SRWUI_FOCUS_LUT = 0,
    SRWUI_FOCUS_PARAM = 1,    /* focus-1 is the field, 0..7 (7 = strength) */
    SRWUI_FOCUS_COMPARE = 9,
    SRWUI_FOCUS_CROP = 10,
    SRWUI_FOCUS_TEXTURE = 11,
    SRWUI_FOCUS_SAVE = SRWUI_FOCUS_TEXTURE + TEX_FIELDS,
    SRWUI_FOCUS_BACK,
    SRWUI_FOCUS_COUNT
};

static char srwui_files[SRWUI_MAX_FILES][NXUI_PATH];
static int srwui_file_count, srwui_file_sel, srwui_file_total;
static int srwui_jpeg;
static bake_lut srwui_master,srwui_prepared;
static int srwui_has_master;
static unsigned srwui_generation;
static char srwui_media_root[NXUI_PATH];

/* Independent LUT catalogue snapshot (see header comment). Index 0 in
 * the UI is off; srwui_catalog[i] is look number i+1. */
#define SRWUI_MAX_LOOKS 256
static struct nx_recipe srwui_catalog[SRWUI_MAX_LOOKS];
static int srwui_catalog_count;
static char srwui_catalog_root[NXUI_PATH];

/* Session develop state. Deliberately separate from the shooting LUT. */
static int srwui_phase = SRWUI_PICK;
static int srwui_focus = SRWUI_FOCUS_LUT;
static int srwui_lut_index;             /* 0 = off, else catalog index+1 */
static char srwui_temp_path[NXUI_PATH]; /* explicit export temp, "" = derive */
static int srwui_strength = 100;
static int srwui_tune[SRW_TUNE_FIELDS]; /* -10..10, lut_tune.h order */
static unsigned srwui_fx,srwui_seed;
static int srwui_fx_edited;
static struct nx_tex_work srwui_fx_map;
static int srwui_compare;               /* show the un-LUT develop */
static int srwui_crop = SRW_CROP_ORIGINAL;
static uint16_t srwui_lut_table[SRW_LUT3D_WORDS];
static int srwui_lut_loaded;
static char srwui_src_path[NXUI_PATH], srwui_dst_path[NXUI_PATH];
/* RAW -> view saved JPEG has no JPEG index until we return to the picker.
 * Keep the last successful name separate from a tentative export path. */
static char srwui_deferred_jpeg[NXUI_PATH];
static char srwui_notice[192];
static long long srwui_notice_at; /* last notice monotonic ms; develop chip shows it briefly */
static int srwui_wake_hud;     /* set on decode success; srw_tick wakes the HUD */
static uint32_t srwui_eff_w, srwui_eff_h, srwui_orientation = 1;

static srw_preview_cache srwui_cache;
static srw_develop_ctx srwui_dctx;
static int srwui_dctx_ready;
static uint32_t srwui_preview_pixels[SRWUI_PREVIEW_W * SRWUI_PREVIEW_H];
static unsigned srwui_render_seq;
static uint32_t srwui_preview_dw, srwui_preview_dh, srwui_preview_ox, srwui_preview_oy;
static int srwui_decode_stage;          /* UI: 1 = paint, 2 = fork, 3 = waiting */

static const char *const srwui_crop_names[] = {"原始", "65:24", "4:3", "1:1"};

/* Stock glibc 2.13 has no plain stat/lstat symbols (only the versioned
 * __xstat64/__lxstat64 the rest of nxui uses). The develop objects call
 * plain stat/lstat (success, st_size, st_mtime only), so on ARM this TU
 * provides them over __xstat64/__lxstat64, copying fields (below). The
 * host probe (non-ARM) uses libc. */
#if defined(__arm__) && defined(__linux__)
extern int __xstat64(int, const char *, struct stat64 *);
extern int __lxstat64(int, const char *, struct stat64 *);
extern int __fxstat64(int, int, struct stat64 *);
/* struct stat (32/32 flags in the develop TUs) and struct stat64 (LFS,
 * above) differ, so copy field by field instead of casting. Only the
 * fields a stat() consumer can rely on are filled; the rest stays zero. */
static void srwui_copy_stat(struct stat *dst, const struct stat64 *src) {
    memset(dst, 0, sizeof *dst);
    dst->st_dev = src->st_dev;
    dst->st_ino = src->st_ino;
    dst->st_mode = src->st_mode;
    dst->st_nlink = src->st_nlink;
    dst->st_uid = src->st_uid;
    dst->st_gid = src->st_gid;
    dst->st_rdev = src->st_rdev;
    dst->st_size = src->st_size;
    dst->st_atime = src->st_atime;
    dst->st_mtime = src->st_mtime;
    dst->st_ctime = src->st_ctime;
}
int stat(const char *path, struct stat *buf) {
    struct stat64 tmp;
    if (__xstat64(3, path, &tmp)) return -1;
    srwui_copy_stat(buf, &tmp);
    return 0;
}
int lstat(const char *path, struct stat *buf) {
    struct stat64 tmp;
    if (__lxstat64(3, path, &tmp)) return -1;
    srwui_copy_stat(buf, &tmp);
    return 0;
}
int fstat(int fd, struct stat *buf) {
    struct stat64 tmp;
    if (__fxstat64(3, fd, &tmp)) return -1;
    srwui_copy_stat(buf, &tmp);
    return 0;
}
#endif

/* stat wrapper for this header's own callers: fills size/mode/mtime. */
static int srwui_stat_path(const char *path, long long *size_out, unsigned *mode_out, long long *mtime_out) {
#if defined(__arm__) && defined(__linux__)
    struct stat64 st;
    if (__xstat64(3, path, &st)) return -1;
    if (size_out) *size_out = (long long)st.st_size;
    if (mode_out) *mode_out = (unsigned)st.st_mode;
    if (mtime_out) *mtime_out = (long long)st.st_mtime;
    return 0;
#else
    struct stat st;
    if (stat(path, &st)) return -1;
    if (size_out) *size_out = (long long)st.st_size;
    if (mode_out) *mode_out = (unsigned)st.st_mode;
    if (mtime_out) *mtime_out = (long long)st.st_mtime;
    return 0;
#endif
}

static void srwui_noticef(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(srwui_notice, sizeof srwui_notice, fmt, ap);
    va_end(ap);
    srwui_notice_at = now_ms();
}

/* ------------------------------------------------------------------ */
/* DCIM scan                                                           */
/* ------------------------------------------------------------------ */

static const char *srwui_resolve_media_root(void) {
    const char *media = getenv("NX_MEDIA_ROOT");
    return media && *media ? media : "/mnt/mmc/DCIM";
}

static int srwui_has_srw_suffix(const char *name) {
    size_t len = strlen(name);
    if (len < 4) return 0;
    const char *ext = name + len - 4;
    return !strcmp(ext, ".SRW") || !strcmp(ext, ".srw");
}

/* SRW keeps all entries in newest-first order. The separate JPEG
 * effects page copies only its own bounded list before releasing them. */
typedef struct { char *path; long long mtime, bytes; } srwui_collect_entry;
static srwui_collect_entry *srwui_collect;
static size_t srwui_collect_n, srwui_collect_cap;
static int srwui_collect_add(const char *path, long long mtime, long long bytes) {
    if (srwui_collect_n == srwui_collect_cap) {
        size_t next_cap = srwui_collect_cap ? srwui_collect_cap * 2 : 64;
        srwui_collect_entry *next = (srwui_collect_entry *)realloc(
            srwui_collect, next_cap * sizeof *next);
        if (!next) return -1;
        srwui_collect = next;
        srwui_collect_cap = next_cap;
    }
    char *copy = (char *)malloc(strlen(path) + 1);
    if (!copy) return -1;
    strcpy(copy, path);
    srwui_collect[srwui_collect_n].path = copy;
    srwui_collect[srwui_collect_n].mtime = mtime;
    srwui_collect[srwui_collect_n].bytes = bytes;
    srwui_collect_n++;
    return 0;
}
static void srwui_collect_free(void) {
    for (size_t i = 0; i < srwui_collect_n; i++) free(srwui_collect[i].path);
    free(srwui_collect);
    srwui_collect = NULL;
    srwui_collect_n = srwui_collect_cap = 0;
}
static int srwui_scan_cmp_desc(const void *a, const void *b) {
    const srwui_collect_entry *ea = (const srwui_collect_entry *)a;
    const srwui_collect_entry *eb = (const srwui_collect_entry *)b;
    if (ea->mtime != eb->mtime) return ea->mtime < eb->mtime ? 1 : -1;
    return strcmp(eb->path, ea->path);
}

/* Regular files one level below the media root (the camera's DCIM holds
 * per-folder photo dirs) plus files directly in the root. */
static void srwui_scan_dir(const char *dir, int jpeg) {
    DIR *folder = opendir(dir);
    if (!folder) return;
    struct dirent *entry;
    while ((entry = readdir(folder)) != NULL) {
        const char *ext = strrchr(entry->d_name, '.');
        if (entry->d_name[0] == '.' || (jpeg
                ? (!ext || (strcmp(ext,".JPG") && strcmp(ext,".jpg") &&
                            strcmp(ext,".JPEG") && strcmp(ext,".jpeg")))
                : !srwui_has_srw_suffix(entry->d_name))) continue;
        char path[NXUI_PATH];
        int n = snprintf(path, sizeof path, "%s/%s", dir, entry->d_name);
        if (n < 0 || (size_t)n >= sizeof path) continue;
        unsigned mode = 0;
        long long mtime = 0, bytes = 0;
        if (srwui_stat_path(path, &bytes, &mode, &mtime) || !S_ISREG(mode)) continue;
        srwui_collect_add(path, mtime, bytes);
    }
    closedir(folder);
}

static int srwui_scan_media(int jpeg) {
    const char *media = srwui_resolve_media_root();
    snprintf(srwui_media_root, sizeof srwui_media_root, "%s", media);
    srwui_collect_free();
    srwui_scan_dir(media, jpeg);
    DIR *folder = opendir(media);
    if (folder) {
        struct dirent *entry;
        while ((entry = readdir(folder)) != NULL) {
            if (entry->d_name[0] == '.' || srwui_has_srw_suffix(entry->d_name))
                continue;
            char sub[NXUI_PATH];
            if (snprintf(sub, sizeof sub, "%s/%s", media, entry->d_name)
                >= (int)sizeof sub)
                continue;
            unsigned mode = 0;
            if (srwui_stat_path(sub, NULL, &mode, NULL) || !S_ISDIR(mode)) continue;
            srwui_scan_dir(sub, jpeg);
        }
        closedir(folder);
    }
    if (srwui_collect_n > 1)
        qsort(srwui_collect, srwui_collect_n, sizeof *srwui_collect,
              srwui_scan_cmp_desc);
    srwui_file_total = (int)srwui_collect_n;
    srwui_file_count = srwui_file_total;
    if (jpeg==1) {
        if (srwui_file_count > SRWUI_MAX_FILES) srwui_file_count = SRWUI_MAX_FILES;
        for (int i = 0; i < srwui_file_count; i++)
            snprintf(srwui_files[i], NXUI_PATH, "%s", srwui_collect[i].path);
    }
    if (srwui_file_sel >= srwui_file_count) srwui_file_sel = 0;
    return srwui_file_count;
}
static int srwui_scan(void) { return srwui_scan_media(srwui_jpeg?2:0); }

static void srwui_return_to_picker(void) {
    srwui_phase = SRWUI_PICK;
    if (!srwui_deferred_jpeg[0]) return;
    srwui_file_sel = 0;
    srwui_scan();
    for (int i = 0; i < srwui_file_count; i++) {
        if (!strcmp(srwui_collect[i].path, srwui_deferred_jpeg)) {
            srwui_file_sel = i;
            break;
        }
    }
    srwui_deferred_jpeg[0] = 0;
}

/* DCF identity the stock playback layer exposes for the shown photo:
 * parent folder name ends in the 3-digit folder number, file stem ends
 * in the 4-digit image number (ASLPBSingle_setMediaInfo stores exactly
 * those tail fields). Any prefix/case is accepted, the active collection already restricts the suffix. */
static int srwui_tail_digits(const char *p, int count, uint32_t *out) {
    uint32_t value = 0;
    for (int i = 0; i < count; i++) {
        if (p[i] < '0' || p[i] > '9') return 0;
        value = value * 10 + (uint32_t)(p[i] - '0');
    }
    *out = value;
    return 1;
}
static int srwui_dcf_match(const char *path, uint32_t folder, uint32_t number) {
    if (!path || !folder || folder > 999 || !number || number > 9999) return 0;
    const char *ext=strrchr(path,'.');
    if (!ext || (!srwui_has_srw_suffix(path) &&
        strcmp(ext,".JPG") && strcmp(ext,".jpg") && strcmp(ext,".JPEG") && strcmp(ext,".jpeg"))) return 0;
    size_t len = (size_t)(ext-path)+4;
    /* Stock rule first (ASLPBSingle_setMediaInfo reads fixed tail
     * offsets): a canonical ".../100PHOTO/SAM_4262.SRW" tail of 21
     * chars carries folder digits at -21 and number digits at -8. */
    if (len >= 21 && path[len - 13] == '/') {
        uint32_t tail_folder = 0, tail_number = 0;
        if (srwui_tail_digits(path + len - 21, 3, &tail_folder) &&
            srwui_tail_digits(path + len - 8, 4, &tail_number))
            return tail_folder == folder && tail_number == number;
    }
    /* Generic fallback for non-canonical names: stem trailing 4 digits
     * and parent-dir trailing 3 digits. */
    size_t stem_end = len - 4;
    if (stem_end < 4) return 0;
    uint32_t tail_number = 0;
    if (!srwui_tail_digits(path + stem_end - 4, 4, &tail_number)) return 0;
    if (tail_number != number) return 0;
    const char *slash = strrchr(path, '/');
    if (!slash || slash == path || slash - path < 3) return 0;
    uint32_t tail_folder = 0;
    return srwui_tail_digits(slash - 3, 3, &tail_folder) &&
           tail_folder == folder;
}

/* Search the FULL retained collection (not the capped display list):
 * -1 = none or ambiguous (*ambiguous distinguishes), else the index. */
static int srwui_find_unique_match(uint32_t folder, uint32_t number,
                                   int *ambiguous) {
    int found = -1;
    *ambiguous = 0;
    for (size_t i = 0; i < srwui_collect_n; i++) {
        if (!srwui_dcf_match(srwui_collect[i].path, folder, number)) continue;
        if (found >= 0) { *ambiguous = 1; return -1; }
        found = (int)i;
    }
    return found;
}

/* Keep the timeline sorted and select the matching row directly.
 * Returns 1 applied, 2 ambiguous (list untouched), 0 no match. */
static int srwui_apply_preselect(uint32_t folder, uint32_t number) {
    int ambiguous = 0;
    int idx = srwui_find_unique_match(folder, number, &ambiguous);
    if (idx < 0) return ambiguous ? 2 : 0;
    srwui_file_sel = idx;
    return 1;
}

static const char *srwui_display_name(const char *path) {
    const char *media = srwui_media_root;
    size_t mlen = strlen(media);
    if (!strncmp(path, media, mlen) && path[mlen] == '/') return path + mlen + 1;
    const char *base = strrchr(path, '/');
    return base ? base + 1 : path;
}

/* ------------------------------------------------------------------ */
/* Develop parameters + preview render                                 */
/* ------------------------------------------------------------------ */

static void srwui_make_params(srw_develop_params *p, int original) {
    srw_develop_params_init(p);
    p->input_jpeg=srwui_jpeg;
    if (original) {
        p->lut_table = NULL;
        memset(p->tune, 0, sizeof p->tune);
    } else {
        p->lut_table = srwui_lut_loaded ? srwui_lut_table : NULL;
        p->strength = (uint32_t)srwui_strength;
        if (p->lut_table && srwui_has_master && p->strength) {
            if (!srwui_prepared.coord_ready || srwui_prepared.strength!=p->strength) {
                memcpy(srwui_prepared.rgb,srwui_master.rgb,sizeof srwui_master.rgb);
                bake_lut_prepare(&srwui_prepared,p->strength);
            }
            p->bake=&srwui_prepared;
        }
        for (int i = 0; i < SRW_TUNE_FIELDS; i++) p->tune[i] = srwui_tune[i];
    }
    p->crop = srwui_crop;
    p->temp_path = srwui_temp_path[0] ? srwui_temp_path : NULL;
    p->band_rows = 128;
    p->quality = 90;
    p->chroma_smooth = 1;
}

/* Card data root for the snapshot. In the panel this is exactly
 * nx_ui_data_root(): NX300M_MOD_SOURCE_ROOT when the launcher verified
 * a source card, else root. The host probe (NO_DRAW) defines the same
 * env contract and only falls back to its stub `root` global. */
static const char *srwui_data_root(void) {
    const char *env = getenv("NX300M_MOD_SOURCE_ROOT");
    if (env && *env) return env;
#ifndef NX_SRW_NO_DRAW
    return nx_ui_data_root();
#else
    return root;
#endif
}

/* Snapshot the card looks.txt into srwui_catalog (256 looks max, strict
 * nx_load_recipes semantics — the same file the shooting panel trusts).
 * Resets the session LUT to off. Returns the look count (0 = none or
 * unreadable; the page then offers only the independent off). */
static int srwui_catalog_load(void) {
    nx_tex_read(srwui_data_root(),"identity",&srwui_fx);
    const char *data = srwui_data_root();
    srwui_catalog_count = 0;
    srwui_lut_index = 0;
    srwui_lut_loaded = 0;
    srwui_catalog_root[0] = 0;
    if (!data || !*data) return 0;
    if (snprintf(srwui_catalog_root, sizeof srwui_catalog_root, "%s", data)
        >= (int)sizeof srwui_catalog_root)
        return 0;
    char path[NXUI_PATH];
    if (snprintf(path, sizeof path, "%s/looks.txt", srwui_catalog_root)
        >= (int)sizeof path)
        return 0;
    int n = nx_load_recipes(path, srwui_catalog, SRWUI_MAX_LOOKS);
    if (n < 0) return 0;
    srwui_catalog_count = n;
    return n;
}

static const char *srwui_lut_name(int index) {
    if (index <= 0 || index > srwui_catalog_count) return "关";
    return srwui_catalog[index - 1].label;
}
static int srwui_lut_total(void) { return srwui_catalog_count + 1; }

/* Load catalog look `index`'s direct table
 * (<snapshot root>/looks/<key>/table.d4lut, the sRGB-domain table the
 * develop pipeline expects) into session state only. Index 0 is the
 * independent off. Returns 1 when the wanted table is usable. */
static int srwui_load_lut(int index) {
    if (!srwui_fx_edited) srwui_fx=0;
    srwui_has_master=srwui_prepared.coord_ready=0;
    ++srwui_generation;
    srwui_lut_index = index;
    srwui_lut_loaded = 0;
    if (index <= 0) {
        if (!srwui_fx_edited) nx_tex_read(srwui_data_root(),"identity",&srwui_fx);
        return 1;
    }
    if (index > srwui_catalog_count || !srwui_catalog_root[0]) return 0;
    char path[NXUI_PATH];
    if (snprintf(path, sizeof path, "%s/looks/%s/table.d4lut",
                 srwui_catalog_root, srwui_catalog[index - 1].key)
        >= (int)sizeof path)
        return 0;
    if (srw_lut3d_load_d4(path, srwui_lut_table)) return 0;
    if (!srwui_fx_edited) nx_tex_read(srwui_catalog_root,srwui_catalog[index-1].key,&srwui_fx);
    /* A fitted D4 cannot recover a master. Only accept a sidecar bound
     * to this exact D4. Older card catalogues can still use the D4. */
    if (snprintf(path,sizeof path,"%s/looks/%s/bake.rgb33",srwui_catalog_root,
                 srwui_catalog[index-1].key)<(int)sizeof path) {
        FILE *f=fopen(path,"rb");
        if (f) {
            uint16_t tag[SRW_LUT3D_WORDS];
            srwui_has_master=fread(tag,sizeof tag,1,f)==1 &&
                !memcmp(tag,srwui_lut_table,sizeof tag) &&
                fread(srwui_master.rgb,sizeof srwui_master.rgb,1,f)==1 &&
                fgetc(f)==EOF && !ferror(f);
            fclose(f);
        }
    }
    srwui_lut_loaded = 1;
    return 1;
}

static int srwui_base_valid, srwui_color_valid;
#ifndef NX_SRW_NO_DRAW
static void srwui_stop_renderer(void);
#endif
static void srwui_release_cache(void) {
#ifndef NX_SRW_NO_DRAW
    srwui_stop_renderer();
#endif
    srwui_base_valid = srwui_color_valid = 0;
    srw_preview_cache_release(&srwui_cache);
}

/* Fit (cw,ch) into the preview box preserving aspect, centred.
 * The previous form computed dh from an unclamped dw and clamped each
 * axis separately, which stretched portrait/panorama caches into the
 * box. Cross-multiplication picks the binding axis exactly. */
static void srwui_fit_preview(uint32_t cw, uint32_t ch,
                              uint32_t *dw, uint32_t *dh,
                              uint32_t *ox, uint32_t *oy) {
    if (!cw || !ch) { *dw = *dh = *ox = *oy = 0; return; }
    if ((uint64_t)cw * SRWUI_PREVIEW_H > (uint64_t)ch * SRWUI_PREVIEW_W) {
        *dw = SRWUI_PREVIEW_W;
        *dh = (uint32_t)((uint64_t)ch * SRWUI_PREVIEW_W / cw);
    } else {
        *dh = SRWUI_PREVIEW_H;
        *dw = (uint32_t)((uint64_t)cw * SRWUI_PREVIEW_H / ch);
    }
    if (!*dw) *dw = 1;
    if (!*dh) *dh = 1;
    *ox = (SRWUI_PREVIEW_W - *dw) / 2;
    *oy = (SRWUI_PREVIEW_H - *dh) / 2;
}

/* Effective-area dimensions in display orientation (EXIF 5..8 swap). */
static void srwui_eff_display_dims(uint32_t *w, uint32_t *h) {
    if (srwui_orientation >= 5 && srwui_orientation <= 8) {
        *w = srwui_eff_h; *h = srwui_eff_w;
    } else {
        *w = srwui_eff_w; *h = srwui_eff_h;
    }
}

/* Centred crop rectangle in effective DISPLAY coordinates — the same
 * space the develop layer crops in before mapping back to sensor
 * coordinates (SRW_DEVELOP.md), so the preview box and the exported
 * JPEG always show the same frame. Returns 0 for ORIGINAL/none. */
static int srwui_crop_display_rect(uint32_t *x, uint32_t *y,
                                   uint32_t *w, uint32_t *h) {
    uint32_t rw = 0, rh = 0;
    switch (srwui_crop) {
        case SRW_CROP_65_24: rw = 65; rh = 24; break;
        case SRW_CROP_4_3: rw = 4; rh = 3; break;
        case SRW_CROP_1_1: rw = 1; rh = 1; break;
        default: return 0;
    }
    uint32_t dw, dh;
    srwui_eff_display_dims(&dw, &dh);
    if (!dw || !dh) return 0;
    uint32_t cw2 = (uint32_t)((uint64_t)dw * rh / rw);
    if (cw2 <= dh) { *w = dw; *h = cw2; }
    else { *h = dh; *w = (uint32_t)((uint64_t)dh * rw / rh); }
    *x = (dw - *w) / 2;
    *y = (dh - *h) / 2;
    return *w && *h;
}

/* The crop rectangle mapped into 360x240 preview pixels (through cache
 * pixels, using the last render's fit geometry). 0 = no overlay. */
static int srwui_crop_preview_rect(uint32_t *px, uint32_t *py,
                                   uint32_t *pw, uint32_t *ph) {
    uint32_t x, y, w, h, dw, dh;
    if (!srwui_crop_display_rect(&x, &y, &w, &h)) return 0;
    srwui_eff_display_dims(&dw, &dh);
    if (!dw || !dh || !srwui_cache.width || !srwui_cache.height) return 0;
    uint32_t kx = x * srwui_cache.width / dw;
    uint32_t ky = y * srwui_cache.height / dh;
    uint32_t kw = w * srwui_cache.width / dw;
    uint32_t kh = h * srwui_cache.height / dh;
    if (!srwui_preview_dw || !srwui_preview_dh) return 0;
    *px = srwui_preview_ox + kx * srwui_preview_dw / srwui_cache.width;
    *py = srwui_preview_oy + ky * srwui_preview_dh / srwui_cache.height;
    *pw = kw * srwui_preview_dw / srwui_cache.width;
    *ph = kh * srwui_preview_dh / srwui_cache.height;
    if (!*pw) *pw = 1;
    if (!*ph) *ph = 1;
    return 1;
}

/* Render only the pixels the panel shows: nearest-neighbour sample
 * the linear cache at the fit-preview coordinates and run the shared
 * display stage (persistent srwui_dctx, init once) per shown pixel.
 * Quantization mirrors srw_preview_cache_render exactly (linear =
 * sample/65535, clamp01, lrint(*65535), then >>8), so output pixels
 * are identical to the old full-cache render — verified in the host
 * probe against srw_preview_cache_render. The old path rebuilt the
 * 4097-point gamma context and a full RGB16 temp on every wheel step
 * only to keep 360x240 of it; that scratch is gone. */
static void srwui_apply_texture(unsigned dw,unsigned dh,unsigned ox,unsigned oy) {
    static unsigned char y[SRWUI_PREVIEW_W*SRWUI_PREVIEW_H];
    tex_apply_rgb(srwui_preview_pixels+oy*SRWUI_PREVIEW_W+ox,SRWUI_PREVIEW_W,
                  dw,dh,srwui_fx,srwui_seed,&srwui_fx_map,y);
}
/* The crop is a display overlay. Keep the original and the latest
 * pre-texture RGB separate so changing grain never re-runs the LUT. */
static uint32_t srwui_base[SRWUI_PREVIEW_W * SRWUI_PREVIEW_H];
static uint32_t srwui_color[SRWUI_PREVIEW_W * SRWUI_PREVIEW_H];
/* Exact lrint((double)clampf01(v) * 65535.0) >> 8 without double ops.
 * For positive finite v < 1 the IEEE bits give v = M * 2^(E-150), so
 * the byte is floor((65535*M + 2^(149-E)) / 2^(158-E)), split into
 * 32-bit parts. Exhaustively equal over every float in [0,1]. */
static inline uint32_t srwui_quant8(float v) {
    uint32_t bits, e, m, shifted, lo, hi, round;
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 255;
    memcpy(&bits, &v, sizeof bits);
    e = bits >> 23;
    if (e < 118u) return 0;
    m = (bits & 0x7fffffu) | 0x800000u;
    shifted = m << 16;
    lo = shifted - m;                   /* low 32 bits of 65535*M */
    hi = (m >> 16) - (shifted < m ? 1u : 0u);
    round = 1u << (149u - e);
    lo += round;
    hi += (lo < round);                 /* carry out of the low word */
    return hi >> (126u - e);
}
static void srwui_render(void) {
    static float base_rgb[SRWUI_PREVIEW_W * SRWUI_PREVIEW_H][3];
    static int loaded, strength, tune[SRW_TUNE_FIELDS];
    static unsigned generation;
    static uint16_t table[SRW_LUT3D_WORDS];
    if (!srwui_cache.linear_rgb16 || !srwui_cache.width) return;
    if (!srwui_dctx_ready) {
        srw_develop_ctx_init(&srwui_dctx);
        srwui_dctx_ready = 1;
    }
    srw_develop_params p;
    srwui_make_params(&p, srwui_compare);
    int plain = !p.lut_table;
    for (int i=0;i<SRW_TUNE_FIELDS;i++) if (p.tune[i]) plain=0;
    if (plain && srwui_base_valid) {
        memcpy(srwui_preview_pixels,srwui_base,sizeof srwui_base);
        goto texture;
    }
    if (!plain && srwui_color_valid && generation==srwui_generation && loaded==srwui_lut_loaded &&
        strength==srwui_strength && !memcmp(tune,srwui_tune,sizeof tune) &&
        (!loaded || !memcmp(table,srwui_lut_table,sizeof table))) {
        memcpy(srwui_preview_pixels,srwui_color,sizeof srwui_color);
        goto texture;
    }
    const uint32_t bg = 0xff000000u; /* pure-black canvas around the photo */
    for (int i = 0; i < SRWUI_PREVIEW_W * SRWUI_PREVIEW_H; i++)
        srwui_preview_pixels[i] = bg;
    uint32_t cw = srwui_cache.width, ch = srwui_cache.height;
    uint32_t dw, dh, ox, oy;
    srwui_fit_preview(cw, ch, &dw, &dh, &ox, &oy);
    srwui_preview_dw = dw; srwui_preview_dh = dh;
    srwui_preview_ox = ox; srwui_preview_oy = oy;
    if (!dw || !dh) return;
    /* Incremental floor(x*cw/dw), floor(y*ch/dh): no per-pixel divide. */
    uint32_t xstep = cw / dw, xfrac = cw % dw;
    uint32_t ystep = ch / dh, yfrac = ch % dh;
    uint32_t sy = 0, yacc = 0;
    for (uint32_t y = 0; y < dh; y++) {
        const uint16_t *row = srwui_cache.linear_rgb16 + (size_t)sy * cw * 3u;
        uint32_t *dst = srwui_preview_pixels + (oy + y) * SRWUI_PREVIEW_W + ox;
        uint32_t sx = 0, xacc = 0;
        for (uint32_t x = 0; x < dw; x++) {
            float *base=base_rgb[y*dw+x],disp[3];
            uint32_t chan[3];
            int c;
            if (srwui_base_valid) {
                srw_develop_grade_srgb(&p,base,disp);
            } else {
                const uint16_t *px = row + (size_t)sx * 3u;
                float lin[3];
                for (c = 0; c < 3; c++) lin[c] = (float)px[c] / 65535.0f;
                srw_develop_ctx_apply_display(&srwui_dctx, &p, lin, disp);
                if (plain) memcpy(base,disp,sizeof disp);
            }
            for (c = 0; c < 3; c++) chan[c] = srwui_quant8(disp[c]);
            dst[x] = 0xff000000u | (chan[0] << 16) | (chan[1] << 8) | chan[2];
            xacc += xfrac; sx += xstep;
            if (xacc >= dw) { xacc -= dw; sx++; }
        }
        yacc += yfrac; sy += ystep;
        if (yacc >= dh) { yacc -= dh; sy++; }
    }
    if (plain) {
        memcpy(srwui_base,srwui_preview_pixels,sizeof srwui_base);
        srwui_base_valid=1;
    } else {
        memcpy(srwui_color,srwui_preview_pixels,sizeof srwui_color);
        generation=srwui_generation;
        loaded=srwui_lut_loaded;
        strength=srwui_strength;
        memcpy(tune,srwui_tune,sizeof tune);
        if (loaded) memcpy(table,srwui_lut_table,sizeof table);
        srwui_color_valid=1;
    }
texture:
    if (!srwui_compare) srwui_apply_texture(srwui_preview_dw,srwui_preview_dh,
                                           srwui_preview_ox,srwui_preview_oy);
    srwui_render_seq++;
}

/* Reload the session LUT table after a (re)decode. 1 = usable/off. */
static int srwui_lut_reload_after_decode(void) {
    if (srwui_lut_index > 0 && !srwui_load_lut(srwui_lut_index)) return 0;
    return 1;
}

/* Owns srwui_src_path assignment for the real activate flow (the old
 * code only set it inside the synchronous srwui_open_selected, so the
 * asynchronous tick path read an empty/stale path). Captures the
 * effective size/orientation from the file header at the same time. */
static int srwui_select_file_for_decode(const char *path) {
    if (!path) {
        if (srwui_file_sel < 0 || srwui_file_sel >= srwui_file_count)
            return SRW_INVALID;
        path = srwui_collect[srwui_file_sel].path;
    }
    snprintf(srwui_src_path, sizeof srwui_src_path, "%s", path);
    srwui_compare = 0;
    srwui_seed=2166136261u;
    for (const char *p=srwui_src_path;*p;p++)
        srwui_seed=(srwui_seed^(unsigned char)*p)*16777619u;
    if (srwui_jpeg) {
        /* Header, orientation and full dimensions come from the worker. */
        srwui_eff_w=srwui_eff_h=0;
        srwui_orientation=1;
        return SRW_OK;
    }
    srw_decoder decoder;
    int status = srw_decoder_open_path(&decoder, srwui_src_path);
    if (status) return status;
    const srw_info *info = srw_decoder_info(&decoder);
    srwui_eff_w = info->effective_width;
    srwui_eff_h = info->effective_height;
    srwui_orientation = info->orientation;
    srw_decoder_close(&decoder);
    return SRW_OK;
}

static int srwui_build_preview(const char *src,srw_cancel_fn cancel,void *user,
                                srw_preview_cache *cache) {
    if (!srwui_jpeg)
        return srw_preview_cache_build(src,SRWUI_CACHE_BOX_W,SRWUI_CACHE_BOX_H,
                                       cancel,user,cache);
    int rc=bake_preview_jpeg(src,&srwui_eff_w,&srwui_eff_h,cancel,user,cache);
    if (!rc) srwui_orientation=cache->orientation;
    return rc;
}

/* First decode of the selected file (once per cache build). Records the
 * effective size for crop math, then renders. Returns an SRW status. */
static int srwui_open_selected(void) {
    int status = srwui_select_file_for_decode(NULL);
    if (status) return status;
    srwui_release_cache();
    status = srwui_build_preview(srwui_src_path,NULL,NULL,&srwui_cache);
    if (status) {
        srwui_release_cache();
        return status;
    }
    if (!srwui_lut_reload_after_decode())
        srwui_noticef("LUT 读取失败");
    srwui_render();
    srwui_wake_hud = 1;
    return SRW_OK;
}

/* ------------------------------------------------------------------ */
/* Cache hand-off file (decode runs in a forked worker so the panel    */
/* event loop stays responsive and MENU can cancel a long decode; the */
/* parent reads the finished linear cache back from this file).        */
/* ------------------------------------------------------------------ */

typedef struct {
    char magic[8];
    uint32_t version, width, height, orientation;
    uint32_t eff_w, eff_h;
    uint64_t rows_decoded;
    uint64_t bytes;
} srwui_cache_header;

static int srwui_write_cache_file(const char *path, const srw_preview_cache *cache) {
    if (!path || !cache->linear_rgb16 || !cache->width || !cache->height)
        return SRW_INVALID;
    FILE *out = fopen(path, "wb");
    if (!out) return SRW_DEV_IO;
    srwui_cache_header header;
    memset(&header, 0, sizeof header);
    memcpy(header.magic, "NXSC1", 6);
    header.version = 1;
    header.width = cache->width;
    header.height = cache->height;
    header.orientation = cache->orientation;
    header.eff_w = srwui_eff_w;
    header.eff_h = srwui_eff_h;
    header.rows_decoded = cache->rows_decoded;
    header.bytes = (uint64_t)cache->width * cache->height * 3u * 2u;
    int ok = fwrite(&header, sizeof header, 1, out) == 1 &&
             fwrite(cache->linear_rgb16, 2, (size_t)header.bytes / 2, out)
                 == (size_t)header.bytes / 2;
    if (fclose(out)) ok = 0;
    if (!ok) { unlink(path); return SRW_DEV_IO; }
    return SRW_OK;
}

/* Read a hand-off file into cache (caller owns linear_rgb16 via
 * srw_preview_cache_release). On failure cache is zeroed. */
static int srwui_read_cache_file(const char *path, srw_preview_cache *cache) {
    memset(cache, 0, sizeof *cache);
    FILE *in = fopen(path, "rb");
    if (!in) return SRW_DEV_IO;
    srwui_cache_header header;
    int ok = fread(&header, sizeof header, 1, in) == 1 &&
             !memcmp(header.magic, "NXSC1", 6) && header.version == 1 &&
             header.width && header.height &&
             header.bytes == (uint64_t)header.width * header.height * 3u * 2u &&
             header.bytes <= SRW_PREVIEW_CACHE_MAX_BYTES;
    uint16_t *data = NULL;
    if (ok) {
        data = (uint16_t *)malloc((size_t)header.bytes ? (size_t)header.bytes : 2);
        ok = data && fread(data, 2, (size_t)header.bytes / 2, in)
                        == (size_t)header.bytes / 2;
    }
    fclose(in);
    if (!ok) { free(data); return SRW_DEV_IO; }
    cache->width = header.width;
    cache->height = header.height;
    cache->orientation = header.orientation;
    cache->rows_decoded = header.rows_decoded;
    cache->bytes = (size_t)header.bytes;
    cache->linear_rgb16 = data;
    srwui_eff_w = header.eff_w;
    srwui_eff_h = header.eff_h;
    srwui_orientation = header.orientation;
    return SRW_OK;
}

/* Worker entry (panel fork child; host probe in-process): decode once
 * and hand the linear cache over through cache_path. No file is left
 * behind on cancel/failure. srwui_eff_* must already hold the source
 * decoder's effective size (the parent reads the header cheaply). */
static int srwui_decode_to_cachefile(const char *src, const char *cache_path,
                                     srw_cancel_fn cancel, void *cancel_ctx) {
    srw_preview_cache cache;
    memset(&cache, 0, sizeof cache);
    int status = srwui_build_preview(src,cancel,cancel_ctx,&cache);
    if (status) return status;
    status = srwui_write_cache_file(cache_path, &cache);
    srw_preview_cache_release(&cache);
    return status;
}

/* Crop cycling shared by OK and left/right adjust (and the probe).
 * Blocked while a decode is running: no state changes mid-decode
 * except cancel/back, which live in srw_back/srwui_decode_cancel. */
static void srwui_crop_step(int delta) {
    if (srwui_decode_stage) return;
    int crop = (srwui_crop + delta) % 4;
    if (crop < 0) crop += 4;
    srwui_crop = crop;
}

/* Asynchronous decode orchestration (core so the host probe drives the
 * same begin -> poll -> finish sequence as the panel tick): POSIX
 * forks a worker that decode_to_cachefile()s; the host (Windows)
 * build runs the same worker body synchronously inside begin(). */
static char srwui_decode_cachefile[NXUI_PATH];
static unsigned long srwui_decode_calls;
static int srwui_decode_pending;
static int srwui_decode_result;
static int srwui_decode_kill_sent;
static long long srwui_decode_cancel_at, srwui_decode_started_ms;
#ifndef _WIN32
static pid_t srwui_decode_pid = -1;
static int srwui_decode_pipe = -1;
static volatile sig_atomic_t srwui_decode_want_cancel;
static void srwui_decode_on_term(int sig) {
    (void)sig;
    srwui_decode_want_cancel = 1;
}
/* Forked workers must not inherit the panel's locks/display. */
static void srwui_child_close_inherited(int keep_fd) {
    DIR *directory = opendir("/proc/self/fd");
    if (!directory) _exit(127);
    int scan_fd = dirfd(directory);
    struct dirent *entry;
    while ((entry = readdir(directory))) {
        char *end;
        long fd = strtol(entry->d_name, &end, 10);
        if (*entry->d_name && !*end && fd > 2 && fd != scan_fd && fd != keep_fd)
            close((int)fd);
    }
    closedir(directory);
}
#endif
static volatile sig_atomic_t srwui_child_cancel; /* export worker flag */
typedef struct { int fd; unsigned long calls; } srwui_worker_ctx;
static int srwui_worker_progress_cancel(void *ctx) {
    srwui_worker_ctx *progress = (srwui_worker_ctx *)ctx;
    progress->calls++;
#ifndef _WIN32
    if ((progress->calls & 15u) == 0 && progress->fd >= 0) {
        int value = (int)progress->calls;
        ssize_t ignored = write(progress->fd, &value, sizeof value);
        (void)ignored;
    }
    return srwui_decode_want_cancel || srwui_child_cancel;
#else
    (void)progress;
    return 0;
#endif
}
static void srwui_child_on_term(int sig) {
    (void)sig;
    srwui_child_cancel = 1;
}

static void srwui_decode_finish(int code) {
    srwui_decode_pending = 0;
    srwui_decode_stage = 0;
#ifndef _WIN32
    if (srwui_decode_pipe >= 0) { close(srwui_decode_pipe); srwui_decode_pipe = -1; }
    srwui_decode_pid = -1;
#endif
    fprintf(stderr, "SRW_DECODE done code=%d elapsed_ms=%lld\n", code, now_ms() - srwui_decode_started_ms);
    if (code == 0) {
        srwui_release_cache();
        int status = srwui_read_cache_file(srwui_decode_cachefile, &srwui_cache);
        unlink(srwui_decode_cachefile);
        if (status == SRW_OK) {
            srw_preview_cache_key(srwui_src_path, srwui_cache.key,
                                   sizeof srwui_cache.key);
            if (srwui_lut_reload_after_decode()) {
                /* A decoded photo needs no announcement; clearing here
                 * also keeps stale text out of the confirm dialog. */
                srwui_notice[0] = 0;
                srwui_notice_at = 0;
            } else
                srwui_noticef("LUT 读取失败");
            srwui_render();
            /* Show the strip fresh on every decoded photo and restart
             * its idle clock; srw_tick consumes this in the panel TU. */
            srwui_wake_hud = 1;
        } else {
            srwui_return_to_picker();
            srwui_noticef("解码结果读取失败 · 请重试");
        }
    } else {
        unlink(srwui_decode_cachefile);
        srwui_release_cache();
        srwui_return_to_picker();
        srwui_noticef(code == 22 ? "已取消解码 · 未打开文件"
                                 : "无法读取照片，请重选");
    }
    dirty = 1;
}

static int srwui_decode_active(void) { return srwui_decode_pending; }

static void srwui_decode_cancel(void) {
    if (!srwui_decode_pending || srwui_decode_cancel_at) return;
    srwui_decode_cancel_at = now_ms();
#ifndef _WIN32
    if (srwui_decode_pid > 0) kill(srwui_decode_pid, SIGTERM);
#endif
    srwui_noticef("正在取消解码…");
    dirty = 1;
}

/* Unique RAM temp for the hand-off. Never beside the source: a sibling
 * path would write to DCIM on every preview, delete a pre-existing
 * same-name file at startup, and fail outright on a locked card. The
 * file is created fresh here, so nothing pre-existing is ever removed;
 * finish unlinks exactly this path. */
static int srwui_make_cachefile(char *out, size_t size) {
#ifndef _WIN32
    char tmpl[64] = "/tmp/srwui-cache-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) return -1;
    close(fd);
    if (snprintf(out, size, "%s", tmpl) >= (int)size) { unlink(tmpl); return -1; }
    return 0;
#else
    char dir[MAX_PATH];
    if (!GetTempPathA(sizeof dir, dir)) return -1;
    if (!GetTempFileNameA(dir, "scc", 0, out)) return -1;
    if (strlen(out) + 1 > size) { unlink(out); return -1; }
    return 0;
#endif
}

/* Start decoding srwui_src_path (set by srwui_select_file_for_decode).
 * Returns 0 when a worker (or the synchronous host body) is pending. */
static int srwui_decode_begin(void) {
    if (srwui_decode_pending || !srwui_src_path[0]) return -1;
    if (srwui_make_cachefile(srwui_decode_cachefile,
                             sizeof srwui_decode_cachefile))
        return -1;
    srwui_decode_started_ms = now_ms();
    srwui_decode_calls = 0;
    srwui_decode_cancel_at = 0;
    srwui_decode_kill_sent = 0;
    srwui_decode_result = 0;
#ifndef _WIN32
    int pipefd[2];
    if (pipe(pipefd)) { unlink(srwui_decode_cachefile); return -1; }
    srwui_decode_want_cancel = 0;
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        close(pipefd[0]);
        srwui_child_close_inherited(pipefd[1]);
        signal(SIGPIPE, SIG_IGN);
        signal(SIGTERM, srwui_decode_on_term);
        /* JPEG has no row count in the parent. Leave the pipe silent until
         * exit so select wakes on completion, not on invisible progress. */
        srwui_worker_ctx progress = {srwui_jpeg ? -1 : pipefd[1], 0};
        int status = srwui_decode_to_cachefile(srwui_src_path,
                                               srwui_decode_cachefile,
                                               srwui_worker_progress_cancel,
                                               &progress);
        int code = srwui_decode_want_cancel ? 22 : status == SRW_OK ? 0 :
                   status == SRW_DEV_CANCELLED ? 22 : 1;
        _exit(code);
    }
    close(pipefd[1]);
    if (pid < 0) { close(pipefd[0]); unlink(srwui_decode_cachefile); return -1; }
    int flags = fcntl(pipefd[0], F_GETFL, 0);
    if (flags >= 0) fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
    srwui_decode_pid = pid;
    srwui_decode_pipe = pipefd[0];
#else
    {
        int status = srwui_decode_to_cachefile(srwui_src_path,
                                               srwui_decode_cachefile,
                                               NULL, NULL);
        srwui_decode_result = status == SRW_OK ? 0 : 1;
    }
#endif
    srwui_decode_pending = 1;
    return 0;
}

static unsigned srwui_percent(unsigned long calls, unsigned long total) {
    unsigned pct = total ? (unsigned)(calls * 100u / total) : 0;
    return pct < 100 ? pct : 99;
}

static void srwui_decode_poll(void) {
    if (!srwui_decode_pending) return;
#ifndef _WIN32
    if (srwui_decode_pipe >= 0) {
        int value;
        ssize_t n;
        unsigned before = srwui_percent(srwui_decode_calls, srwui_eff_h);
        while ((n = read(srwui_decode_pipe, &value, sizeof value))
               == (ssize_t)sizeof value)
            srwui_decode_calls = (unsigned long)value;
        if (!n) {
            close(srwui_decode_pipe);
            srwui_decode_pipe = -1;
        }
        if (!srwui_decode_cancel_at && before != srwui_percent(srwui_decode_calls, srwui_eff_h))
            dirty = 1;
    }
    int status = 0;
    pid_t done = waitpid(srwui_decode_pid, &status, WNOHANG);
    if (done == srwui_decode_pid) {
        int code = WIFEXITED(status) ? WEXITSTATUS(status)
                   : srwui_decode_cancel_at ? 22 : 1;
        srwui_decode_finish(code);
        return;
    }
    if (done < 0 && errno != EINTR) {
        srwui_decode_finish(1);
        return;
    }
    /* One SIGKILL only, then keep reaping non-blockingly above; the
     * finish path unlinks this round's recorded cache file. */
    if (srwui_decode_cancel_at && !srwui_decode_kill_sent &&
        now_ms() - srwui_decode_cancel_at > 8000) {
        fprintf(stderr, "SRW_DECODE stuck pid=%ld killing\n",
                (long)srwui_decode_pid);
        kill(srwui_decode_pid, SIGKILL);
        srwui_decode_kill_sent = 1;
    }
#else
    srwui_decode_finish(srwui_decode_result);
#endif
}

/* ------------------------------------------------------------------ */
/* Save transaction helpers                                            */
/* ------------------------------------------------------------------ */

/* Directory part of path, or "." when there is none. */
static void srwui_dirname(const char *path, char *out, size_t size) {
    const char *slash = strrchr(path, '/');
    if (!slash || slash == path) {
        snprintf(out, size, "%s", slash ? "/" : ".");
        return;
    }
    size_t len = (size_t)(slash - path);
    if (len >= size) len = size - 1;
    memcpy(out, path, len);
    out[len] = 0;
}

/* Next available NXD_####.JPG next to src (develop layer owns the rule:
 * never takes the number of an original RAW/JPEG pair). */
static int srwui_next_output(const char *src, char *out, size_t size) {
    char dir[NXUI_PATH];
    srwui_dirname(src, dir, sizeof dir);
    return srw_develop_next_jpeg_path(dir, out, size);
}

/* Free space in MiB, -1 when the volume cannot be asked. */
static long long srwui_free_mb(const char *dir) {
#ifdef _WIN32
    ULARGE_INTEGER free_bytes;
    if (!GetDiskFreeSpaceExA(dir, &free_bytes, NULL, NULL)) return -1;
    return (long long)(free_bytes.QuadPart / (1024ull * 1024ull));
#else
    struct statvfs vfs;
    if (statvfs(dir, &vfs)) return -1;
    return (long long)((unsigned long long)vfs.f_bavail * vfs.f_frsize
                       / (1024ull * 1024ull));
#endif
}

/* Choose (probe) a free export temp sibling for dst and record it in
 * srwui_temp_path as this round's temp name for the worker. The
 * parent never unlinks it after a kill (no verified identity the
 * file there is the worker's); graceful paths self-clean in the
 * worker, killed paths retain it unsettled and say so.
 * Probing mirrors the develop naming (<dst>.tmp<pid>[.n]) with O_EXCL:
 * an existing candidate (stale temp, sentinel) is skipped untouched.
 * The probe file itself is closed and unlinked here — it is this
 * call's own creation, never a pre-existing file. */
static int srwui_choose_temp_path(const char *dst, char *out, size_t size) {
    long pid;
#ifdef _WIN32
    pid = (long)_getpid();
#else
    pid = (long)getpid();
#endif
    for (int attempt = 0; attempt < 128; attempt++) {
        int n = attempt == 0
            ? snprintf(out, size, "%s.tmp%ld", dst, pid)
            : snprintf(out, size, "%s.tmp%ld.%d", dst, pid, attempt);
        if (n < 0 || (size_t)n >= size) return -1;
        int fd = open(out, O_WRONLY | O_CREAT | O_EXCL
#ifdef O_CLOEXEC
                          | O_CLOEXEC
#endif
                      , 0600);
        if (fd < 0) {
            if (errno == EEXIST) continue;
            return -1;
        }
        close(fd);
        unlink(out); /* our own probe file; the worker recreates it */
        return 0;
    }
    return -1;
}

/* Blocking export with the current session parameters. The panel runs
 * this in a forked worker; the host probe runs it in-process. */
static int srwui_export_blocking(const char *src, const char *dst,
                                 srw_cancel_fn cancel, void *cancel_ctx,
                                 srw_export_stats *stats) {
    srw_develop_params p;
    srwui_make_params(&p, 0);
    p.cancel = cancel;
    /* The panel may be showing the original. Always thumbnail the edit. */
    int compare=srwui_compare;
    srwui_compare=0;
    srwui_render();
    uint32_t x=srwui_preview_ox,y=srwui_preview_oy,w=srwui_preview_dw,h=srwui_preview_dh;
    srwui_crop_preview_rect(&x,&y,&w,&h);
    p.preview=srwui_preview_pixels+y*SRWUI_PREVIEW_W+x;
    p.preview_w=w; p.preview_h=h; p.preview_stride=SRWUI_PREVIEW_W;
    if (nx_tex_active(srwui_fx)) {
        p.texture=srwui_fx;
        p.texture_seed=srwui_seed;
        p.texture_map=&srwui_fx_map;
        p.texture_width=srwui_preview_dw;
        p.texture_height=srwui_preview_dh;
    }
    p.cancel_ctx = cancel_ctx;
    /* The compare view is display-only; a save always uses the session
     * LUT/adjustments, never the original-compare parameters. */
    int result=srw_develop_export_jpeg_file(src, dst, &p, NULL, stats);
    if(compare) { srwui_compare=compare; srwui_render(); }
    return result;
}

#ifndef NX_SRW_NO_DRAW
/* ------------------------------------------------------------------ */
/* Panel behaviour (nxui only)                                         */
/* ------------------------------------------------------------------ */

static void srw_exit_page(void);
static void srwui_start_export(void);
static void srwui_cancel_export(void);

static pid_t srwui_export_pid = -1;
static int srwui_export_pipe = -1;
static unsigned long srwui_export_calls;
static long long srwui_export_started_ms, srwui_export_cancel_ms;
static int srwui_export_cancel_sent;
static int srwui_export_kill_sent;
static unsigned long srwui_export_total_calls;
static int srwui_export_status;
static int srwui_render_pending;
static unsigned srwui_preview_count;
static long long srwui_preview_total_ms, srwui_preview_max_ms;
#include <sys/mman.h>
struct srwui_edit {
    int index, strength, crop, tune[SRW_TUNE_FIELDS];
    unsigned fx;
};
static struct srwui_edit srwui_saved;
static struct srwui_edit srwui_snapshot(void) {
    struct srwui_edit v = {srwui_lut_index,srwui_strength,srwui_crop,{0},srwui_fx};
    memcpy(v.tune,srwui_tune,sizeof v.tune);
    if (!nx_tex_active(v.fx)) v.fx=0;
    return v;
}
static int srwui_unsaved(void) {
    struct srwui_edit v=srwui_snapshot();
    return memcmp(&v,&srwui_saved,sizeof v)!=0;
}
/* One in-flight slot. The parent owns it until send, the worker owns
 * it until reply. Further edits coalesce in the panel's live state. */
struct srwui_frame {
    struct srwui_edit edit;
    int loaded, compare, has_master;
    unsigned generation;
    uint8_t master[33*33*33][3];
    uint16_t table[SRW_LUT3D_WORDS];
    uint32_t pixels[SRWUI_PREVIEW_W * SRWUI_PREVIEW_H];
};
static struct srwui_frame *srwui_slot;
static pid_t srwui_renderer=-1;
static int srwui_frame_fd=-1, srwui_frame_busy, srwui_want_confirm;
static long long srwui_frame_at, srwui_dialog_at;
static unsigned long srwui_dialog_serial;
static int srwui_dialog_ready(unsigned long serial) {
    return srwui_dialog_at && now_ms()-srwui_dialog_at>=280 &&
           (long)(serial-srwui_dialog_serial)>=0;
}
static int srwui_gesture, srwui_touch_x, srwui_touch_y, srwui_prior_compare;
static long long srwui_hold_due;
static void srwui_stop_renderer(void) {
    if (srwui_frame_fd>=0) close(srwui_frame_fd);
    srwui_frame_fd=-1;
    if (srwui_renderer>0) {
        kill(srwui_renderer,SIGKILL);
        while (waitpid(srwui_renderer,NULL,0)<0 && errno==EINTR) {}
        srwui_renderer=-1;
    }
    if (srwui_slot) munmap(srwui_slot,sizeof *srwui_slot);
    srwui_slot=NULL;
    srwui_frame_busy=srwui_render_pending=srwui_want_confirm=0;
    srwui_gesture=0;
    srwui_hold_due=0;
}
static int srwui_start_renderer(void) {
    int pair[2];
    if (socketpair(AF_UNIX,SOCK_STREAM,0,pair)) return 0;
    srwui_slot=mmap(NULL,sizeof *srwui_slot,PROT_READ|PROT_WRITE,
                    MAP_ANONYMOUS|MAP_SHARED,-1,0);
    if (srwui_slot==MAP_FAILED || pair[0]>=FD_SETSIZE) {
        if (srwui_slot!=MAP_FAILED) munmap(srwui_slot,sizeof *srwui_slot);
        srwui_slot=NULL; close(pair[0]); close(pair[1]); return 0;
    }
    pid_t parent=getpid();
    srwui_renderer=fork();
    if (!srwui_renderer) {
        if (prctl(PR_SET_PDEATHSIG,SIGKILL) || getppid()!=parent) _exit(125);
        srwui_child_close_inherited(pair[1]);
        for (;;) {
            unsigned char token;
            ssize_t n;
            do n=read(pair[1],&token,1); while(n<0 && errno==EINTR);
            if (n!=1) _exit(0);
            srwui_strength=srwui_slot->edit.strength;
            srwui_fx=srwui_slot->edit.fx;
            srwui_compare=srwui_slot->compare;
            srwui_lut_loaded=srwui_slot->loaded;
            if (srwui_generation!=srwui_slot->generation) {
                srwui_generation=srwui_slot->generation;
                srwui_prepared.coord_ready=0;
                srwui_has_master=srwui_slot->has_master;
                if (srwui_has_master)
                    memcpy(srwui_master.rgb,srwui_slot->master,sizeof srwui_master.rgb);
            }
            memcpy(srwui_tune,srwui_slot->edit.tune,sizeof srwui_tune);
            if (srwui_lut_loaded) memcpy(srwui_lut_table,srwui_slot->table,sizeof srwui_lut_table);
            srwui_render();
            memcpy(srwui_slot->pixels,srwui_preview_pixels,sizeof srwui_preview_pixels);
            if (send(pair[1],&token,1,MSG_NOSIGNAL)!=1) _exit(0);
        }
    }
    close(pair[1]);
    if (srwui_renderer<0) {
        close(pair[0]); munmap(srwui_slot,sizeof *srwui_slot); srwui_slot=NULL; return 0;
    }
    srwui_frame_fd=pair[0];
    return 1;
}
static void srwui_enter_confirm(void);
static void srwui_preview_tick(void) {
    unsigned char token=1;
    if (srwui_frame_busy) {
        ssize_t n=recv(srwui_frame_fd,&token,1,MSG_DONTWAIT);
        if (n<0 && (errno==EAGAIN || errno==EINTR)) return;
        if (n!=1) goto fallback;
        srwui_frame_busy=0;
        long long elapsed=now_ms()-srwui_frame_at;
        srwui_preview_count++;
        srwui_preview_total_ms+=elapsed;
        if (elapsed>srwui_preview_max_ms) srwui_preview_max_ms=elapsed;
        if (!srwui_render_pending) {
            memcpy(srwui_preview_pixels,srwui_slot->pixels,sizeof srwui_preview_pixels);
            srwui_render_seq++;
            dirty=1;
        }
    }
    if (srwui_render_pending) {
        srwui_render_pending=0;
        if (srwui_frame_fd<0 && !srwui_start_renderer()) goto fallback;
        srwui_slot->edit=srwui_snapshot();
        srwui_slot->loaded=srwui_lut_loaded;
        if (srwui_slot->generation!=srwui_generation) {
            srwui_slot->generation=srwui_generation;
            srwui_slot->has_master=srwui_has_master;
            if (srwui_has_master)
                memcpy(srwui_slot->master,srwui_master.rgb,sizeof srwui_master.rgb);
        }
        srwui_slot->compare=srwui_compare;
        if (srwui_lut_loaded) memcpy(srwui_slot->table,srwui_lut_table,sizeof srwui_lut_table);
        srwui_frame_at=now_ms();
        if (send(srwui_frame_fd,&token,1,MSG_DONTWAIT|MSG_NOSIGNAL)!=1) goto fallback;
        srwui_frame_busy=1;
        return;
    }
    if (srwui_want_confirm) {
        srwui_want_confirm=0;
        srwui_enter_confirm();
    }
    return;
fallback: {
        int confirm=srwui_want_confirm;
        fprintf(stderr,"SRW_PREVIEW synchronous fallback errno=%d\n",errno);
        srwui_stop_renderer();
        srwui_render();
        dirty=1;
        if (confirm) srwui_enter_confirm();
    }
}
static void srwui_adjust(int delta) {
    /* Decode in flight: physical keys are already consumed in srw_key,
     * but touch rows/buttons reach this funnel directly. Block every
     * LUT/parameter/crop change until the worker finishes; cancel and
     * back stay available through srw_back. */
    if (srwui_decode_stage) return;
    if (srwui_focus == SRWUI_FOCUS_LUT) {
        int next = srwui_lut_index + delta;
        if (next < 0) next = srwui_catalog_count;
        if (next > srwui_catalog_count) next = 0;
        /* Stepping to a look leaves original-compare: the preview must
         * show the look just picked, never the un-LUT develop. */
        srwui_compare = 0;
        if (!srwui_load_lut(next)) {
            srwui_noticef("LUT 读取失败");
            srwui_lut_index = 0;
            srwui_lut_loaded = 0;
        }
    } else if (srwui_focus == SRWUI_FOCUS_COMPARE) {
        srwui_compare = !srwui_compare;
    } else if (srwui_focus > SRWUI_FOCUS_LUT && srwui_focus < SRWUI_FOCUS_COMPARE) {
        int field = srwui_focus - SRWUI_FOCUS_PARAM;
        /* Adjusting a value likewise leaves compare, so the change is
         * visible at once; strength is inert while the LUT is off. */
        if (field == 7 && srwui_lut_index == 0) return;
        srwui_compare = 0;
        if (field == 7) {
            srwui_strength += 5 * delta;
            if (srwui_strength < 0) srwui_strength = 0;
            if (srwui_strength > 100) srwui_strength = 100;
        } else {
            srwui_tune[field] += delta;
            if (srwui_tune[field] < -10) srwui_tune[field] = -10;
            if (srwui_tune[field] > 10) srwui_tune[field] = 10;
        }
    } else if (srwui_focus>=SRWUI_FOCUS_TEXTURE && srwui_focus<SRWUI_FOCUS_SAVE) {
        int field=srwui_focus-SRWUI_FOCUS_TEXTURE;
        srwui_fx_edited = 1;
        tex_set(&srwui_fx,field,tex_value(srwui_fx,field)+delta);
        srwui_compare=0;
    } else if (srwui_focus == SRWUI_FOCUS_CROP) {
        /* Left/right cycles the crop exactly like OK; the preview
         * overlay and the export frame share srwui_crop, so the
         * effect updates on the next paint. */
        srwui_crop_step(delta);
        dirty = 1;
        return;
    } else {
        return;
    }
    dirty = 1;
}

/* Shared-HUD field mapping: fields 0..7 are the eight parameters, 8 is
 * original-compare and 9 is crop. srwui_focus already encodes them
 * (PARAM+field, COMPARE, CROP), so the HUD host below translates. */
static int srwui_focus_of_field(int field) {
    return SRWUI_FOCUS_PARAM + field;
}
static int srwui_field_of_focus(void) {
    if (srwui_focus >= SRWUI_FOCUS_PARAM && srwui_focus < SRWUI_FOCUS_SAVE)
        return srwui_focus - SRWUI_FOCUS_PARAM;
    return 0;
}

static void srwui_enter_confirm(void) {
    if (mfw_readonly) {
        srwui_noticef("截图模式不另存");
        dirty = 1;
        return;
    }
    char dir[NXUI_PATH];
    srwui_dirname(srwui_src_path, dir, sizeof dir);
    if (srwui_next_output(srwui_src_path, srwui_dst_path,
                          sizeof srwui_dst_path)) {
        srwui_noticef("取不到可用文件名（编号已满或目录不可读）");
        dirty = 1;
        return;
    }
    long long free_mb = srwui_free_mb(dir);
    if (free_mb >= 0 && free_mb < SRWUI_MIN_FREE_MB) {
        srwui_noticef("卡内剩余空间不足（%lld MiB）· 未开始另存", free_mb);
        dirty = 1;
        return;
    }
    /* Entering confirmation drops develop-era notices; only a fresh
     * export error (set on the way back to CONFIRM) is shown there. */
    srwui_notice[0] = 0;
    srwui_notice_at = 0;
    fprintf(stderr, "SRW_PREVIEW renders=%u total_ms=%lld max_ms=%lld lut=%d strength=%d fx=%u\n",
            srwui_preview_count, srwui_preview_total_ms, srwui_preview_max_ms,
            srwui_lut_index, srwui_strength, srwui_fx);
    srwui_dialog_at=0;
    srwui_phase = SRWUI_CONFIRM;
    dirty = 1;
}

/* OK / bake touch in the carousel. Compare never bakes what is not on
 * screen: with original-compare showing, the first OK only turns the
 * compare off; a second OK (or the bake pill) reaches confirmation. */
static void srwui_request_bake(void) {
    if (srwui_decode_stage || srwui_gesture==3) return;
    srwui_hold_due=srwui_gesture=0;
    if (srwui_compare) {
        srwui_compare = 0;
        srwui_render_pending = dirty = 1;
        return;
    }
    if (srwui_render_pending || srwui_frame_busy) {
        srwui_want_confirm=dirty=1;
        return;
    }
    srwui_enter_confirm();
}

static void srwui_start_export(void) {
    if (mfw_readonly) {
        srwui_phase = SRWUI_DEVELOP;
        srwui_noticef("截图模式不另存");
        dirty = 1;
        return;
    }
    /* Recompute the name at start time: the confirm screen may have sat
     * while other files were written elsewhere on the card. */
    char next[NXUI_PATH];
    if (srwui_next_output(srwui_src_path, next, sizeof next)) {
        srwui_phase = SRWUI_DEVELOP;
        srwui_noticef("取不到可用文件名（编号已满或目录不可读）");
        dirty = 1;
        return;
    }
    if (strcmp(next,srwui_dst_path)) {
        strcpy(srwui_dst_path,next);
        srwui_noticef("编号已变更，请重新确认");
        srwui_dialog_at=0;
        dirty=1;
        return;
    }
    char dir[NXUI_PATH];
    srwui_dirname(srwui_src_path, dir, sizeof dir);
    long long free_mb = srwui_free_mb(dir);
    if (free_mb >= 0 && free_mb < SRWUI_MIN_FREE_MB) {
        srwui_phase = SRWUI_DEVELOP;
        srwui_noticef("卡内剩余空间不足（%lld MiB）· 未开始另存", free_mb);
        dirty = 1;
        return;
    }
    /* Retain the attempted temp name for diagnostics if the worker dies. */
    if (srwui_choose_temp_path(srwui_dst_path, srwui_temp_path,
                               sizeof srwui_temp_path)) {
        srwui_phase = SRWUI_DEVELOP;
        srwui_noticef("另存未能启动 · 请重试");
        dirty = 1;
        return;
    }
    int pipefd[2];
    if (pipe(pipefd)) {
        srwui_phase = SRWUI_DEVELOP;
        srwui_noticef("另存未能启动 · 请重试");
        dirty = 1;
        return;
    }
    /* Progress denominator: one cancel poll per effective row plus one
     * per 16-row MCU group in the export loop. */
    uint32_t crop_x, crop_y, crop_w, crop_h;
    srw_develop_crop_rect(srwui_eff_w, srwui_eff_h, srwui_orientation, srwui_crop,
                          &crop_x, &crop_y, &crop_w, &crop_h);
    srwui_export_total_calls = srwui_eff_h + (crop_h + 15u) / 16u + 1u;
    srwui_export_calls = 0;
    srwui_export_status = 0;
    srwui_export_cancel_sent = 0;
    srwui_export_kill_sent = 0;
    srwui_export_cancel_ms = 0;
    srwui_child_cancel = 0;
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        /* Worker: inherits the session state (LUT table, params) and
         * the export paths. Never returns into the panel loop. */
        close(pipefd[0]);
        srwui_child_close_inherited(pipefd[1]);
        signal(SIGPIPE, SIG_IGN);
        signal(SIGTERM, srwui_child_on_term);
        srwui_worker_ctx progress = {pipefd[1], 0};
        srw_export_stats stats;
        int status = srwui_export_blocking(srwui_src_path, srwui_dst_path,
                                           srwui_worker_progress_cancel, &progress,
                                           &stats);
        /* Row-level cancel returns SRW_ABORTED from the decode loop
         * with stats.cancelled set (verified on host); MCU-group
         * cancel returns SRW_DEV_CANCELLED. Map both to 22. */
        int code = status == SRW_OK ? 0 :
                   status == SRW_DEV_EXISTS ? 21 :
                   (status == SRW_DEV_CANCELLED || stats.cancelled) ? 22 :
                   status == SRW_DEV_JPEG ? 24 :
                   status == SRW_DEV_IO ? 20 : 1;
        _exit(code);
    }
    close(pipefd[1]);
    if (pid < 0) {
        close(pipefd[0]);
        srwui_phase = SRWUI_DEVELOP;
        srwui_noticef("另存未能启动 · 请重试");
        dirty = 1;
        return;
    }
    int flags = fcntl(pipefd[0], F_GETFL, 0);
    if (flags >= 0) fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);
    srwui_export_pid = pid;
    srwui_export_pipe = pipefd[0];
    srwui_export_started_ms = now_ms();
    srwui_phase = SRWUI_EXPORTING;
    srwui_noticef("正在另存全尺寸 JPEG…");
    dirty = 1;
    fprintf(stderr, "SRW_EXPORT start pid=%ld dst=%s crop=%d lut=%d\n",
            (long)pid, srwui_dst_path, srwui_crop, srwui_lut_index);
}

static void srwui_cancel_export(void) {
    if (srwui_export_pid > 0 && !srwui_export_cancel_sent) {
        kill(srwui_export_pid, SIGTERM);
        srwui_export_cancel_sent = 1;
        srwui_export_cancel_ms = now_ms();
        srwui_noticef("正在取消…");
        dirty = 1;
    }
}

static void srwui_finish_export(int code) {
    srwui_temp_path[0] = 0; /* this round's recorded temp is settled */
    const char *base = strrchr(srwui_dst_path, '/');
    base = base ? base + 1 : srwui_dst_path;
    pid_t pid = srwui_export_pid;
    srwui_export_pid = -1;
    if (srwui_export_pipe >= 0) {
        close(srwui_export_pipe);
        srwui_export_pipe = -1;
    }
    fprintf(stderr, "SRW_EXPORT done pid=%ld code=%d dst=%s elapsed_ms=%lld\n",
            (long)pid, code, srwui_dst_path, now_ms() - srwui_export_started_ms);
    if (code == 0) {
#if defined(__arm__) && defined(__linux__)
        if (!strcmp(srwui_media_root,"/mnt/mmc/DCIM")) {
            /* One scan covers all successful exports since leaving liveview. */
            int fd=open("/var/run/nx300m-bake-rescan",O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,0600);
            if (fd>=0) close(fd);
            else if (errno!=EEXIST) fprintf(stderr,"SRW_EXPORT rescan errno=%d\n",errno);
        }
#endif
        /* Keep the editor bound to src_path. MENU and Fn can both use
         * the new copy without another directory walk on a large card. */
        if (srwui_deferred_jpeg[0]) {
            strcpy(srwui_deferred_jpeg, srwui_dst_path);
        } else if (srwui_jpeg) {
            long long bytes, mtime;
            unsigned mode;
            if (!srwui_stat_path(srwui_dst_path, &bytes, &mode, &mtime) && S_ISREG(mode)) {
                int i = 0;
                while (i < srwui_file_count && strcmp(srwui_collect[i].path, srwui_dst_path)) i++;
                if (i < srwui_file_count || !srwui_collect_add(srwui_dst_path, mtime, bytes)) {
                    srwui_collect_entry copy = srwui_collect[i];
                    copy.mtime = mtime;
                    copy.bytes = bytes;
                    while (i > 0 && srwui_scan_cmp_desc(&copy, &srwui_collect[i-1]) < 0) {
                        srwui_collect[i] = srwui_collect[i-1];
                        i--;
                    }
                    srwui_collect[i] = copy;
                    srwui_file_total = srwui_file_count = (int)srwui_collect_n;
                    srwui_file_sel = i;
                }
            }
        }
        srwui_saved=srwui_snapshot();
        srwui_phase = SRWUI_DONE;
        srwui_noticef("已另存 %s", base);
    } else if (code == 21) {
        srwui_dialog_at=0;
        srwui_phase = SRWUI_CONFIRM;
        srwui_noticef("目标已存在，未覆盖已有文件 · 可重试另存");
    } else if (code == 22) {
        srwui_phase = SRWUI_DEVELOP;
        srwui_noticef("已取消另存");
    } else if (code == 23) {
        srwui_phase = SRWUI_DEVELOP;
        srwui_noticef("结果未确认 · 请检查 %s", base);
    } else if (code == 24) {
        srwui_phase = SRWUI_DEVELOP;
        srwui_noticef("JPEG 保存失败 · 未落卡");
    } else if (code == 20) {
        srwui_phase = SRWUI_DEVELOP;
        srwui_noticef("写入失败（空间不足或卡错误）· 未落卡");
    } else {
        srwui_phase = SRWUI_DEVELOP;
        srwui_noticef("另存失败 · 未落卡");
    }
    dirty = 1;
}

/* Runs every loop tick while this page is up: the two-step decode (paint
 * "decoding" first, build on the next tick) and export polling. */
/* Recompute the HUD operability gate and consume a pending decode wake.
 * Called at tick entry and again right after decode polling, so the
 * tick that finishes a decode already wakes the strip and arms the
 * idle deadline before motion_tick and the loop's select scheduling
 * run in the same iteration (otherwise needs_tick goes false and the
 * loop sleeps on input with the wake unconsumed). */
static void srwui_hud_sync(void) {
    srw_hud_active = mfw_preview == 12 && srwui_phase == SRWUI_DEVELOP &&
                     !srwui_decode_stage && srwui_cache.linear_rgb16;
    if (srwui_wake_hud) {
        srwui_wake_hud = 0;
        if (srw_hud_active) lut_hud_activity();
    }
}

static void srw_tick(void) {
    /* HUD idle/animation only counts while the develop strip is actually
     * operable; selection, decoding and the save phases never run it
     * down to the badge before the user has seen the cards. */
    srwui_hud_sync();
    if (mfw_preview != 12) return;
    if (srw_hud_active && !queue.close_requested) {
        if (srwui_hold_due && now_ms()>=srwui_hold_due) {
            srwui_hold_due=0;
            srwui_gesture=3;
            srwui_prior_compare=srwui_compare;
            srwui_compare=srwui_render_pending=dirty=1;
        }
        srwui_preview_tick();
    }
    /* Panel closing (half-press S1/MENU): cancel workers first; the
     * main loop hides the panel, then waits for reap because
     * srw_needs_tick() stays true until the worker finishes cleanup. */
    if (queue.close_requested) {
        srwui_stop_renderer();
        srwui_deferred_jpeg[0] = 0;
        if (srwui_phase == SRWUI_EXPORTING)
            srwui_cancel_export();
        if (srwui_decode_stage == 3)
            srwui_decode_cancel();
        else if (srwui_decode_stage == 1 || srwui_decode_stage == 2)
            srwui_decode_stage = 0; /* never forked: nothing to reap */
    }
    if (srwui_decode_stage == 1) {
        srwui_decode_stage = 2;
        dirty = 1;
        return;
    }
    if (srwui_decode_stage == 2) {
        if (srwui_decode_begin()) {
            srwui_decode_stage = 0;
            srwui_return_to_picker();
            srwui_noticef("解码未能启动 · 请重试");
        } else {
            srwui_decode_stage = 3;
        }
        dirty = 1;
        return;
    }
    if (srwui_decode_stage == 3) {
        srwui_decode_poll();
        /* decode_finish may have just cleared the stage and set the wake:
         * settle both now, in this same round. */
        srwui_hud_sync();
        return;
    }
    if (srwui_phase != SRWUI_EXPORTING || srwui_export_pid <= 0) return;
    if (srwui_export_pipe >= 0) {
        int value;
        ssize_t n;
        unsigned before = srwui_percent(srwui_export_calls, srwui_export_total_calls);
        while ((n = read(srwui_export_pipe, &value, sizeof value))
               == (ssize_t)sizeof value)
            srwui_export_calls = (unsigned long)value;
        if (!srwui_export_cancel_sent && before != srwui_percent(srwui_export_calls, srwui_export_total_calls))
            dirty = 1;
    }
    int status = 0;
    pid_t done = waitpid(srwui_export_pid, &status, WNOHANG);
    if (done == srwui_export_pid) {
        int code;
        if (WIFEXITED(status)) {
            code = WEXITSTATUS(status);
        } else {
            /* Signaled (our SIGKILL landed, or a crash): the worker
             * could not clean up, and the parent holds no verified
             * identity for the temp it created (the worker recreates
             * the recorded name itself), nor proof of who owns a dst
             * that may have appeared. Never unlink by guessed/recorded
             * name here and never assert success or cancellation:
             * the non-photo temp is retained for inspection and the
             * result is reported as unconfirmed. Graceful cancel is
             * unaffected — the worker unlinks its own temp then. */
            fprintf(stderr, "SRW_EXPORT signaled temp_retained=%s\n",
                    srwui_temp_path);
            code = 23;
        }
        srwui_finish_export(code);
        return;
    }
    if (done < 0 && errno != EINTR) {
        srwui_finish_export(1);
        return;
    }
    /* One SIGKILL only (8 s after the graceful SIGTERM), then keep
     * reaping non-blockingly above — never a blocking waitpid, which
     * can hang the loop. The reap decides the outcome from the real
     * exit status / published fact. */
    if (srwui_export_cancel_sent && !srwui_export_kill_sent &&
        now_ms() - srwui_export_cancel_ms > 8000) {
        fprintf(stderr, "SRW_EXPORT stuck pid=%ld killing\n",
                (long)srwui_export_pid);
        kill(srwui_export_pid, SIGKILL);
        srwui_export_kill_sent = 1;
    }
}

static int srw_needs_tick(void) {
    return mfw_preview == 12 &&
           (srwui_decode_stage != 0 || srwui_phase == SRWUI_EXPORTING);
}

/* Stock 1.15 playback identity, read-only. Addresses verified against
 * di-camera-app-nx300 (text LOAD vaddr = fileoff + 0x8000): getters at
 * 0x160f18..0x160f3c load the folder/number globals; setters at
 * 0x161db4..0x161ddc store them (ASLPBSingle/UI_PB paths in the app
 * write UI fields 584/585 which these accessors map to
 * 0x4db3b4/0x4db3b8). Both byte ranges must match before any value is
 * trusted, on top of custom_key_context_open's own accessor checks.
 * Only a unique match can start a direct decode. Saving still requires
 * confirmation and nothing here writes to the camera process. */
static const unsigned char srwui_pb_getters[] = {
    0x44,0x3f,0x0a,0xe3,0x4d,0x30,0x40,0xe3,0x70,0x34,0x93,0xe5,0x08,0x30,0x0b,0xe5,
    0x7c,0x01,0x00,0xea,0x44,0x3f,0x0a,0xe3,0x4d,0x30,0x40,0xe3,0x74,0x34,0x93,0xe5,
    0x08,0x30,0x0b,0xe5};
static const unsigned char srwui_pb_setters[] = {
    0x44,0x3f,0x0a,0xe3,0x4d,0x30,0x40,0xe3,0x0c,0x20,0x1b,0xe5,0x70,0x24,0x83,0xe5,
    0xd4,0x01,0x00,0xea,0x44,0x3f,0x0a,0xe3,0x4d,0x30,0x40,0xe3,0x0c,0x20,0x1b,0xe5,
    0x74,0x24,0x83,0xe5,0xcf,0x01,0x00,0xea};
/* 1 = unique stable playback match applied, 2 = ambiguous DCF number,
 * 0 = no trusted match (not single playback, unstable or unreadable). */
static int srwui_preselect_from_playback(void) {
    struct custom_key_context context;
    if (!custom_key_context_open(&context)) return 0;
    unsigned char actual[40];
    uint32_t folder = 0, number = 0;
    int ok = custom_key_context_identity(&context) &&
        custom_key_context_read(&context, 0x160f18, actual, sizeof srwui_pb_getters) &&
        !memcmp(actual, srwui_pb_getters, sizeof srwui_pb_getters) &&
        custom_key_context_read(&context, 0x161db4, actual, sizeof srwui_pb_setters) &&
        !memcmp(actual, srwui_pb_setters, sizeof srwui_pb_setters) &&
        custom_key_context_ready_playback_photo_id(&context, &folder, &number);
    custom_key_context_close(&context);
    fprintf(stderr, "SRW_PRESELECT ok=%d folder=%u number=%u\n", ok, folder, number);
    if (!ok) return 0;
    int applied = srwui_apply_preselect(folder, number);
    if (!applied && srw_direct && !srwui_jpeg) {
        /* A paired photo always starts with clean Bayer data. */
        srwui_jpeg=1;
        srwui_scan();
        applied=srwui_apply_preselect(folder,number);
        if (!applied) { srwui_jpeg=0; srwui_scan(); }
    }
    if (applied == 1)
        srwui_noticef("已定位回放照片");
    else if (applied == 2)
        srwui_noticef("同号不唯一 · 手动选择");
    return applied;
}

/* Start the two-step decode of the selected file (paint, then fork in
 * srw_tick). Sets the develop phase; the user-visible notice names the
 * file. Returns 1 when decoding started. */
static int srwui_group;
static int srwui_begin_decode(const char *saved) {
    if (!saved && !srwui_file_count) {
        srwui_noticef("没有可选照片");
        dirty = 1;
        return 0;
    }
    srwui_fx_edited = 0;
    srwui_group = 0;
    memset(lut_hud_group_pick_memory,0xff,sizeof lut_hud_group_pick_memory);
    lut_hud_scroll=0;
    lut_hud_slide.duration=lut_hud_group_slide.duration=0;
    srwui_load_lut(0);
    if (saved) srwui_fx = 0; /* The JPEG already contains the baked texture. */
    srwui_strength = 100;
    srwui_crop = SRW_CROP_ORIGINAL;
    memset(srwui_tune, 0, sizeof srwui_tune);
    srwui_focus = SRWUI_FOCUS_LUT;
    int select_status = srwui_select_file_for_decode(saved);
    if (select_status != SRW_OK) {
        srwui_noticef("照片打开失败（%d）", select_status);
        dirty = 1;
        return 0;
    }
    srwui_saved=srwui_snapshot();
    srwui_phase = SRWUI_DEVELOP;
    srwui_render_pending = 0;
    lut_hud_peek=0;
    lut_hud_drawer = 0;
    lut_hud_group_menu = 0;
    lut_hud_group_cursor = -1;
    srwui_decode_stage = 1;
    srwui_noticef("正在解码 %s…", srwui_display_name(srwui_src_path));
    dirty = 1;
    return 1;
}

/* ---- Shared liveview-HUD host adapter (playback data only) ----
 * The carousel, cards, drawer, peek, group menu and key rows are drawn
 * and driven by the very same lut_panel components the shooting panel
 * uses; this table only supplies SRW-local read-only data and actions.
 * Nothing here writes shooting selection/tune/favourite/preferences. */
static int srwui_brand[SRWUI_MAX_LOOKS];
static unsigned char srwui_favorite[SRWUI_MAX_LOOKS + 1];
static int srwui_groups[NX_LUT_CATEGORY_COUNT], srwui_group_count;
static int srwui_detect_brand(int i) {
    const char *key = srwui_catalog[i].key, *label = srwui_catalog[i].label;
    if (!strncmp(key, "metol-", 6) || strstr(key, "kodak") || strstr(key, "ilford") ||
        strstr(label, "柯达") || strstr(label, "伊尔福") || strstr(label, "CineStill")) return 9;
    if (strstr(key, "fuji") || strstr(label, "富士")) return 2;
    if (strstr(key, "olympus") || strstr(label, "奥巴") || strstr(label, "奥林巴斯")) return 3;
    if (strstr(key, "pentax") || strstr(label, "宾得")) return 4;
    if (strstr(key, "panasonic") || strstr(label, "松下") || strstr(label, "Pana")) return 5;
    if (strstr(key, "ricoh") || strstr(label, "理光") || strstr(label, "GR ")) return 6;
    if (strstr(key, "sony") || strstr(label, "索尼")) return 7;
    return 8;
}
static int srwui_hud_in_group(void *ctx, int card);
static int srwui_hud_view_height_cb(void *ctx) {
    (void)ctx;
    if (lut_hud_peek) return NX_HUD_PEEK_H;
    if (lut_hud_drawer) return 160;
    if (lut_hud_group_menu) return NX_HUD_TUNE_H;
    if (lut_hud_immersive && lut_hud_compact) return NX_HUD_BADGE_H;
    return 160;
}
static int srwui_hud_y_base_cb(void *ctx) { (void)ctx; return 480 - srwui_hud_view_height_cb(NULL); }
static void srwui_hud_build_cards(void *ctx) {
    (void)ctx;
    lut_hud_count = 0;
    lut_hud_cards[lut_hud_count++] = 0;
    for (int card = 1; card <= srwui_catalog_count; card++)
        if (srwui_hud_in_group(NULL, card)) lut_hud_cards[lut_hud_count++] = card;
}
static int srwui_hud_selected(void *ctx) { (void)ctx; return srwui_lut_index; }
static const char *srwui_hud_card_name(void *ctx, int card) {
    (void)ctx;
    if (card <= 0 || card > srwui_catalog_count) return "无 LUT";
    const char *label = srwui_catalog[card - 1].label;
    const char *brand = lut_category_label(srwui_brand[card - 1]);
    size_t bl = strlen(brand);
    if (bl && !strncmp(label, brand, bl) && label[bl] == ' ' && label[bl + 1])
        return label + bl + 1;
    return label;
}
static const char *srwui_hud_card_full(void *ctx, int card) {
    (void)ctx;
    return card > 0 && card <= srwui_catalog_count ? srwui_catalog[card - 1].label : "无 LUT";
}
static int srwui_hud_card_brand(void *ctx, int card) {
    (void)ctx;
    return card > 0 && card <= srwui_catalog_count ? srwui_brand[card - 1] : 0;
}
static int srwui_hud_card_favorite(void *ctx, int card) {
    (void)ctx;
    return card > 0 && card <= srwui_catalog_count ? srwui_favorite[card] : 0;
}
static int srwui_hud_card_origin(void *ctx, int card) { (void)ctx; (void)card; return 0; }
static int srwui_hud_group_count_cb(void *ctx) { (void)ctx; return srwui_group_count; }
static int srwui_hud_group_at(void *ctx, int pos) {
    (void)ctx;
    return pos >= 0 && pos < srwui_group_count ? srwui_groups[pos] : 0;
}
static const char *srwui_hud_group_label(void *ctx, int group) {
    (void)ctx;
    return lut_category_label(group);
}
static int srwui_hud_current_group(void *ctx) { (void)ctx; return srwui_group; }
static int srwui_hud_in_group(void *ctx, int card) {
    (void)ctx;
    if (card == 0) return srwui_group == 0;
    if (card < 0 || card > srwui_catalog_count) return 0;
    if (srwui_group == 0) return 1;
    if (srwui_group == 1) return srwui_favorite[card];
    if (srwui_group >= NX_LUT_CUSTOM_GROUP_BASE)
        return !!(lut_custom_group_mask[card] & (1u << (srwui_group-NX_LUT_CUSTOM_GROUP_BASE)));
    return srwui_brand[card - 1] == srwui_group;
}
static void srwui_hud_choose(void *ctx, int card) {
    (void)ctx;
    if (card == srwui_lut_index && !srwui_compare) return;
    srwui_compare = 0;
    srwui_render_pending = dirty = 1;
    if (!srwui_load_lut(card)) {
        srwui_noticef("LUT 读取失败");
        srwui_lut_index = 0;
        srwui_lut_loaded = 0;
        srwui_render_pending = dirty = 1;
    }
}
static void srwui_hud_set_group(void *ctx, int group) {
    (void)ctx;
    srwui_group = group;
    if (!srwui_hud_in_group(NULL, srwui_lut_index))
        for (int card = group >= 2 ? 1 : 0; card <= srwui_catalog_count; card++)
            if (srwui_hud_in_group(NULL, card)) { srwui_hud_choose(NULL, card); break; }
}
static void srwui_hud_group_pick(void *ctx, int group, int direction) {
    (void)ctx;
    lut_hud_group_pick(group, direction);
}
/* Wheel repeats queued during a paint share one preview. A touch inside
 * the HUD is handled after the photo commands, so update on the next draw. */
static void srwui_hud_value_changed(void *ctx) {
    (void)ctx;
    srwui_want_confirm=0;
    srwui_render_pending = dirty = 1;
}
static int srwui_pending_action;
static void srwui_hud_confirm(void *ctx) { (void)ctx; srwui_pending_action = 2; }
static void srwui_hud_drawer_confirm(void *ctx) {
    (void)ctx;
    if (lut_hud_drawer) lut_hud_toggle_drawer();
}
static void srwui_hud_close(void *ctx) { (void)ctx; srwui_pending_action = -1; }
static void srwui_hud_toolbar(void *ctx, int id) {
    (void)ctx;
    if (id != 0) return;
    srwui_compare = !srwui_compare;
    lut_hud_group_menu = 0;
    lut_hud_group_cursor = -1;
    resize_panel();
    srwui_hud_value_changed(NULL);
}
static const char *srwui_hud_off_label(void *ctx) { (void)ctx; return srwui_compare ? "看效果" : "看原图"; }
static int srwui_hud_can(void *ctx) { (void)ctx; return 1; }
static int srwui_hud_field_get(void *ctx) { (void)ctx; return srwui_field_of_focus(); }
static void srwui_hud_field_select(void *ctx, int field) {
    (void)ctx;
    int focus = srwui_focus_of_field(field);
    if (focus != srwui_focus) { srwui_focus = focus; dirty = 1; }
}
static int srwui_hud_field_supported(void *ctx, int field) {
    (void)ctx;
    if (field < 7) return 1;
    if (field == 7) return srwui_lut_index > 0;
    if (field >= 10 && !nx_tex_enabled(srwui_data_root())) return 0;
    if (field == 10+TEX_SIZE) return tex_value(srwui_fx,TEX_GRAIN) != 0;
    return 1;
}
static const char *srwui_hud_field_label(void *ctx, int field) {
    (void)ctx;
    if (field < 8) return nx_tune_label(field);
    if (field>=10) return tex_labels[field-10];
    return field == 8 ? "原图对比" : "裁切";
}
static void srwui_hud_field_value_text(void *ctx, int field, char *buf, size_t size) {
    (void)ctx;
    if (field < 7) snprintf(buf, size, "%+d", srwui_tune[field]);
    else if (field == 7) { if (srwui_lut_index > 0) snprintf(buf, size, "%d%%", srwui_strength); else snprintf(buf, size, "—"); }
    else if (field == 8) snprintf(buf, size, "%s", srwui_compare ? "开" : "关");
    else if(field>=10) tex_format(buf,size,field-10,tex_value(srwui_fx,field-10));
    else snprintf(buf, size, "%s", srwui_crop_names[srwui_crop]);
}
static float srwui_hud_field_frac(void *ctx, int field) {
    (void)ctx;
    if(field==8) return (float)srwui_compare;
    if(field>=10) return (float)tex_value(srwui_fx,field-10)/tex_max[field-10];
    if (field == 7) return (float)srwui_strength / 100.0f;
    if (field < 7) return ((float)srwui_tune[field] + 10.0f) / 20.0f;
    return 0.0f;
}
static void srwui_hud_field_set(void *ctx, int field, float tpos) {
    (void)ctx;
    srwui_hud_field_select(NULL,field);
    if (field>=10) {
        srwui_fx_edited = 1;
        tex_set(&srwui_fx,field-10,(int)(tpos*tex_max[field-10]+0.5f));
    } else if (field == 7) {
        int v = (int)(tpos * 100.0f + 0.5f);
        srwui_strength = v < 0 ? 0 : v > 100 ? 100 : v;
    } else if (field < 7) {
        int v = (int)(tpos * 20.0f + 0.5f) - 10;
        srwui_tune[field] = v < -10 ? -10 : v > 10 ? 10 : v;
    }
    if (srwui_compare) { srwui_compare = 0; srwui_hud_value_changed(NULL); }
}
static void srwui_hud_field_adjust(void *ctx, int field, int delta) {
    (void)ctx;
    if (!srwui_hud_field_supported(NULL,field)) return;
    float before = srwui_hud_field_frac(NULL,field);
    int comparing = srwui_compare;
    srwui_focus = srwui_focus_of_field(field);
    srwui_adjust(delta);
    if (comparing != srwui_compare || before != srwui_hud_field_frac(NULL,field))
        srwui_hud_value_changed(NULL);
}
static void srwui_hud_reset(void *ctx) {
    (void)ctx;
    srwui_compare=0;
    srwui_fx_edited=1;
    srwui_fx=0;
    srwui_crop=SRW_CROP_ORIGINAL;
    memset(srwui_tune, 0, sizeof srwui_tune);
    srwui_strength = 100;
    srwui_hud_value_changed(NULL);
}
static const char *srwui_hud_menu_label(void *ctx, int group) {
    (void)ctx; (void)group;
    return "MENU 返回";
}
static const char *srwui_hud_ok_label(void *ctx, int group) {
    (void)ctx;
    return group ? "OK 确认" : srwui_compare ? "OK 效果" : "OK 另存";
}
static const char *srwui_hud_fn_label(void *ctx, int group, int can) {
    (void)ctx; (void)can;
    return group ? "" : "Fn 微调";
}
static struct lut_hud_host srwui_hud_host = {
    NULL, 10+TEX_FIELDS, 4, 5, 4, 0, 52.0f, 48.0f, "OK 完成", "OK 完成",
    lut_hud_theme_live, srwui_hud_y_base_cb, srwui_hud_view_height_cb,
    srwui_hud_build_cards, srwui_hud_selected, srwui_hud_card_name,
    srwui_hud_card_full, srwui_hud_card_brand, srwui_hud_card_favorite,
    srwui_hud_card_origin, srwui_hud_group_count_cb, srwui_hud_group_at,
    srwui_hud_group_label, srwui_hud_current_group, srwui_hud_set_group,
    srwui_hud_in_group, srwui_hud_choose, srwui_hud_group_pick,
    srwui_hud_value_changed, srwui_hud_confirm, srwui_hud_drawer_confirm,
    srwui_hud_drawer_confirm, srwui_hud_close, NULL, srwui_hud_toolbar,
    NULL, NULL, srwui_hud_off_label, NULL, srwui_hud_can, srwui_hud_can,
    srwui_hud_field_get, srwui_hud_field_select, srwui_hud_field_supported,
    srwui_hud_field_label, srwui_hud_field_value_text, srwui_hud_field_frac,
    srwui_hud_field_set, srwui_hud_field_adjust, srwui_hud_reset,
    srwui_hud_menu_label, srwui_hud_ok_label, srwui_hud_fn_label};

static void srw_page_init(void) {
    srwui_deferred_jpeg[0] = 0;
    srwui_preview_count = 0;
    srwui_preview_total_ms = srwui_preview_max_ms = 0;
    srwui_notice[0] = 0;
    srwui_catalog_load();
    lut_carousel = NX_HUD_THEME_SLIM;
    lut_hud_enter();
    /* enter() does not reset drawer/group state; a previous session in
     * this process must not reopen with a stale drawer or group grid. */
    lut_hud_drawer = 0;
    lut_hud_group_menu = 0;
    lut_hud_group_cursor = -1;
    srw_hud_active = 0;
    /* Read-only brand/favourite/group data from the same card directory
     * the shooting catalogue uses; playback never writes any of it. */
    memset(srwui_brand, 0, sizeof srwui_brand);
    memset(srwui_favorite, 0, sizeof srwui_favorite);
    lut_load_custom_groups(srwui_data_root(), srwui_catalog, srwui_catalog_count);
    for (int i = 0; i < srwui_catalog_count; i++) {
        srwui_brand[i] = srwui_detect_brand(i);
        for (int g = 0; g < lut_custom_group_count; ++g)
            if (lut_custom_group_mask[i+1] & (1u << g)) {
                srwui_brand[i] = NX_LUT_CUSTOM_GROUP_BASE + g;
                break;
            }
    }
    {
        static char fav_body[NX_FAVORITES_BODY_MAX];
        if (nx_favorites_read_root(srwui_data_root(), fav_body, sizeof fav_body)) {
            char key[NX_FAVORITES_KEY_MAX];
            for (char *cursor = fav_body; *cursor;) {
                size_t key_length = strcspn(cursor, "\n");
                snprintf(key, sizeof key, "%.*s", (int)key_length, cursor);
                cursor += key_length;
                cursor += *cursor ? 1 : 0;
                for (int i = 0; i < srwui_catalog_count; i++)
                    if (!strcmp(key, srwui_catalog[i].key)) { srwui_favorite[i + 1] = 1; break; }
            }
        }
    }
    srwui_group_count = 0;
    srwui_groups[srwui_group_count++] = 0;
    { int any_fav = 0;
      for (int card = 1; card <= srwui_catalog_count; card++)
          if (srwui_favorite[card]) { any_fav = 1; break; }
      if (any_fav) srwui_groups[srwui_group_count++] = 1;
      for (int g = 2; g < NX_LUT_CUSTOM_GROUP_BASE + lut_custom_group_count; g++) {
          srwui_group = g;
          for (int i = 0; i < srwui_catalog_count; i++)
              if (srwui_hud_in_group(NULL,i+1)) { srwui_groups[srwui_group_count++] = g; break; }
      } }
    srwui_group = 0;
    srwui_file_sel = 0;
    srwui_jpeg=0;
    if (!srwui_scan()) { srwui_jpeg=1; srwui_scan(); }
    int applied = srwui_preselect_from_playback();
    srwui_phase = SRWUI_PICK;
    srwui_decode_stage = 0;
    srwui_focus = SRWUI_FOCUS_LUT;
    /* Direct entry (playback Fn hold) decodes only a unique stable
     * match; anything else stays on the list for a manual choice. */
    if (srw_direct && applied == 1) srwui_begin_decode(NULL);
    dirty = 1;
}

static void srw_exit_page(void) {
    if (srwui_decode_stage == 3) {
        srwui_decode_cancel();
        return;
    }
    if (srwui_phase == SRWUI_EXPORTING) {
        srwui_cancel_export();
        return;
    }
    srwui_release_cache();
    srwui_collect_free();
    srwui_phase = SRWUI_PICK;
    srwui_decode_stage = 0;
    if (load_menu("gui_mfw.NX300M")) {
        mfw_preview = 0;
        mfw_selected = 0;
        mfw_focus_action("srw");
        mfw_status_message("");
    }
    dirty = 1;
}

/* Direct entry has no parent menu: closing the panel hands the camera
 * straight back to the stock playback it was opened from. Workers are
 * already settled by the srw_back branches above (decode/export cancel
 * first) and srw_tick reaps any straggler before the loop breaks. */
static void srw_exit_to_stock(void) {
    srwui_release_cache();
    srwui_collect_free();
    srwui_phase = SRWUI_PICK;
    srwui_decode_stage = 0;
    queue.close_requested = 1;
    dirty = 1;
}

static void srwui_choose_source(int jpeg) {
    srwui_jpeg=jpeg;
    srwui_file_sel=0;
    srwui_phase=SRWUI_PICK;
    srwui_notice[0]=0;
    srwui_scan();
    dirty=1;
}

static void srwui_show_saved(void) {
    srwui_release_cache();
    if (!srwui_jpeg || srwui_file_sel >= srwui_file_count ||
        strcmp(srwui_collect[srwui_file_sel].path, srwui_dst_path)) {
        srwui_collect_free();
        srwui_file_count = srwui_file_total = srwui_file_sel = 0;
        srwui_jpeg = 1;
        strcpy(srwui_deferred_jpeg, srwui_dst_path);
    }
    srwui_begin_decode(srwui_dst_path);
}

static void srw_back(void) {
    if (srwui_decode_stage == 3) {
        srwui_decode_cancel();
        return;
    }
    if (srwui_decode_stage == 1 || srwui_decode_stage == 2) {
        srwui_decode_stage = 0;
        srwui_release_cache();
        srwui_return_to_picker();
        srwui_noticef("已返回选片");
        dirty = 1;
        return;
    }
    if (srwui_phase == SRWUI_EXPORTING) {
        srwui_cancel_export();
        return;
    }
    if (srwui_want_confirm) {
        srwui_want_confirm=0;
        dirty=1;
        return;
    }
    if (srwui_phase == SRWUI_CONFIRM || srwui_phase == SRWUI_DISCARD) {
        srwui_phase = SRWUI_DEVELOP;
        srwui_notice[0] = 0;
        srwui_wake_hud = 1;
        dirty = 1;
        return;
    }
    if (srwui_phase == SRWUI_DONE || srwui_phase == SRWUI_DEVELOP) {
        if (srwui_phase==SRWUI_DEVELOP && srwui_unsaved()) {
            srwui_phase=SRWUI_DISCARD;
            srwui_dialog_at=0;
            srwui_hold_due=srwui_gesture=0;
            dirty=1;
            return;
        }
        /* Drawer/group MENU is handled in srw_key before reaching here;
         * this path is the strip-level return. */
        if (srw_direct) {
            srw_exit_to_stock();
            return;
        }
        if (srwui_phase == SRWUI_DEVELOP)
            srwui_noticef("已返回选片");
        srwui_release_cache();
        srwui_return_to_picker();
        srwui_decode_stage = 0;
        dirty = 1;
        return;
    }
    /* File list: the menu path returns to the home menu, the direct
     * path (including a decode cancelled back to the list) leaves. */
    if (srw_direct) srw_exit_to_stock();
    else srw_exit_page();
}

static void srw_activate(void) {
    if (srwui_phase == SRWUI_PICK) {
        srwui_begin_decode(NULL);
        return;
    }
    if (srwui_phase == SRWUI_DEVELOP) {
        /* Mid-decode OK is inert; only back (cancel) acts. Drawer OK
         * returns to the carousel through the shared toggle; strip OK
         * requests the bake (immersive wake happens in the input loop,
         * exactly as the shooting HUD wakes before its key map runs). */
        if (srwui_decode_stage) return;
        if (lut_hud_drawer) {
            lut_hud_toggle_drawer();
            return;
        }
        srwui_request_bake();
        return;
    }
    if (srwui_phase == SRWUI_CONFIRM) {
        if (srwui_render_pending || srwui_frame_busy || !srwui_dialog_at ||
            now_ms()-srwui_dialog_at<280) return;
        srwui_start_export();
        return;
    }
    if (srwui_phase == SRWUI_DISCARD) {
        if (!srwui_dialog_at || now_ms()-srwui_dialog_at<280) return;
        srwui_phase=SRWUI_DONE;
        srw_back();
        return;
    }
    if (srwui_phase == SRWUI_DONE) {
        srwui_phase = SRWUI_DEVELOP;
        srwui_notice[0] = 0;
        srwui_wake_hud = 1;
        dirty = 1;
    }
}

/* Wheel funnel (also the mfw_step entry from nxui.c). Develop wheel
 * routes exactly like the shooting HUD key map through the shared
 * components: drawer adjusts the field, group menu moves its cursor,
 * the strip steps cards. Arrows arrive here never (srw_key owns them). */
static void srwui_step_inner(int delta, int wheel) {
    if (srwui_want_confirm || srwui_phase == SRWUI_EXPORTING || srwui_phase == SRWUI_CONFIRM ||
        srwui_phase == SRWUI_DONE || srwui_decode_stage)
        return;
    if (srwui_phase == SRWUI_PICK) {
        if (!srwui_file_count) return;
        if (delta == 7 || delta == -7) {
            srwui_file_sel += delta;
            if (srwui_file_sel < 0) srwui_file_sel = 0;
            if (srwui_file_sel >= srwui_file_count) srwui_file_sel = srwui_file_count - 1;
        } else {
            srwui_file_sel = (srwui_file_sel + delta + srwui_file_count) % srwui_file_count;
        }
        dirty = 1;
        return;
    }
    if (srwui_phase != SRWUI_DEVELOP || !wheel) return;
    if (lut_hud_drawer) {
        srwui_hud_field_adjust(NULL, srwui_field_of_focus(), delta);
        return;
    }
    if (lut_hud_group_menu) {
        int ng = srwui_group_count;
        if (ng > 0) {
            if (lut_hud_group_cursor < 0 || lut_hud_group_cursor >= ng)
                lut_hud_group_cursor = 0;
            lut_hud_group_cursor = (lut_hud_group_cursor + delta + ng) % ng;
            dirty = 1;
        }
        return;
    }
    lut_hud_step(delta);
}

static void srw_step(int delta, int wheel) {
    if (srwui_phase != SRWUI_DEVELOP) { srwui_step_inner(delta, wheel); return; }
    lut_hud_host_cur = &srwui_hud_host;
    srwui_step_inner(delta, wheel);
    lut_hud_host_cur = NULL;
}

/* Arrows traverse tabs in display order, skipping unavailable controls. */
static void srwui_hud_walk_field(int delta) {
    int i=develop_index(srwui_field_of_focus());
    const int n=sizeof develop_fields/sizeof develop_fields[0];
    for(int step=0;step<n;step++){
        i=(i+delta+n)%n;
        if(!srwui_hud_field_supported(NULL,develop_fields[i]))continue;
        srwui_hud_field_select(NULL,develop_fields[i]);
        dirty=1;
        break;
    }
}

/* Group-menu cursor step, mirroring the shooting HUD map. */
static void srwui_hud_group_cursor_key(int left, int right, int up, int down) {
    int ng = srwui_group_count;
    if (ng <= 0) return;
    int pos = 0;
    for (int i = 0; i < ng; i++)
        if (srwui_groups[i] == srwui_group) { pos = i; break; }
    if (lut_hud_group_cursor < 0 || lut_hud_group_cursor >= ng)
        lut_hud_group_cursor = pos;
    int cursor = lut_hud_group_cursor;
    if (left) cursor = (cursor - 1 + ng) % ng;
    if (right) cursor = (cursor + 1) % ng;
    if (up) cursor = (cursor - 4 + ng * 4) % ng;
    if (down) cursor = (cursor + 4) % ng;
    lut_hud_group_cursor = cursor;
}

/* Playback key map over the shared HUD components, mirroring the
 * shooting HUD map (▲ opens the group menu, ▼ steps the group, Fn
 * toggles the tune drawer, ◄►/wheel step cards or drawer values,
 * MENU closes group menu/drawer first) with playback terminals:
 * strip OK requests the bake confirm, strip MENU returns. KP_Delete
 * is deliberately NOT an OK alias here (that alias is shooting-only).
 * The wrapper installs the SRW host for the component calls. */
/* Touch starts in the photo or card strip. Never deliver a swipe's
 * release as a new tap on whichever card happens to be underneath. */
static void srwui_touch(XButtonEvent *e,int down) {
    if (down) {
        srwui_gesture=0;
        srwui_hold_due=0;
        if (srwui_phase==SRWUI_CONFIRM || srwui_phase==SRWUI_DISCARD) {
            if (!srwui_dialog_ready(e->serial)) srwui_gesture=-1;
        } else if (srwui_phase==SRWUI_DEVELOP && !srwui_decode_stage) {
            if (srwui_want_confirm) srwui_gesture=-1;
            else if (!lut_hud_group_menu && !lut_hud_drawer && !lut_hud_peek) {
                srwui_touch_x=e->x; srwui_touch_y=e->y;
                srwui_gesture=1;
                if (e->y<320) srwui_hold_due=now_ms()+420;
            }
        }
    } else {
        int dx=e->x-srwui_touch_x,dy=e->y-srwui_touch_y;
        if (srwui_gesture==3) {
            srwui_compare=srwui_prior_compare;
            srwui_render_pending=dirty=1;
        } else if ((srwui_gesture==1 || srwui_gesture==2) && abs(dx)>=32 && abs(dx)>abs(dy)) {
            srw_step(dx<0?1:-1,1);
            srwui_gesture=2;
        }
        if (srwui_gesture!=0 && srwui_gesture!=1) e->x=e->y=-10000;
        srwui_hold_due=srwui_gesture=0;
    }
}
static int srwui_key_inner(KeySym key) {
    int up = key == XK_Up || key == XK_KP_Up;
    int down = key == XK_Down || key == XK_KP_Down;
    int left = key == XK_Left || key == XK_KP_Left;
    int right = key == XK_Right || key == XK_KP_Right;
    int ok = key == XK_Return || key == XK_KP_Enter;
    int fn = key == XF86XK_HomePage;
    int scroll = key == XF86XK_ScrollUp || key == XF86XK_ScrollDown;
    if (key == XK_Escape || key == XK_Menu) {
        if (srwui_phase == SRWUI_DEVELOP && lut_hud_group_menu) {
            lut_hud_group_menu = 0;
            lut_hud_group_cursor = -1;
            resize_panel();
            dirty = 1;
            return 1;
        }
        if (srwui_phase == SRWUI_DEVELOP && lut_hud_drawer) {
            lut_hud_toggle_drawer();
            return 1;
        }
        srw_back();
        return 1;
    }
    if (srwui_phase == SRWUI_EXPORTING || srwui_want_confirm)
        return (up || down || left || right || ok || scroll || fn) ? 1 : 0;
    if (scroll) {
        srw_step(key == XF86XK_ScrollUp ? 1 : -1, 1);
        return 1;
    }
    if (srwui_phase == SRWUI_PICK) {
        if (fn) { srwui_choose_source(!srwui_jpeg); return 1; }
        if (left || right) {
            srw_step(right ? 7 : -7, 0);
            return 1;
        }
        if (up || down) {
            srw_step(down ? 1 : -1, 0);
            return 1;
        }
        if (ok) {
            srw_activate();
            return 1;
        }
        return (left || right || fn) ? 1 : 0;
    }
    if (srwui_phase == SRWUI_DEVELOP) {
        if (srwui_decode_stage)
            return (up || down || left || right || ok || fn) ? 1 : 0;
        if (fn) {
            if (lut_hud_peek) lut_hud_toggle_peek();
            else {
                lut_hud_group_menu = 0;
                lut_hud_toggle_drawer();
            }
            return 1;
        }
        if (lut_hud_drawer) {
            if (up || down) {
                srwui_hud_walk_field(down ? 1 : -1);
                return 1;
            }
            if (left || right) {
                srwui_hud_field_adjust(NULL, srwui_field_of_focus(),
                                       right ? 1 : -1);
                return 1;
            }
            if (ok) {
                lut_hud_toggle_drawer();
                return 1;
            }
            return 0;
        }
        if (lut_hud_group_menu) {
            if (left || right || up || down) {
                srwui_hud_group_cursor_key(left, right, up, down);
                dirty = 1;
                return 1;
            }
            if (ok) {
                int ng = srwui_group_count;
                if (ng > 0 && lut_hud_group_cursor >= 0 &&
                    lut_hud_group_cursor < ng) {
                    int pos = 0;
                    for (int i = 0; i < ng; i++)
                        if (srwui_groups[i] == srwui_group) { pos = i; break; }
                    int group = srwui_groups[lut_hud_group_cursor];
                    lut_hud_group_pick(group,
                                       lut_hud_group_cursor < pos ? -1 : 1);
                }
                lut_hud_group_menu = 0;
                lut_hud_group_cursor = -1;
                resize_panel();
                dirty = 1;
                return 1;
            }
            return 0;
        }
        if (up) {
            lut_hud_group_menu = 1;
            lut_hud_drawer = 0;
            lut_hud_group_cursor = -1;
            resize_panel();
            dirty = 1;
            return 1;
        }
        if (down) {
            lut_hud_group(1);
            return 1;
        }
        if (left || right) {
            lut_hud_step(right ? 1 : -1);
            return 1;
        }
        if (ok) {
            srw_activate();
            return 1;
        }
        return 0;
    }
    if (srwui_phase == SRWUI_CONFIRM || srwui_phase == SRWUI_DISCARD) {
        if (ok) {
            srw_activate();
            return 1;
        }
        return (up || down || left || right || fn) ? 1 : 0;
    }
    if (srwui_phase == SRWUI_DONE) {
        if (fn) { srwui_show_saved(); return 1; }
        if (ok) {
            srw_activate();
            return 1;
        }
        return (up || down || left || right || fn) ? 1 : 0;
    }
    return 0;
}

static int srw_key(KeySym key) {
    int develop = srwui_phase == SRWUI_DEVELOP;
    if (develop) lut_hud_host_cur = &srwui_hud_host;
    int handled = srwui_key_inner(key);
    if (develop) lut_hud_host_cur = NULL;
    return handled;
}

/* ------------------------------------------------------------------ */
/* Drawing: 800x480 black canvas, the whole photo centred, and only a
 * floating film carousel over it. The preview pixels are still rendered
 * at 360x240 from the cached linear frame and scaled by the rasterizer,
 * so a wheel step never redevelops a full-screen image. Colours follow
 * the shooting HUD carousel (ink cards) with a restrained warm-gold
 * focus in place of the HUD cyan. */
/* ------------------------------------------------------------------ */

static struct nk_rect srwui_screen_rect(float x, float y, float w, float h) {
    return nk_layout_space_rect_to_screen(ctx, nk_rect(x, y, w, h));
}

/* One tap released inside a logical rect, press started inside too. */
static int srwui_tap_released_in(float x, float y, float w, float h) {
    struct nk_rect r = srwui_screen_rect(x, y, w, h);
    return nk_input_is_mouse_released(&ctx->input, NK_BUTTON_LEFT) &&
           nk_input_is_mouse_hovering_rect(&ctx->input, r) &&
           nk_input_has_mouse_click_down_in_rect(&ctx->input, NK_BUTTON_LEFT, r, nk_false);
}

static float srwui_text_fitted(char *buf, size_t size, const char *text,
                               int budget, const struct nk_user_font *font) {
    snprintf(buf, size, "%s", text);
    lut_label_fit(buf, size, budget, font);
    return lut_text_width(font, buf, (int)strlen(buf));
}

/* Centred one-line text in a logical box (vertically centred). */
static void srwui_text_centered(struct nk_command_buffer *canvas,
                                float x, float y, float w, float h,
                                const char *text,
                                const struct nk_user_font *font,
                                struct nk_color color) {
    char buf[256];
    float tw = srwui_text_fitted(buf, sizeof buf, text, (int)w, font);
    struct nk_rect r = srwui_screen_rect(x + (w - tw) * 0.5f,
                                         y + (h - font->height) * 0.5f,
                                         tw + 1, font->height);
    feature_draw_text(canvas, r, buf, font, color, 0);
}

/* Key hints as spaced chunks around a centre, never one long sentence. */
static void srwui_hint_chunks(struct nk_command_buffer *canvas, float center_x,
                              float y, const char *const *items, int count,
                              const struct nk_user_font *font,
                              struct nk_color color) {
    float widths[4];
    float total = 0;
    int n = count < 4 ? count : 4;
    for (int i = 0; i < n; i++) {
        widths[i] = lut_text_width(font, items[i], (int)strlen(items[i]));
        total += widths[i] + (i ? 16.0f : 0.0f);
    }
    float x = center_x - total * 0.5f;
    for (int i = 0; i < n; i++) {
        struct nk_rect r = srwui_screen_rect(x, y, widths[i] + 1, font->height);
        feature_draw_text(canvas, r, items[i], font, color, 0);
        x += widths[i] + 16.0f;
    }
}

static void srwui_card(struct nk_command_buffer *canvas, float x, float y,
                       float w, float h, float rounding,
                       struct nk_color fill, struct nk_color stroke) {
    struct nk_rect r = srwui_screen_rect(x, y, w, h);
    nk_fill_rect(canvas, r, rounding, fill);
    if (stroke.a) nk_stroke_rect(canvas, r, rounding, 1, stroke);
}

/* Transient notice (or decode progress) chip at the top centre. */
static void srwui_draw_notice_chip(struct nk_command_buffer *canvas,
                                   const struct nk_user_font *small,
                                   const char *text) {
    if (!text || !*text) return;
    char buf[256];
    float tw = srwui_text_fitted(buf, sizeof buf, text, 640, small) + 28.0f;
    float x = (800.0f - tw) * 0.5f;
    srwui_card(canvas, x, 8, tw, 28, 10, nk_rgba(15, 14, 12, 215),
               nk_rgba(255, 255, 255, 30));
    srwui_text_centered(canvas, x, 8, tw, 28, buf, small, nk_rgb(234, 228, 215));
}

/* Invisible-button pill used by the dialogs and the file list. */
static int srwui_pill_button(struct nk_command_buffer *canvas, float x, float y,
                             float w, float h, const char *label,
                             const struct nk_user_font *font,
                             struct nk_color fill, struct nk_color stroke,
                             struct nk_color ink) {
    struct nk_style_button saved = ctx->style.button;
    ctx->style.button.normal = nk_style_item_color(nk_rgba(0, 0, 0, 0));
    ctx->style.button.hover = nk_style_item_color(nk_rgba(0, 0, 0, 0));
    ctx->style.button.active = nk_style_item_color(nk_rgba(0, 0, 0, 0));
    ctx->style.button.border = 0;
    lut_place(x, y, w, h);
    int hit = nk_button_label(ctx, "");
    ctx->style.button = saved;
    srwui_card(canvas, x, y, w, h, 10, fill, stroke);
    srwui_text_centered(canvas, x, y, w, h, label, font, ink);
    return hit;
}

static int srwui_row_hit(struct nk_command_buffer *canvas, float x, float y,
                         float w, float h, int focused, const char *label,
                         const char *value, const struct nk_user_font *font,
                         const struct nk_user_font *small) {
    lut_place(x, y, w, h);
    struct nk_rect bounds = nk_widget_bounds(ctx);
    int hit = nk_button_label(ctx, "");
    nk_fill_rect(canvas, bounds, 7,
                 focused ? nk_rgba(52, 42, 26, 255) : nk_rgba(22, 24, 28, 255));
    if (focused) {
        nk_stroke_rect(canvas, bounds, 7, 1, nk_rgba(225, 181, 100, 140));
        nk_fill_rect(canvas, nk_rect(bounds.x + 2, bounds.y + 8, 4, bounds.h - 16),
                     2, nk_rgb(225, 181, 100));
    } else {
        nk_stroke_rect(canvas, bounds, 7, 1, nk_rgba(255, 255, 255, 14));
    }
    float badge_w = 0;
    if (value && *value) {
        badge_w = lut_text_width(small, value, (int)strlen(value)) + 20.0f;
        if (badge_w > 140.0f) badge_w = 140.0f;
        struct nk_rect badge = nk_rect(bounds.x + bounds.w - badge_w - 14.0f,
                                       bounds.y + (bounds.h - 24.0f) * 0.5f,
                                       badge_w, 24.0f);
        nk_fill_rect(canvas, badge, 5,
                     focused ? nk_rgba(225, 181, 100, 36) : nk_rgba(255, 255, 255, 14));
        feature_draw_text(canvas,
                          nk_rect(badge.x + 6, badge.y + (badge.h - small->height) * 0.5f,
                                  badge.w - 12, small->height),
                          value, small,
                          focused ? nk_rgb(245, 212, 140) : nk_rgb(168, 166, 158), 1);
    }
    struct nk_rect title = nk_rect(bounds.x + 16,
        bounds.y + (bounds.h - font->height) * 0.5f,
        bounds.w - 36 - (badge_w > 0 ? badge_w + 14.0f : 0),
        font->height);
    feature_draw_text(canvas, title, label, font,
                      focused ? nk_rgb(250, 246, 238) : nk_rgb(224, 222, 216), 0);
    return hit;
}

static void srwui_chip(struct nk_command_buffer *canvas, float x, float y,
                       float h, const char *text,
                       const struct nk_user_font *font,
                       struct nk_color fill, struct nk_color stroke,
                       struct nk_color ink, float max_w, float *out_w) {
    char buf[192];
    float tw = srwui_text_fitted(buf, sizeof buf, text, (int)(max_w - 24.0f), font);
    float cw = tw + 24.0f;
    if (cw > max_w) cw = max_w;
    srwui_card(canvas, x, y, cw, h, h * 0.28f, fill, stroke);
    srwui_text_centered(canvas, x, y, cw, h, buf, font, ink);
    if (out_w) *out_w = cw;
}

static void srwui_draw_pick(const struct nk_user_font *font,
                            const struct nk_user_font *small) {
    struct nk_command_buffer *canvas = nk_window_get_canvas(ctx);
    nk_fill_rect(canvas, srwui_screen_rect(0, 0, 800, 480), 0, nk_rgb(11, 12, 14));
    /* Top bar: unified segmented source toggle + compact position chip. */
    srwui_card(canvas, 16, 8, 286, 42, 10, nk_rgb(22, 24, 28),
               nk_rgba(255, 255, 255, 22));
    for (int tab = 0; tab < 2; tab++) {
        int active = srwui_jpeg == tab;
        if (srwui_pill_button(canvas, 19 + tab * 141, 11, 139, 36,
                tab ? "JPEG 叠色" : "RAW 显影", small,
                active ? nk_rgb(225, 181, 100) : nk_rgba(0, 0, 0, 0),
                nk_rgba(0, 0, 0, 0),
                active ? nk_rgb(18, 16, 12) : nk_rgb(196, 194, 188)) && !active) {
            srwui_choose_source(tab);
            return;
        }
    }
    if (srwui_notice[0]) {
        srwui_text_centered(canvas, 314, 8, 356, 42, srwui_notice, small,
                            nk_rgb(245, 200, 130));
    }
    if (srwui_file_count) {
        char pos[32];
        snprintf(pos, sizeof pos, "%d / %d", srwui_file_sel + 1, srwui_file_count);
        srwui_card(canvas, 682, 11, 102, 36, 9, nk_rgb(22, 24, 28),
                   nk_rgba(255, 255, 255, 22));
        srwui_text_centered(canvas, 682, 11, 102, 36, pos, small,
                            nk_rgb(230, 226, 218));
    }
    const int visible = 7;
    int first = srwui_file_sel - visible / 2;
    if (first < 0) first = 0;
    if (first > srwui_file_count - visible)
        first = srwui_file_count > visible ? srwui_file_count - visible : 0;
    if (!srwui_file_count) {
        srwui_card(canvas, 180, 178, 440, 104, 12, nk_rgb(20, 22, 26),
                   nk_rgba(255, 255, 255, 20));
        srwui_text_centered(canvas, 196, 206, 408, 48,
                            srwui_jpeg ? "没有 JPEG 照片" : "没有 RAW 原片",
                            font, nk_rgb(176, 174, 166));
    }
    for (int row = 0; row < visible && first + row < srwui_file_count; row++) {
        int index = first + row;
        char value[48], label[128];
        const char *relative = srwui_display_name(srwui_collect[index].path);
        const char *leaf = strrchr(relative, '/');
        const char *file = leaf ? leaf + 1 : relative;
        srwui_text_fitted(label, sizeof label, file, 540, font);
        if (leaf)
            snprintf(value, sizeof value, "%.*s",
                     (int)(leaf - relative) > 16 ? 16 : (int)(leaf - relative),
                     relative);
        else
            snprintf(value, sizeof value, "DCIM");
        if (srwui_row_hit(canvas, 16, 58 + row * 50, (float)width - 32, 46,
                          index == srwui_file_sel, label, value, font, small)) {
            srwui_file_sel = index;
            srw_activate();
            return;
        }
    }
    /* Bottom action dock: clear hierarchy, every hit target >= 44 px. */
    nk_fill_rect(canvas, srwui_screen_rect(0, 414, 800, 1), 0,
                 nk_rgba(255, 255, 255, 18));
    if (srwui_pill_button(canvas, 16, 422, 134, 48, "MENU 返回", small,
                          nk_rgb(26, 28, 33), nk_rgba(255, 255, 255, 30),
                          nk_rgb(228, 226, 218)))
        srwui_pending_action = -1;
    if (srwui_pill_button(canvas, 160, 422, 128, 48, "Fn 切换", small,
                          nk_rgb(26, 28, 33), nk_rgba(255, 255, 255, 30),
                          nk_rgb(228, 226, 218))) {
        srwui_choose_source(!srwui_jpeg);
        return;
    }
    if (srwui_file_count > visible) {
        for (int page = 0; page < 2; page++) {
            int enabled = page ? srwui_file_sel + 1 < srwui_file_count
                               : srwui_file_sel > 0;
            if (srwui_pill_button(canvas, 458 + page * 80, 422, 72, 48,
                    page ? "下一页" : "上一页", small,
                    nk_rgb(26, 28, 33), nk_rgba(255, 255, 255, 26),
                    enabled ? nk_rgb(232, 228, 218) : nk_rgb(96, 98, 102)) &&
                enabled)
                srw_step(page ? visible : -visible, 0);
        }
    }
    if (srwui_file_count) {
        if (srwui_pill_button(canvas, 622, 422, 162, 48, "OK 打开", small,
                              nk_rgb(225, 181, 100), nk_rgb(225, 181, 100),
                              nk_rgb(18, 16, 12)))
            srw_activate();
    }
}

/* Persistent preview descriptor: nk_image stores this pointer in the
 * command buffer and the rasterizer dereferences it at render time
 * (nxui_ximage.h NK_COMMAND_IMAGE), long after this draw call returns.
 * A stack-local descriptor dangles. The pixel buffer is a static array
 * (program lifetime, never realloc'd) and revision tracks renders. */
static struct nx_cpu_image srwui_preview_image = {
    SRWUI_PREVIEW_W, SRWUI_PREVIEW_H, srwui_preview_pixels, 0};

/* Display geometry: fit the cache into a 720x480 box centred on the
 * canvas. The 360x240 preview buffer is placed so its photo sub-rect
 * lands exactly there; only the small buffer is ever redeveloped. */
static void srwui_photo_geometry(float *buf_x, float *buf_y, float *buf_w,
                                 float *buf_h, float *disp_x, float *disp_y,
                                 float *disp_w, float *disp_h) {
    *buf_x = 40; *buf_y = 0; *buf_w = 720; *buf_h = 480;
    *disp_x = 40; *disp_y = 0; *disp_w = 720; *disp_h = 480;
    if (!srwui_cache.width || !srwui_cache.height || !srwui_preview_dw) return;
    uint32_t cw = srwui_cache.width, ch = srwui_cache.height;
    uint32_t dw, dh;
    if ((uint64_t)cw * 480u > (uint64_t)ch * 720u) {
        dw = 720; dh = (uint32_t)((uint64_t)ch * 720u / cw);
    } else {
        dh = 480; dw = (uint32_t)((uint64_t)cw * 480u / ch);
    }
    if (!dw) dw = 1;
    if (!dh) dh = 1;
    *disp_w = (float)dw; *disp_h = (float)dh;
    *disp_x = (800.0f - *disp_w) * 0.5f;
    *disp_y = (480.0f - *disp_h) * 0.5f;
    float scale = *disp_w / (float)srwui_preview_dw;
    *buf_w = (float)SRWUI_PREVIEW_W * scale;
    *buf_h = (float)SRWUI_PREVIEW_H * scale;
    *buf_x = *disp_x - (float)srwui_preview_ox * scale;
    *buf_y = *disp_y - (float)srwui_preview_oy * scale;
}

static void srwui_draw_develop(const struct nk_user_font *font,
                               const struct nk_user_font *small) {
    struct nk_command_buffer *canvas = nk_window_get_canvas(ctx);
    float buf_x, buf_y, buf_w, buf_h, disp_x, disp_y, disp_w, disp_h;
    srwui_photo_geometry(&buf_x, &buf_y, &buf_w, &buf_h,
                         &disp_x, &disp_y, &disp_w, &disp_h);
    /* Playback-only touch kept beside the shared component: a tap on the
     * photo above the HUD strip enters the component's immersive clean
     * view (waking is the input loop's, exactly like liveview). Card and
     * drawer touches are the component's own lanes/widgets. */
    if (!srwui_decode_stage && srwui_cache.linear_rgb16 &&
        !lut_hud_immersive && !lut_hud_drawer && !lut_hud_group_menu &&
        !lut_hud_peek) {
        float strip_top = 480.0f - (float)srwui_hud_view_height_cb(NULL);
        float tap_h = strip_top - disp_y;
        if (tap_h > 0 &&
            srwui_tap_released_in(disp_x, disp_y, disp_w, tap_h)) {
            lut_hud_immersive = 1;
            lut_hud_animate(&lut_hud_visibility, 0, now_ms(), 180);
            lut_hud_animate(&lut_hud_badge, 0, now_ms(), 0);
            dirty = 1;
        }
    }
    /* Photo (or the empty decode box). */
    lut_place(buf_x, buf_y, buf_w, buf_h);
    if (srwui_cache.linear_rgb16 && !srwui_decode_stage) {
        srwui_preview_image.w = SRWUI_PREVIEW_W;
        srwui_preview_image.h = SRWUI_PREVIEW_H;
        srwui_preview_image.pixels = srwui_preview_pixels;
        srwui_preview_image.revision = srwui_render_seq;
        nk_image(ctx, nk_image_ptr(&srwui_preview_image));
    } else {
        nk_fill_rect(canvas, srwui_screen_rect(disp_x, disp_y, disp_w, disp_h),
                     0, nk_rgb(10, 10, 10));
    }
    /* Crop frame: fine gold border + crisp L-shaped corner ticks. */
    {
        uint32_t cpx, cpy, cpw, cph;
        if (!srwui_decode_stage && srwui_cache.linear_rgb16 &&
            srwui_preview_dw &&
            !lut_hud_immersive && srwui_crop_preview_rect(&cpx, &cpy, &cpw, &cph)) {
            float scale = buf_w / (float)SRWUI_PREVIEW_W;
            struct nk_rect rect = srwui_screen_rect(
                buf_x + (float)cpx * scale, buf_y + (float)cpy * scale,
                (float)cpw * scale, (float)cph * scale);
            struct nk_color gold = nk_rgb(225, 181, 100);
            nk_stroke_rect(canvas, rect, 0, 1, nk_rgba(225, 181, 100, 175));
            float tick = 14.0f;
            if (tick > rect.w * 0.25f) tick = rect.w * 0.25f;
            if (tick > rect.h * 0.25f) tick = rect.h * 0.25f;
            nk_fill_rect(canvas, nk_rect(rect.x, rect.y, tick, 3), 0, gold);
            nk_fill_rect(canvas, nk_rect(rect.x, rect.y, 3, tick), 0, gold);
            nk_fill_rect(canvas, nk_rect(rect.x + rect.w - tick, rect.y, tick, 3), 0, gold);
            nk_fill_rect(canvas, nk_rect(rect.x + rect.w - 3, rect.y, 3, tick), 0, gold);
            nk_fill_rect(canvas, nk_rect(rect.x, rect.y + rect.h - 3, tick, 3), 0, gold);
            nk_fill_rect(canvas, nk_rect(rect.x, rect.y + rect.h - tick, 3, tick), 0, gold);
            nk_fill_rect(canvas, nk_rect(rect.x + rect.w - tick, rect.y + rect.h - 3, tick, 3), 0, gold);
            nk_fill_rect(canvas, nk_rect(rect.x + rect.w - 3, rect.y + rect.h - tick, 3, tick), 0, gold);
        }
    }
    if (srwui_decode_stage) {
        unsigned pct = srwui_decode_stage == 3 ? srwui_percent(srwui_decode_calls, srwui_eff_h) : 0;
        int cancelling = srwui_decode_stage == 3 && srwui_decode_cancel_at;
        char progress[64];
        if (srwui_jpeg) snprintf(progress, sizeof progress, "读取 JPEG");
        else snprintf(progress, sizeof progress, "解码 RAW  %u%%", pct);
        srwui_card(canvas, 152, 128, 496, 224, 14, nk_rgba(18, 20, 24, 246),
                   nk_rgba(255, 255, 255, 26));
        srwui_text_centered(canvas, 176, 148, 448, 38,
                            srwui_display_name(srwui_src_path),
                            font, nk_rgb(248, 244, 236));
        srwui_card(canvas, 200, 204, 400, 8, 4, nk_rgb(48, 52, 58), nk_rgba(0, 0, 0, 0));
        if (pct) srwui_card(canvas, 200, 204, pct * 4, 8, 4, nk_rgb(225, 181, 100), nk_rgba(0, 0, 0, 0));
        srwui_text_centered(canvas, 176, 222, 448, 30,
                            cancelling ? "正在取消" : progress,
                            small, nk_rgb(192, 188, 178));
        if (!cancelling && srwui_pill_button(canvas, 285, 276, 230, 52, "MENU 取消", font,
                     nk_rgb(30, 33, 38), nk_rgba(255, 255, 255, 36), nk_rgb(234, 230, 220)))
            srwui_pending_action = -1;
    } else if (!lut_hud_immersive && !srwui_want_confirm && srwui_notice[0] && srwui_notice_at && now_ms() - srwui_notice_at <= 4000) {
        srwui_draw_notice_chip(canvas, small, srwui_notice);
    }
    if (!srwui_decode_stage && !lut_hud_immersive && !srwui_want_confirm &&
        !srwui_compare && !lut_hud_drawer && !lut_hud_group_menu) {
        const char *leaf = strrchr(srwui_src_path, '/');
        char label[96];
        snprintf(label, sizeof label, "%s  %.32s", srwui_jpeg ? "JPEG" : "RAW",
                 leaf ? leaf + 1 : srwui_src_path);
        float chip_w = 0;
        srwui_chip(canvas, 16, 12, 32, label, small,
                   nk_rgba(16, 18, 22, 204), nk_rgba(255, 255, 255, 26),
                   nk_rgb(244, 240, 232), 340.0f, &chip_w);
    }
    if (!srwui_decode_stage && !lut_hud_immersive && !srwui_want_confirm && srwui_unsaved()) {
        srwui_chip(canvas, 694, 12, 30, "未保存", small,
                   nk_rgba(44, 34, 18, 214), nk_rgba(225, 181, 100, 140),
                   nk_rgb(248, 218, 152), 90.0f, NULL);
    }
    if (srwui_want_confirm)
        srwui_draw_notice_chip(canvas, small, "正在更新预览");
    if (srwui_compare && !srwui_decode_stage && srwui_cache.linear_rgb16 && !lut_hud_immersive) {
        srwui_chip(canvas, disp_x + 12, disp_y + 12, 28, "原图", small,
                   nk_rgba(20, 18, 14, 216), nk_rgba(225, 181, 100, 150),
                   nk_rgb(245, 208, 128), 80.0f, NULL);
    }
    /* The shared HUD strip/drawer is drawn by draw_lut_hud_carousel in
     * its own window right after this photo window (draw_srw_page). */
}

/* Centred ink dialog card shared by confirm / exporting / done. */
static void srwui_dialog_card(struct nk_command_buffer *canvas, float w, float h,
                              float *x_out, float *y_out) {
    float x = (800.0f - w) * 0.5f;
    float y = (480.0f - h) * 0.5f;
    srwui_card(canvas, x, y, w, h, 14, nk_rgba(18, 16, 12, 242),
               nk_rgba(216, 164, 66, 120));
    *x_out = x;
    *y_out = y;
}

/* Confirm keeps the already-rendered photo behind the dialog (no
 * redevelop, no black screen): the cached preview under a dim veil. */
static void srwui_draw_photo_bg(struct nk_command_buffer *canvas) {
    if (!srwui_cache.linear_rgb16 || srwui_decode_stage) return;
    float buf_x, buf_y, buf_w, buf_h, disp_x, disp_y, disp_w, disp_h;
    srwui_photo_geometry(&buf_x, &buf_y, &buf_w, &buf_h,
                         &disp_x, &disp_y, &disp_w, &disp_h);
    lut_place(buf_x, buf_y, buf_w, buf_h);
    srwui_preview_image.w = SRWUI_PREVIEW_W;
    srwui_preview_image.h = SRWUI_PREVIEW_H;
    srwui_preview_image.pixels = srwui_preview_pixels;
    srwui_preview_image.revision = srwui_render_seq;
    nk_image(ctx, nk_image_ptr(&srwui_preview_image));
    nk_fill_rect(canvas, srwui_screen_rect(0, 0, 800, 480), 0,
                 nk_rgba(0, 0, 0, 150));
}

static void srwui_draw_confirm(struct nk_command_buffer *canvas,
                               const struct nk_user_font *font,
                               const struct nk_user_font *small) {
    float x, y;
    srwui_draw_photo_bg(canvas);
    if (srwui_phase == SRWUI_DISCARD) {
        srwui_dialog_card(canvas, 540, 198, &x, &y);
        srwui_text_centered(canvas, x + 24, y + 28, 492, 42,
                            "放弃未保存的调整", font, nk_rgb(248, 244, 236));
        if (srwui_pill_button(canvas, x + 32, y + 108, 228, 56, "MENU 继续编辑", font,
             nk_rgba(225, 181, 100, 48), nk_rgb(225, 181, 100), nk_rgb(248, 222, 160)))
            srwui_pending_action = -1;
        if (srwui_pill_button(canvas, x + 280, y + 108, 228, 56, "OK 放弃", font,
             nk_rgb(32, 34, 38), nk_rgba(255, 255, 255, 36), nk_rgb(255, 186, 172)))
            srwui_pending_action = 1;
        return;
    }
    /* Bottom save sheet keeping the centre of the photo visible. */
    x = 24; y = 264;
    srwui_card(canvas, x, y, 752, 200, 14, nk_rgba(18, 20, 24, 248),
               nk_rgba(255, 255, 255, 28));
    const char *base = strrchr(srwui_dst_path, '/');
    base = base ? base + 1 : srwui_dst_path;
    char title[96];
    snprintf(title, sizeof title, "另存  %.32s", base);
    feature_draw_text(canvas, srwui_screen_rect(x + 24, y + 18, 456, font->height),
                      title, font, nk_rgb(248, 244, 236), 0);
    uint32_t cx, cy, cw, ch;
    srw_develop_crop_rect(srwui_eff_w, srwui_eff_h, srwui_orientation,
                          srwui_crop, &cx, &cy, &cw, &ch);
    char line[256];
    if (srwui_orientation >= 5 && srwui_orientation <= 8) { uint32_t t = cw; cw = ch; ch = t; }
    snprintf(line, sizeof line, "%u × %u", cw, ch);
    feature_draw_text(canvas, srwui_screen_rect(x + 492, y + 22, 236, small->height),
                      line, small, nk_rgb(186, 184, 176), 1);

    /* Metadata chip row: crop, look/strength, and active texture (only when enabled). */
    float chip_x = x + 24, chip_y = y + 66, chip_w = 0;
    srwui_chip(canvas, chip_x, chip_y, 32, srwui_crop_names[srwui_crop], small,
               nk_rgb(30, 33, 39), nk_rgba(255, 255, 255, 24),
               nk_rgb(228, 224, 214), 120.0f, &chip_w);
    chip_x += chip_w + 10.0f;
    if (srwui_lut_index > 0) {
        char name[192];
        srwui_text_fitted(name, sizeof name, srwui_hud_card_full(NULL, srwui_lut_index), 260, small);
        snprintf(line, sizeof line, "%s  %d%%", name, srwui_strength);
    } else {
        snprintf(line, sizeof line, "无 LUT");
    }
    srwui_chip(canvas, chip_x, chip_y, 32, line, small,
               nk_rgba(225, 181, 100, 30), nk_rgba(225, 181, 100, 100),
               nk_rgb(245, 212, 144), 320.0f, &chip_w);
    chip_x += chip_w + 10.0f;
    if (srwui_notice[0]) {
        srwui_chip(canvas, chip_x, chip_y, 32, srwui_notice, small,
                   nk_rgba(80, 32, 28, 210), nk_rgba(255, 140, 120, 100),
                   nk_rgb(255, 196, 180), x + 728 - chip_x, NULL);
    } else if (nx_tex_enabled(srwui_data_root()) && nx_tex_active(srwui_fx)) {
        line[0] = 0;
        for (int f = 0; f < TEX_FIELDS; f++) {
            int val = tex_value(srwui_fx, f);
            if (f == TEX_AMOUNT || f == TEX_SIZE || (f == TEX_CLARITY ? val == 5 : !val)) continue;
            char text[24], suffix[24] = "";
            tex_format(text, sizeof text, f, val);
            if (f == TEX_GRAIN) tex_format(suffix, sizeof suffix, TEX_SIZE, tex_value(srwui_fx, TEX_SIZE));
            if (f == TEX_MIST) {
                const char *grade = tex_mist_grade(tex_value(srwui_fx, TEX_AMOUNT));
                if (*grade) snprintf(suffix, sizeof suffix, " %s", grade);
            }
            size_t used = strlen(line);
            snprintf(line + used, sizeof line - used, "%s%s%s%s%s", used ? "  " : "",
                f == TEX_MIST ? "" : f == TEX_GRAIN ? "颗粒" : tex_labels[f], text,
                f == TEX_GRAIN ? "/" : "", suffix);
        }
        if (line[0] && x + 728 - chip_x > 80)
            srwui_chip(canvas, chip_x, chip_y, 32, line, small,
                       nk_rgb(30, 33, 39), nk_rgba(255, 255, 255, 24),
                       nk_rgb(212, 208, 198), x + 728 - chip_x, NULL);
    }
    if (srwui_pill_button(canvas, x + 24, y + 124, 340, 56, "MENU 返回", font,
                          nk_rgb(30, 33, 38), nk_rgba(255, 255, 255, 36),
                          nk_rgb(234, 230, 220)))
        srwui_pending_action = -1;
    if (srwui_pill_button(canvas, x + 380, y + 124, 348, 56, "OK 保存副本", font,
                          nk_rgb(225, 181, 100), nk_rgb(225, 181, 100),
                          nk_rgb(18, 16, 12)))
        srwui_pending_action = 1;
}

static void srwui_draw_exporting(struct nk_command_buffer *canvas,
                                 const struct nk_user_font *font,
                                 const struct nk_user_font *small) {
    float x, y;
    srwui_draw_photo_bg(canvas);
    srwui_dialog_card(canvas, 480, 206, &x, &y);
    const char *base = strrchr(srwui_dst_path, '/');
    base = base ? base + 1 : srwui_dst_path;
    srwui_text_centered(canvas, x + 24, y + 22, 432, 34, base, font,
                        nk_rgb(248, 244, 236));
    unsigned pct = srwui_percent(srwui_export_calls, srwui_export_total_calls);
    struct nk_rect bar = srwui_screen_rect(x + 40, y + 74, 400, 8);
    nk_fill_rect(canvas, bar, 4, nk_rgb(48, 52, 58));
    bar.w = bar.w * (float)pct / 100.0f;
    if (bar.w > 6) nk_fill_rect(canvas, bar, 4, nk_rgb(225, 181, 100));
    char line[64];
    if (srwui_export_cancel_sent) snprintf(line, sizeof line, "正在取消");
    else snprintf(line, sizeof line, "保存副本  %u%%", pct);
    srwui_text_centered(canvas, x + 24, y + 92, 432, 26, line, small,
                        nk_rgb(192, 188, 178));
    if (!srwui_export_cancel_sent && srwui_pill_button(canvas, x + 125, y + 134, 230, 52, "MENU 取消", font,
                          nk_rgb(30, 33, 38), nk_rgba(255, 255, 255, 36),
                          nk_rgb(234, 230, 220)))
        srwui_pending_action = -1;
}

static void srwui_draw_done(struct nk_command_buffer *canvas,
                            const struct nk_user_font *font,
                            const struct nk_user_font *small) {
    float x, y;
    srwui_draw_photo_bg(canvas);
    x = 24; y = 326;
    srwui_card(canvas, x, y, 752, 138, 14, nk_rgba(18, 20, 24, 248),
               nk_rgba(255, 255, 255, 28));
    char line[NXUI_PATH + 24];
    snprintf(line, sizeof line, "已保存  %s", srwui_display_name(srwui_dst_path));
    srwui_text_centered(canvas, x + 20, y + 12, 712, 38, line, font,
                        nk_rgb(248, 244, 236));
    if (srwui_pill_button(canvas, x + 20, y + 64, 226, 56,
            srw_direct ? "MENU 回相册" : "MENU 选片", small,
            nk_rgb(30, 33, 38), nk_rgba(255, 255, 255, 30),
            nk_rgb(236, 232, 224))) srwui_pending_action = -1;
    if (srwui_pill_button(canvas, x + 263, y + 64, 226, 56, "OK 继续调色", small,
            nk_rgb(30, 33, 38), nk_rgba(255, 255, 255, 30),
            nk_rgb(236, 232, 224))) srwui_pending_action = 1;
    if (srwui_pill_button(canvas, x + 506, y + 64, 226, 56, "Fn 查看成片", small,
            nk_rgb(225, 181, 100), nk_rgb(225, 181, 100),
            nk_rgb(18, 16, 12))) srwui_pending_action = 3;
}

static void draw_srw_page(void) {
    const struct nk_user_font *font = ctx->style.font;
    const struct nk_user_font *small = panel_hint_font();
    struct nk_style_button saved = ctx->style.button;
    ctx->style.button.rounding = 3;
    ctx->style.button.border = 0;
    ctx->style.button.text_alignment = NK_TEXT_CENTERED;
    /* Full-canvas photo: logical coordinates are screen coordinates, so
     * the window padding the list pages use must not offset or clip it. */
    struct nk_vec2 saved_padding = ctx->style.window.padding;
    ctx->style.window.padding = nk_vec2(0, 0);
    if (nk_begin(ctx, "NXSRW", nk_rect(0, 0, (float)width, (float)height),
                 NK_WINDOW_NO_SCROLLBAR)) {
        nk_layout_space_begin(ctx, NK_STATIC, (float)height, 56);
        struct nk_command_buffer *canvas = nk_window_get_canvas(ctx);
        if (srwui_phase == SRWUI_PICK) srwui_draw_pick(font, small);
        else if (srwui_phase == SRWUI_DEVELOP) srwui_draw_develop(font, small);
        else if (srwui_phase == SRWUI_CONFIRM || srwui_phase == SRWUI_DISCARD) srwui_draw_confirm(canvas, font, small);
        else if (srwui_phase == SRWUI_EXPORTING) srwui_draw_exporting(canvas, font, small);
        else srwui_draw_done(canvas, font, small);
        nk_layout_space_end(ctx);
    }
    nk_end(ctx);
    ctx->style.window.padding = saved_padding;
    ctx->style.button = saved;
    if (srwui_phase == SRWUI_DEVELOP && !srwui_decode_stage && !lut_hud_immersive && !srwui_want_confirm) {
        /* The shared HUD component owns the second window and the single
         * render/flush for the frame (photo window commands precede it
         * in the same command buffer; no second begin/flush here). Its
         * begin would otherwise fill the whole window with the opaque
         * mfw fixed_background over the photo, so make it transparent
         * for this overlay only and restore it right after. */
        struct nk_style_item saved_bg = ctx->style.window.fixed_background;
        struct nk_color saved_window_bg = ctx->style.window.background;
        ctx->style.window.fixed_background = nk_style_item_color(nk_rgba(0, 0, 0, 0));
        ctx->style.window.background = nk_rgba(0, 0, 0, 0);
        lut_hud_host_cur = &srwui_hud_host;
        draw_lut_hud_carousel();
        lut_hud_host_cur = NULL;
        ctx->style.window.fixed_background = saved_bg;
        ctx->style.window.background = saved_window_bg;
    } else {
        nk_xlib_render(window, nk_rgb(0, 0, 0));
        nx_cpu_flush(display);
        if ((srwui_phase==SRWUI_CONFIRM || srwui_phase==SRWUI_DISCARD) && !srwui_dialog_at) {
            XSync(display,False);
            srwui_dialog_serial=LastKnownRequestProcessed(display);
            srwui_dialog_at=now_ms();
            srwui_pending_action=0;
        }
    }
    if (srwui_pending_action == 1) {
        srwui_pending_action = 0;
        srw_activate();
    } else if (srwui_pending_action == -1) {
        srwui_pending_action = 0;
        srw_back();
    } else if (srwui_pending_action == 3) {
        srwui_pending_action=0;
        if (srwui_phase==SRWUI_DONE) srwui_show_saved();
    } else if (srwui_pending_action == 2) {
        srwui_pending_action = 0;
        if (srwui_phase == SRWUI_DEVELOP && !lut_hud_drawer && !lut_hud_immersive)
            srwui_request_bake();
    }
}

#endif /* NX_SRW_NO_DRAW */
#endif /* NXUI_SRW_H */
