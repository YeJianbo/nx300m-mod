/* NX300M view-assist overlay daemon: transparent X11 child of the stock
 * camera window drawing mask/zebra/centre/PiP/ghost aids for V01-V05.
 * Grid and histogram are stock features and are deliberately ignored here.
 *
 * Visibility is decided by the proven read-only stock context
 * (remote/custom_key_context.h): photo-liveview idle means preview state,
 * UI state 1, capture-run bit clear and not recording, re-read stable;
 * a held S1/S2 (half/full press, via XQueryKeymap) also yields. Static
 * aids (mask/ghost) need no frame at all and redraw only on
 * preference/geometry/state change, never on frame sequence. Menu,
 * playback, recording and half-press all hide the overlay.
 *
 * Dynamic aids (zebra/centre/PiP) need a real fresh frame:
 *  1. runtime/lcd_capture.c exports when that observer happens to be
 *     loaded (normal MFW does not preload it). Freshness is the
 *     `completed` counter advancing under the monotonic clock; file
 *     mtimes are never compared with CLOCK_MONOTONIC.
 *  2. The menu_live_frame mailbox fed by the SmartFilter input tap
 *     (runtime/menu_live_frame.inc, called from smartfilter_ram.c).
 *     The daemon heartbeats as owner only while no nxui panel process
 *     is alive, and releases the lease the moment one appears, so the
 *     LUT panel is never starved and LUT itself is never force-enabled.
 *     With neither source the dynamic aids stay off and the status file
 *     says dynamic=unavailable; nothing is fabricated.
 *
 * The window follows the proven nxui pattern (nxui.c panel creation):
 * override-redirect child of the stock di-camera-app window. The body X11
 * depth is 24, so the high byte of premultiplied ARGB is not transparency:
 * blank pixels would display black. The window is therefore clipped with
 * an XShape bounding mask of the actually drawn pixels (and an empty input
 * mask for touch pass-through); ghost pixels use an ordered stipple on
 * depth 24 so the previous photo never becomes an opaque full rectangle.
 * XPutImage is retained and writes an unclipped backing pixmap, which is
 * also the window background; the window is mapped with its real bounding
 * and empty input shapes and the backing is copied while mapped. Thus the
 * first display and any remap after the panel closes never depend on an
 * unmapped window's contents or show an undrawn black cover. The overlay
 * yields without raising when a panel window is already open. Dynamic aids
 * refresh from fresh frames only; otherwise the loop sleeps in select(),
 * it does not spin.
 *
 * Unverified on hardware: XShape touch-hit behaviour, colour calibration
 * of the magnifier/ghost, portrait-photo ghost orientation, and mailbox
 * lease interplay timing. Every such path fails closed (overlay hidden)
 * rather than guessing.
 */
#define _POSIX_C_SOURCE 200809L
#define _LARGEFILE64_SOURCE 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <dirent.h>
#include <time.h>
#include <dlfcn.h>
#include <setjmp.h>
#include <stdint.h>
#include <X11/Xutil.h>
#include <sys/inotify.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/file.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
/* The cross toolchain ships shapeconst.h/shapeproto.h without the Xlib
 * shape.h wrapper. Include the real constants header and declare the four
 * libXext 6.4.0 SHAPE entry points with the standard XShape prototypes; a
 * final ARM link must import them (no silent conditional removal). */
#include <X11/extensions/shapeconst.h>
extern Bool XShapeQueryExtension(Display *, int *, int *);
extern Status XShapeQueryVersion(Display *, int *, int *);
extern void XShapeCombineRectangles(Display *, Window, int, int, int,
                                    XRectangle *, int, int, int);
extern void XShapeCombineMask(Display *, Window, int, int, int, Pixmap, int);
#include "view_assist.h"
#include "remote/custom_key_context.h"
#include "../../runtime/menu_live_frame_posix.h"
#include "remote/jpeg8/jpeglib.h"
#include "remote/jpeg8/jerror.h"

extern int __xstat64(int, const char *, struct stat64 *);
extern int __fxstat64(int, int, struct stat64 *);

#define VA_STATUS_PATH "/var/run/nx300m-view-assist-status"
#include "../../runtime/perf_tuning.h"

static volatile sig_atomic_t va_stop;
static void va_on_signal(int sig) { (void)sig; va_stop = 1; }

static long long va_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void va_log(const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(stderr, "VIEW_ASSIST %s\n", line);
    fflush(stderr);
}
static int va_stat64(const char *path, struct stat64 *st) {
    return __xstat64(3, path, st) == 0;
}
/* Strict small-integer preference: the whole trimmed file must be the
 * number, so a torn exFAT write reads as the fallback, never garbage. */
static int va_read_pref(const char *root, const char *name, int fallback,
                        int lo, int hi) {
    char path[512];
    if (snprintf(path, sizeof path, "%s/.state/%s", root, name) >=
        (int)sizeof path)
        return fallback;
    FILE *f = fopen(path, "r");
    if (!f) return fallback;
    char buf[32];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
                 buf[n - 1] == ' ' || buf[n - 1] == '\t'))
        n--;
    buf[n] = 0;
    if (!n || n >= sizeof buf) return fallback;
    char *end = NULL;
    long v = strtol(buf, &end, 10);
    if (end == buf || *end || v < lo || v > hi) return fallback;
    return (int)v;
}

struct va_prefs {
    int mask, zebra, center, pip, ghost;
};
static int va_prefs_any(const struct va_prefs *p) {
    return p->mask || p->zebra || p->center || p->pip || p->ghost;
}
static int va_prefs_dynamic(const struct va_prefs *p) {
    return p->zebra || p->center || p->pip;
}
static void va_load_prefs(const char *root, struct va_prefs *p) {
    /* Old view-grid/view-hist files are intentionally left on disk and
     * ignored everywhere: stock already provides grid and histogram. */
    p->mask = va_read_pref(root, "view-mask", 0, 0, 2);
    p->zebra = va_read_pref(root, "view-zebra", 0, 0, 2);
    p->center = va_read_pref(root, "view-center", 0, 0, 1);
    p->pip = va_read_pref(root, "view-pip", 0, 0, 1);
    p->ghost = va_read_pref(root, "view-ghost", 0, 0, 1);
}
/* Directory stamp so preference reloads happen on change, not per wake. */
static unsigned long long va_state_stamp(const char *root) {
    char path[512];
    struct stat64 st;
    if (snprintf(path, sizeof path, "%s/.state", root) >= (int)sizeof path)
        return 0;
    if (!va_stat64(path, &st)) return 0;
    /* Include nanoseconds: atomic rewrites within one second can keep the
     * directory size unchanged, and preference off/switches must be seen. */
    return (unsigned long long)st.st_mtime * 1000003ULL ^
           (unsigned long long)st.st_mtim.tv_nsec * 2654435761ULL ^
           (unsigned long long)st.st_size;
}

/* ---------------- frame source 1: lcd_capture exports ---------------- */
struct va_frame_buf {
    unsigned char *data;
    size_t capacity;
    unsigned char state[VA_LCD_STATE_SIZE];
    unsigned index;
    unsigned completed;
    unsigned sequence;
    struct va_video video;
    struct va_rect dest_raw;
    struct va_stats stats;
    int stats_valid;
    long long last_completed_change_ms;
    unsigned last_completed;
};
static int va_read_all(int fd, unsigned char *buf, size_t bytes) {
    size_t done = 0;
    while (done < bytes) {
        ssize_t n = read(fd, buf + done, bytes - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}
/* Returns 1 when a fresh liveview frame is in *fb (data/y stats ready),
 * 0 when the gate is closed or the export is stale/torn (retry next tick). */
static int va_poll_lcd(struct va_frame_buf *fb, unsigned raw_w,
                       unsigned raw_h, long long now) {
    int fd = open(VA_LCD_STATE_PATH, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat64 st;
    /* No wall-clock freshness here: st_mtime is CLOCK_REALTIME while the
     * `completed` counter-change check below runs on CLOCK_MONOTONIC.
     * The two clocks must never be compared. */
    int fresh = __fxstat64(3, fd, &st) == 0 && S_ISREG(st.st_mode) &&
                st.st_size == (off64_t)VA_LCD_STATE_SIZE;
    unsigned char state[VA_LCD_STATE_SIZE];
    unsigned seq0 = 0, seq1 = 1;
    int ok = fresh;
    if (ok && va_read_all(fd, state, sizeof state)) ok = 0;
    close(fd);
    if (!ok) return 0;
    seq0 = va_rd32(state + 8);
    if (seq0 & 1) return 0;
    struct va_window win;
    struct va_rect dest;
    unsigned index = 0;
    if (!va_find_liveview(state, raw_w, raw_h, &win, &dest, &index))
        return 0;
    /* Seqlock recheck: the second read must see the same even sequence. */
    fd = open(VA_LCD_STATE_PATH, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;
    unsigned char again[VA_LCD_STATE_SIZE];
    ok = !va_read_all(fd, again, sizeof again);
    close(fd);
    if (!ok) return 0;
    seq1 = va_rd32(again + 8);
    if (seq1 != seq0 || (seq1 & 1)) return 0;
    if (win.completed != fb->last_completed) {
        fb->last_completed = win.completed;
        fb->last_completed_change_ms = now;
    } else if (now - fb->last_completed_change_ms > 3000) {
        return 0; /* submissions stopped: menu, playback or capture loss */
    }
    unsigned need = va_frame_file_size(&win.video);
    if (!need || need > 64u * 1024 * 1024) return 0;
    if (need > fb->capacity) {
        unsigned char *grown = realloc(fb->data, need);
        if (!grown) return 0;
        fb->data = grown;
        fb->capacity = need;
    }
    char path[96];
    snprintf(path, sizeof path, "%s%u.yuv", VA_LCD_VIDEO_PREFIX, index);
    fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat64 fst;
    ok = __fxstat64(3, fd, &fst) == 0 && S_ISREG(fst.st_mode) &&
         fst.st_size == (off64_t)need;
    if (ok && va_read_all(fd, fb->data, need)) ok = 0;
    close(fd);
    if (!ok) return 0;
    struct va_video hdr;
    va_parse_video(fb->data, &hdr);
    if (hdr.window != win.video.window || hdr.width != win.video.width ||
        hdr.height != win.video.height || hdr.format != win.video.format ||
        !va_video_exportable(&hdr))
        return 0;
    memcpy(fb->state, state, sizeof state);
    fb->index = index;
    fb->completed = win.completed;
    fb->sequence = seq0;
    fb->video = win.video;
    fb->dest_raw = dest;
    unsigned step = win.video.width * win.video.height > 200000 ? 3 : 2;
    va_compute_stats(fb->data + VA_LCD_HEADER_SIZE, win.video.width,
                     win.video.width, win.video.height, step, &fb->stats);
    fb->stats_valid = 1;
    return 1;
}

/* Liveview dest geometry from the lcd state alone (no frame freshness),
 * for aligning the static aids when no frame source is publishing. */
static int va_poll_lcd_geometry(unsigned raw_w, unsigned raw_h,
                                struct va_rect *out_logical) {
    int fd = open(VA_LCD_STATE_PATH, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;
    unsigned char state[VA_LCD_STATE_SIZE];
    int ok = !va_read_all(fd, state, sizeof state);
    close(fd);
    if (!ok || (va_rd32(state + 8) & 1)) return 0;
    struct va_rect dest;
    unsigned index = 0;
    if (!va_find_liveview_geometry(state, raw_w, raw_h, &dest, &index))
        return 0;
    *out_logical = va_raw_to_logical(dest, (int)raw_w);
    return 1;
}

/* ------------- frame source 2: menu mailbox, leased fairly ---------- */
static struct nx_menu_frame *va_menu_map;
static unsigned char va_menu_y[NX_MENU_FRAME_PIXELS];
static unsigned char va_menu_uv[NX_MENU_FRAME_PIXELS / 2];
static unsigned va_menu_w, va_menu_h, va_menu_seq;
static struct va_stats va_menu_stats;
static int va_menu_stats_valid;
/* Fair lease on the shared mailbox, mirroring nxui_live_frame.h's own
 * protocol (owner CAS + 1 s heartbeat, CLOCK_MONOTONIC millisecond
 * timestamps on both sides):
 * - while an nxui panel process is alive the daemon never claims and
 *   releases any lease it holds, so the LUT panel takes over at once;
 * - with no panel alive the daemon CAS-claims a free/stale lease and
 *   heartbeats each poll, which is what makes the SmartFilter tap
 *   publish at all in pure MFW (the tap publishes only for a live owner);
 * - snapshots are seqlock reads either way; a stolen lease just leaves
 *   the daemon passive for that tick. */
static int va_menu_owned;
/* Probe the launcher lock files non-blockingly. A panel launcher inherits
 * this lock across exec (or nxui takes it for --mfw-services), so a busy
 * lock means a panel exists or is being launched. The lock is released
 * immediately: this probe never blocks panel startup and does not cover
 * an unlocked manual nxui launch, which the window scan below still sees.
 * Returns 1 held, 0 not held/absent, -1 probe unavailable. */
static int va_panel_lock_probe_path(const char *path) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    int locked;
    do {
        locked = flock(fd, LOCK_EX | LOCK_NB);
    } while (locked < 0 && errno == EINTR);
    if (locked == 0) {
        flock(fd, LOCK_UN);
        close(fd);
        return 0;
    }
    int err = errno;
    close(fd);
    return (err == EWOULDBLOCK || err == EAGAIN) ? 1 : -1;
}
static int va_panel_lock_busy(void) {
    static const char *const paths[] = {
        "/tmp/nx300m-panel-launch.lock",
        "/tmp/nx300m-panel-launch-flash.lock",
    };
    int unavailable = 0;
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        int r = va_panel_lock_probe_path(paths[i]);
        if (r > 0) return 1;
        if (r < 0) unavailable = 1;
    }
    return unavailable ? -1 : 0;
}
static int va_panel_proc_scan(void) {
    DIR *dir = opendir("/proc");
    if (!dir) return 0;
    int found = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        char *end = NULL;
        long pid = strtol(de->d_name, &end, 10);
        if (!de->d_name[0] || !end || *end || pid <= 0) continue;
        char path[64], target[256];
        snprintf(path, sizeof path, "/proc/%ld/exe", pid);
        ssize_t n = readlink(path, target, sizeof target - 1);
        if (n <= 0) continue;
        target[n] = 0;
        size_t len = strlen(target);
        if (len > 9 && !strcmp(target + len - 9, "/nxui.arm")) {
            found = 1;
            break;
        }
    }
    closedir(dir);
    return found;
}
static long long va_panel_proc_check_ms;
static int va_panel_proc_cached;
static long long va_panel_tick_ms;
static int va_panel_tick_valid;
static int va_panel_tick_alive;
static int va_panel_alive(long long now) {
    if (va_panel_tick_valid && va_panel_tick_ms == now)
        return va_panel_tick_alive;
    va_panel_tick_ms = now;
    va_panel_tick_valid = 1;
    int lock = va_panel_lock_busy();
    if (lock > 0) {
        va_panel_tick_alive = 1;
    } else if (lock == 0) {
        va_panel_tick_alive = 0;
    } else {
        /* Lock probe unavailable: keep the previous /proc fallback with
         * its 1 s cache so the uncovered-entry path still works. */
        if (va_panel_proc_check_ms == 0 ||
            now < va_panel_proc_check_ms ||
            now - va_panel_proc_check_ms >= 1000) {
            va_panel_proc_check_ms = now;
            va_panel_proc_cached = va_panel_proc_scan();
        }
        va_panel_tick_alive = va_panel_proc_cached;
    }
    return va_panel_tick_alive;
}
static void va_menu_release(void) {
    if (va_menu_map && va_menu_owned) {
        struct nx_menu_frame *p = va_menu_map;
        unsigned me = (unsigned)getpid();
        if (__atomic_load_n(&p->owner, __ATOMIC_ACQUIRE) == me)
            __atomic_store_n(&p->owner, 0, __ATOMIC_RELEASE);
    }
    va_menu_owned = 0;
}
/* Returns 1 with a fresh snapshot in va_menu_* when a frame is live.
 * want_lease is 1 only while a dynamic aid is enabled. */
static int va_poll_menu(long long now, int want_lease) {
    if (!va_menu_map) {
        if (!want_lease) return 0;
        va_menu_map = nx_menu_frame_map();
        if (!va_menu_map) return 0;
    }
    struct nx_menu_frame *p = va_menu_map;
    unsigned me = (unsigned)getpid();
    unsigned now32 = (unsigned)now;
    unsigned owner = __atomic_load_n(&p->owner, __ATOMIC_ACQUIRE);
    unsigned hb = __atomic_load_n(&p->heartbeat, __ATOMIC_ACQUIRE);
    if (va_menu_owned && owner != me) va_menu_owned = 0;
    if (va_menu_owned && (!want_lease || va_panel_alive(now))) {
        va_menu_release();
        owner = 0;
    }
    if (va_menu_owned) {
        __atomic_store_n(&p->heartbeat, now32, __ATOMIC_RELEASE);
    } else if (want_lease && !va_panel_alive(now)) {
        int stale = !owner || (unsigned)(now32 - hb) > 1000;
        if (stale &&
            __sync_bool_compare_and_swap(&p->owner, owner, me)) {
            va_menu_owned = 1;
            __atomic_store_n(&p->heartbeat, now32, __ATOMIC_RELEASE);
            va_log("mailbox lease claimed");
        }
    }
    unsigned seq = __atomic_load_n(&p->sequence, __ATOMIC_ACQUIRE);
    if (seq & 1) return 0;
    unsigned w = __atomic_load_n(&p->width, __ATOMIC_RELAXED);
    unsigned h = __atomic_load_n(&p->height, __ATOMIC_RELAXED);
    unsigned ts = __atomic_load_n(&p->timestamp, __ATOMIC_RELAXED);
    /* Publisher timestamps are CLOCK_MONOTONIC ms truncated to 32 bits;
     * the unsigned difference is wrap-safe, unlike a signed compare. */
    if (!w || !h || w > NX_MENU_FRAME_W || h > NX_MENU_FRAME_H ||
        ((w | h) & 1) || (unsigned)(now32 - ts) > 1500)
        return 0;
    memcpy(va_menu_y, (const void *)p->y, sizeof va_menu_y);
    memcpy(va_menu_uv, (const void *)p->uv, sizeof va_menu_uv);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (seq != __atomic_load_n(&p->sequence, __ATOMIC_ACQUIRE)) return 0;
    va_menu_w = w;
    va_menu_h = h;
    va_menu_seq = seq;
    va_compute_stats(va_menu_y, NX_MENU_FRAME_W, w, h, 1, &va_menu_stats);
    va_menu_stats_valid = 1;
    return 1;
}

/* ----------------------- ghost thumbnail ----------------------------- */
struct va_thumb {
    unsigned char *rgb;
    unsigned w, h;
    char path[512];
    long mtime;
    long mtime_nsec;
    long long size;
    unsigned version;
    int orientation; /* EXIF 1-8 of the source photo, applied once at draw */
};
/* Drop the current ghost image. The version always advances when content
 * actually changes, including deletions and failed replacements, so a
 * static-only redraw can never leave the old photo on screen. */
static void va_thumb_clear(struct va_thumb *t) {
    int had = t->rgb != NULL || t->w != 0 || t->path[0] != 0;
    free(t->rgb);
    t->rgb = NULL;
    t->w = t->h = 0;
    t->path[0] = 0;
    t->mtime = 0;
    t->mtime_nsec = 0;
    t->size = 0;
    if (had) {
        t->version++;
        va_log("ghost cleared version=%u", t->version);
    }
}
static int va_thumb_is_photo(const char *name) {
    size_t n = strlen(name);
    if (n < 5) return 0;
    const char *e = name + n - 4;
    return !strcasecmp(e, ".jpg") || !strcasecmp(e, ".srw");
}
static void va_copy_path(char *dst, size_t cap, const char *src) {
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}
static void va_consider_photo(struct va_photo_candidate *best,
                              const char *path, const struct stat64 *st,
                              const struct va_photo_candidate *excludes,
                              int nexcludes) {
    if (!va_thumb_is_photo(path) || !S_ISREG(st->st_mode)) return;
    if (nexcludes > 0) {
        struct va_photo_candidate probe;
        memset(&probe, 0, sizeof probe);
        va_copy_path(probe.path, sizeof probe.path, path);
        probe.size = (long long)st->st_size;
        probe.mtime_sec = (long)st->st_mtime;
        probe.mtime_nsec = (long)st->st_mtim.tv_nsec;
        probe.seq = va_dcf_sequence(path);
        probe.valid = 1;
        for (int i = 0; i < nexcludes; i++)
            if (va_photo_same(&probe, &excludes[i])) return;
    }
    struct va_photo_candidate cand;
    memset(&cand, 0, sizeof cand);
    va_copy_path(cand.path, sizeof cand.path, path);
    cand.size = (long long)st->st_size;
    cand.mtime_sec = (long)st->st_mtime;
    cand.mtime_nsec = (long)st->st_mtim.tv_nsec;
    cand.seq = va_dcf_sequence(path);
    cand.valid = 1;
    if (!best->valid || va_photo_newer(&cand, best)) *best = cand;
}
/* Full DCIM scan for the newest photo. This is the expensive operation
 * (one stat per photo) and runs only when the watcher reports a change,
 * never on an idle tick. One directory level, matching the stock
 * per-folder layout the SRW page scans (nxui_srw.h). */
static int va_scan_newest_photo(const char *media_root,
                                struct va_photo_candidate *out,
                                const struct va_photo_candidate *excludes,
                                int nexcludes) {
    memset(out, 0, sizeof *out);
    DIR *root = opendir(media_root);
    if (!root) return 0;
    struct dirent *de;
    while ((de = readdir(root)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char sub[512];
        if (snprintf(sub, sizeof sub, "%s/%s", media_root, de->d_name) >=
            (int)sizeof sub)
            continue;
        struct stat64 st;
        if (!va_stat64(sub, &st)) continue;
        if (S_ISDIR(st.st_mode)) {
            DIR *d = opendir(sub);
            if (!d) continue;
            struct dirent *fe;
            while ((fe = readdir(d)) != NULL) {
                if (fe->d_name[0] == '.') continue;
                char path[512];
                if (snprintf(path, sizeof path, "%s/%s", sub, fe->d_name) >=
                    (int)sizeof path)
                    continue;
                struct stat64 fst;
                if (va_stat64(path, &fst))
                    va_consider_photo(out, path, &fst, excludes, nexcludes);
            }
            closedir(d);
        } else {
            va_consider_photo(out, sub, &st, excludes, nexcludes);
        }
    }
    closedir(root);
    return out->valid;
}
#if defined(__arm__) && JPEG_LIB_VERSION == 80
/* Factory libjpeg.so.8.3.0 ABI anchors (as in runtime/jpeg_decode.c). */
typedef char va_dec_size_check[sizeof(struct jpeg_decompress_struct) == 504 ? 1 : -1];
typedef char va_dec_w_check[offsetof(struct jpeg_decompress_struct, image_width) == 0x1c ? 1 : -1];
typedef char va_dec_h_check[offsetof(struct jpeg_decompress_struct, image_height) == 0x20 ? 1 : -1];
typedef char va_dec_nc_check[offsetof(struct jpeg_decompress_struct, num_components) == 0x24 ? 1 : -1];
typedef char va_dec_sn_check[offsetof(struct jpeg_decompress_struct, scale_num) == 0x30 ? 1 : -1];
typedef char va_dec_sd_check[offsetof(struct jpeg_decompress_struct, scale_denom) == 0x34 ? 1 : -1];
#endif
struct va_jpeg_err {
    struct jpeg_error_mgr pub;
    jmp_buf jump;
    int warnings;
};
static void va_jpeg_die(j_common_ptr cinfo) {
    struct va_jpeg_err *e = (struct va_jpeg_err *)cinfo->err;
    longjmp(e->jump, 1);
}
static void va_jpeg_warn(j_common_ptr cinfo) {
    struct va_jpeg_err *e = (struct va_jpeg_err *)cinfo->err;
    e->warnings++;
}
/* Structural main-stream EOI check: walk JPEG markers (skipping segment
 * payloads such as APP1, so an embedded thumbnail's EOI can never count
 * as the main image's), then scan entropy data honouring FF00 stuffing
 * and RSTn markers. Returns 1 only when a genuine EOI terminates a scan.
 * Trailing padding after EOI (the SRW preview carries 85 bytes) is fine;
 * a truncated main scan has no EOI in its entropy data and is rejected
 * before libjpeg can grey-pad it into a false success. */
static int va_jpeg_has_main_eoi(const unsigned char *d, size_t len) {
    if (len < 4 || d[0] != 0xff || d[1] != 0xd8) return 0;
    size_t i = 2;
    while (i + 1 < len) {
        if (d[i] != 0xff) return 0;
        /* Skip 0xFF fill bytes to the marker byte. A fill run that
         * reaches the end of the buffer is truncated: the next byte
         * does not exist, so this is incomplete, never a marker. */
        size_t j = i + 1;
        while (j < len && d[j] == 0xff) j++;
        if (j >= len) return 0;
        unsigned char m = d[j];
        i = j - 1;
        if (m == 0xd9) return 1;
        if (m == 0x01 || (m >= 0xd0 && m <= 0xd8)) { i += 2; continue; }
        if (i + 4 > len) return 0;
        unsigned seglen = ((unsigned)d[i + 2] << 8) | d[i + 3];
        if (seglen < 2 || i + 2 + seglen > len) return 0;
        if (m != 0xda) { i += 2 + seglen; continue; }
        size_t p = i + 2 + seglen;
        int resume = 0;
        while (p + 1 < len) {
            if (d[p] != 0xff) { p++; continue; }
            unsigned char n = d[p + 1];
            if (n == 0x00) { p += 2; continue; }
            if (n == 0xd9) return 1;
            if (n >= 0xd0 && n <= 0xd7) { p += 2; continue; }
            if (n == 0xff) { p++; continue; }
            i = p;
            resume = 1;
            break;
        }
        if (!resume) return 0;
    }
    return 0;
}
typedef void (*va_jpeg_std_error_fn)(struct jpeg_error_mgr *);
typedef void (*va_jpeg_create_fn)(j_decompress_ptr, int, size_t);
typedef void (*va_jpeg_destroy_fn)(j_decompress_ptr);
typedef int (*va_jpeg_read_header_fn)(j_decompress_ptr, boolean);
typedef boolean (*va_jpeg_start_fn)(j_decompress_ptr);
typedef unsigned (*va_jpeg_read_lines_fn)(j_decompress_ptr, JSAMPARRAY,
                                          unsigned);
typedef boolean (*va_jpeg_finish_fn)(j_decompress_ptr);
typedef void (*va_jpeg_mem_src_fn)(j_decompress_ptr, unsigned char *,
                                  unsigned long);
/* Decode JPEG bytes (embedded thumbnail or a JPEG file) scaled to at most
 * ~480 px wide through the stock libjpeg.so.8, mirroring the ABI anchors
 * in runtime/jpeg_decode.c. Returns 1 on success. */
static int va_jpeg_decode(const unsigned char *data, size_t len,
                          struct va_thumb *thumb) {
    if (!va_jpeg_has_main_eoi(data, len)) {
        va_log("ghost: jpeg segment truncated (no main EOI)");
        return 0;
    }
    void *lib = dlopen("libjpeg.so.8", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { va_log("ghost: libjpeg.so.8 unavailable"); return 0; }
    va_jpeg_std_error_fn p_std = (va_jpeg_std_error_fn)dlsym(lib, "jpeg_std_error");
    va_jpeg_create_fn p_create = (va_jpeg_create_fn)dlsym(lib, "jpeg_CreateDecompress");
    va_jpeg_destroy_fn p_destroy = (va_jpeg_destroy_fn)dlsym(lib, "jpeg_destroy_decompress");
    va_jpeg_read_header_fn p_header = (va_jpeg_read_header_fn)dlsym(lib, "jpeg_read_header");
    va_jpeg_start_fn p_start = (va_jpeg_start_fn)dlsym(lib, "jpeg_start_decompress");
    va_jpeg_read_lines_fn p_lines = (va_jpeg_read_lines_fn)dlsym(lib, "jpeg_read_scanlines");
    va_jpeg_finish_fn p_finish = (va_jpeg_finish_fn)dlsym(lib, "jpeg_finish_decompress");
    va_jpeg_mem_src_fn p_mem = (va_jpeg_mem_src_fn)dlsym(lib, "jpeg_mem_src");
    if (!p_std || !p_create || !p_destroy || !p_header || !p_start ||
        !p_lines || !p_finish || !p_mem) {
        va_log("ghost: libjpeg symbols unavailable");
        dlclose(lib);
        return 0;
    }
    struct jpeg_decompress_struct cinfo;
    struct va_jpeg_err err;
    unsigned char *volatile rgb = NULL;
    unsigned char *volatile row = NULL;
    memset(&cinfo, 0, sizeof cinfo);
    memset(&err, 0, sizeof err);
    p_std(&err.pub);
    cinfo.err = &err.pub;
    err.pub.error_exit = va_jpeg_die;
    err.pub.output_message = va_jpeg_warn;
    if (setjmp(err.jump)) {
        free(rgb);
        free(row);
        p_destroy(&cinfo);
        dlclose(lib);
        va_log("ghost: thumbnail decode failed");
        return 0;
    }
    p_create(&cinfo, JPEG_LIB_VERSION, sizeof(cinfo));
    p_mem(&cinfo, (unsigned char *)data, (unsigned long)len);
    p_header(&cinfo, TRUE);
    unsigned denom = 1;
    while (cinfo.image_width / denom > 480 && denom < 16) denom *= 2;
    cinfo.scale_num = 1;
    cinfo.scale_denom = denom;
    p_start(&cinfo);
    unsigned w = cinfo.output_width, h = cinfo.output_height;
    unsigned comps = cinfo.output_components;
    if (!w || !h || w > 2000 || h > 2000) {
        p_destroy(&cinfo);
        dlclose(lib);
        va_log("ghost: thumbnail size rejected");
        return 0;
    }
    if (comps != 1 && comps != 3) {
        /* Only greyscale (replicated) and RGB rows are converted below;
         * CMYK/YCCK or alpha layouts must never be copied as RGB. */
        p_destroy(&cinfo);
        dlclose(lib);
        va_log("ghost: unsupported jpeg color layout comps=%u rejected",
               comps);
        return 0;
    }
    rgb = malloc((size_t)w * h * 3);
    row = malloc((size_t)w * comps);
    if (!rgb || !row) {
        free(rgb); free(row);
        p_destroy(&cinfo);
        dlclose(lib);
        return 0;
    }
    JSAMPROW rows[1];
    for (unsigned y = 0; y < h; y++) {
        rows[0] = row;
        p_lines(&cinfo, rows, 1);
        unsigned char *dst = (unsigned char *)rgb + (size_t)y * w * 3;
        if (comps == 1) {
            for (unsigned x = 0; x < w; x++)
                dst[x * 3] = dst[x * 3 + 1] = dst[x * 3 + 2] = row[x];
        } else {
            memcpy(dst, row, (size_t)w * 3);
        }
    }
    p_finish(&cinfo);
    if (err.warnings) {
        /* libjpeg grey-pads truncated scans with only a warning
         * ("Premature end"); count any warning as a failed decode so a
         * half-written segment can never be adopted as a good image. */
        va_log("ghost: jpeg decode warnings=%d rejected", err.warnings);
        free(rgb);
        free(row);
        p_destroy(&cinfo);
        dlclose(lib);
        return 0;
    }
    p_destroy(&cinfo);
    dlclose(lib);
    free(row);
    free(thumb->rgb);
    thumb->rgb = (unsigned char *)rgb;
    thumb->w = w;
    thumb->h = h;
    return 1;
}
/* Bounded TIFF/SRW segment location. Only directory entries and the one
 * chosen JPEG segment are read (pread); a 24 MB SRW is never loaded
 * whole. Samsung SRW layout (verified on SAM_5402.SRW, MM): IFD0 holds
 * orientation (0x0112) and a SubIFDs array (0x014a) whose first entry is
 * the preview IFD (JPEGInterchangeFormat 0x0201/0x0202 -> the 5472x3648
 * JPEG), a second entry is the RAW IFD (no JPEG tags), and IFD0's next
 * IFD leads via its own SubIFD tag to the 160x120 thumbnail IFD.
 * Candidates from every reachable IFD are validated (in range, SOI
 * present) and the largest JPEG wins: that is the viewfinder-matching
 * preview, not the thumbnail. */
struct va_srw_segs {
    int have_preview;
    long long p_off, p_len;
    int have_thumb;
    long long t_off, t_len;
    int orientation;
};
static int va_pread_all(int fd, unsigned char *buf, size_t len,
                        long long off) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, buf + done, len - done,
                          (off_t)(off + (long long)done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}
static unsigned va_t16(const unsigned char *p, int le) {
    return le ? (unsigned)(p[0] | (p[1] << 8))
              : (unsigned)((p[0] << 8) | p[1]);
}
static unsigned va_t32(const unsigned char *p, int le) {
    return le ? ((unsigned)p[0] | ((unsigned)p[1] << 8) |
                 ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24))
              : (((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) |
                 ((unsigned)p[2] << 8) | (unsigned)p[3]);
}
/* Read one IFD's raw entry block. Returns a malloc'd block or NULL on
 * any out-of-range/truncated directory; the entry count is hard-capped.
 * *bytes_out may be NULL. */
static unsigned char *va_read_ifd(int fd, long long fsize, int le,
                                  long long off, unsigned *count_out,
                                  unsigned *next_out) {
    unsigned char hdr[2];
    if (off < 0 || off + 2 > fsize) return NULL;
    if (va_pread_all(fd, hdr, 2, off)) return NULL;
    unsigned count = va_t16(hdr, le);
    if (count > 512) return NULL;
    size_t bytes = 2 + (size_t)count * 12 + 4;
    if (off + (long long)bytes > fsize) return NULL;
    unsigned char *raw = malloc(bytes);
    if (!raw) return NULL;
    if (va_pread_all(fd, raw, bytes, off)) { free(raw); return NULL; }
    *count_out = count;
    *next_out = va_t32(raw + 2 + (size_t)count * 12, le);
    return raw;
}
static const unsigned char *va_ifd_find(const unsigned char *raw,
                                        unsigned count, int le,
                                        unsigned tag, unsigned *type_out,
                                        unsigned *cnt_out) {
    for (unsigned i = 0; i < count; i++) {
        const unsigned char *e = raw + 2 + (size_t)i * 12;
        if (va_t16(e, le) == tag) {
            *type_out = va_t16(e + 2, le);
            *cnt_out = va_t32(e + 4, le);
            return e + 8;
        }
    }
    return NULL;
}
static unsigned va_tag_value(const unsigned char *valfield, unsigned type,
                             int le) {
    if (type == 3) return va_t16(valfield, le); /* SHORT, count 1 */
    return va_t32(valfield, le);
}
static void va_srw_consider(int fd, long long fsize, int le,
                            long long ifd_off, struct va_srw_segs *segs) {
    unsigned count = 0, next = 0, type = 0, cnt = 0;
    unsigned char *raw = va_read_ifd(fd, fsize, le, ifd_off, &count, &next);
    if (!raw) return;
    unsigned long long joff = 0, jlen = 0;
    int have = 0;
    const unsigned char *v = va_ifd_find(raw, count, le, 0x0201, &type, &cnt);
    if (v && cnt == 1) { joff = va_tag_value(v, type, le); have = 1; }
    v = va_ifd_find(raw, count, le, 0x0202, &type, &cnt);
    if (v && cnt == 1) jlen = va_tag_value(v, type, le);
    free(raw);
    if (!have || !jlen) return;
    if ((long long)(joff + jlen) > fsize || jlen > 40u * 1024 * 1024) return;
    unsigned char soi[2];
    if (va_pread_all(fd, soi, 2, (long long)joff)) return;
    if (soi[0] != 0xff || soi[1] != 0xd8) return;
    if (!segs->have_preview || (long long)jlen > segs->p_len) {
        if (segs->have_preview) {
            segs->have_thumb = 1;
            segs->t_off = segs->p_off;
            segs->t_len = segs->p_len;
        }
        segs->have_preview = 1;
        segs->p_off = (long long)joff;
        segs->p_len = (long long)jlen;
    } else if (!segs->have_thumb || (long long)jlen > segs->t_len) {
        segs->have_thumb = 1;
        segs->t_off = (long long)joff;
        segs->t_len = (long long)jlen;
    }
}
static void va_srw_subifds(int fd, long long fsize, int le, long long ifd_off,
                           struct va_srw_segs *segs) {
    unsigned count = 0, next = 0, type = 0, cnt = 0;
    unsigned char *raw = va_read_ifd(fd, fsize, le, ifd_off, &count, &next);
    if (!raw) return;
    const unsigned char *v = va_ifd_find(raw, count, le, 0x014a, &type, &cnt);
    long long subs[16];
    int nsubs = 0;
    if (v && type == 4 && cnt == 1) {
        subs[nsubs++] = (long long)va_t32(v, le);
    } else if (v && type == 4 && cnt > 1 && cnt <= 16) {
        unsigned char arr[64];
        long long aoff = (long long)va_t32(v, le);
        if (aoff >= 0 && aoff + (long long)cnt * 4 <= fsize &&
            !va_pread_all(fd, arr, (size_t)cnt * 4, aoff))
            for (unsigned i = 0; i < cnt; i++)
                subs[nsubs++] = (long long)va_t32(arr + i * 4, le);
    }
    free(raw);
    for (int i = 0; i < nsubs; i++)
        va_srw_consider(fd, fsize, le, subs[i], segs);
}
static int va_srw_find(int fd, long long fsize, struct va_srw_segs *segs) {
    memset(segs, 0, sizeof *segs);
    segs->orientation = 1;
    unsigned char hdr[8];
    if (va_pread_all(fd, hdr, 8, 0)) return 0;
    int le;
    if (hdr[0] == 'I' && hdr[1] == 'I') le = 1;
    else if (hdr[0] == 'M' && hdr[1] == 'M') le = 0;
    else return 0;
    if (va_t16(hdr + 2, le) != 42) return 0;
    long long ifd0 = (long long)va_t32(hdr + 4, le);
    unsigned count = 0, next = 0, type = 0, cnt = 0;
    unsigned char *raw = va_read_ifd(fd, fsize, le, ifd0, &count, &next);
    if (!raw) return 0;
    const unsigned char *v = va_ifd_find(raw, count, le, 0x0112, &type, &cnt);
    if (v && cnt == 1) {
        unsigned o = va_tag_value(v, type, le);
        if (o >= 1 && o <= 8) segs->orientation = (int)o;
    }
    free(raw);
    va_srw_subifds(fd, fsize, le, ifd0, segs);
    long long off = (long long)next;
    for (int guard = 0; off > 0 && guard < 4; guard++) {
        va_srw_consider(fd, fsize, le, off, segs);
        va_srw_subifds(fd, fsize, le, off, segs);
        unsigned c2 = 0, n2 = 0;
        unsigned char *r2 = va_read_ifd(fd, fsize, le, off, &c2, &n2);
        if (!r2) break;
        free(r2);
        off = (long long)n2;
    }
    return segs->have_preview || segs->have_thumb;
}
/* EXIF orientation from an in-memory JPEG (APP1 segment): locate the
 * Exif header in the first 64 KiB and read IFD0 tag 0x0112 with full
 * bounds checks. Defaults to 1 (no rotation). */
static int va_jpeg_orientation(const unsigned char *d, size_t len) {
    size_t tiff = (size_t)-1;
    size_t lim = len < 65536 ? len : 65536;
    if (len > 6 && !memcmp(d, "Exif\0\0", 6)) tiff = 6;
    else {
        for (size_t i = 0; i + 6 < lim; i++)
            if (!memcmp(d + i, "Exif\0\0", 6)) { tiff = i + 6; break; }
    }
    if (tiff == (size_t)-1 || len - tiff < 8) return 1;
    int le;
    if (d[tiff] == 'I' && d[tiff + 1] == 'I') le = 1;
    else if (d[tiff] == 'M' && d[tiff + 1] == 'M') le = 0;
    else return 1;
    if (va_t16(d + tiff + 2, le) != 42) return 1;
    /* Remaining-length arithmetic only: a wrapped tiff+offset sum on
     * 32-bit size_t must never pass a bounds check. Every offset is
     * validated by subtraction against what actually remains. */
    size_t tiff_rem = len - tiff;
    unsigned ifd_off = va_t32(d + tiff + 4, le);
    if ((size_t)ifd_off > tiff_rem || tiff_rem - (size_t)ifd_off < 2)
        return 1;
    size_t ifd = tiff + (size_t)ifd_off;
    size_t ifd_rem = len - ifd;
    unsigned count = va_t16(d + ifd, le);
    if (count > 512) return 1;
    if (ifd_rem < 2 + (size_t)count * 12 + 4) return 1;
    for (unsigned i = 0; i < count; i++) {
        const unsigned char *e = d + ifd + 2 + (size_t)i * 12;
        if (va_t16(e, le) == 0x0112) {
            unsigned o = va_tag_value(e + 8, va_t16(e + 2, le), le);
            if (o >= 1 && o <= 8) return (int)o;
            return 1;
        }
    }
    return 1;
}
/* Load the previous photo's pixels bounded: JPEG files are read whole
 * (size-capped, they are the segment); SRW files contribute only their
 * largest validated JPEG segment (preview preferred, thumbnail as
 * fallback), read with pread. The decoded thumbnail keeps the stored
 * pixel order; orientation is reported alongside for single-rotation
 * display. */
static int va_load_ghost(const char *path, struct va_thumb *thumb) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat64 st;
    if (__fxstat64(3, fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > 64 * 1024 * 1024) {
        close(fd);
        return 0;
    }
    long long fsize = (long long)st.st_size;
    unsigned char head[8];
    if (va_pread_all(fd, head, 8, 0)) { close(fd); return 0; }
    unsigned char *seg = NULL;
    int orientation = 1, ok = 0;
    if (head[0] == 0xff && head[1] == 0xd8) {
        seg = malloc((size_t)fsize);
        if (seg && !va_pread_all(fd, seg, (size_t)fsize, 0)) {
            orientation = va_jpeg_orientation(seg, (size_t)fsize);
            ok = va_jpeg_decode(seg, (size_t)fsize, thumb);
        }
    } else if ((head[0] == 'I' && head[1] == 'I') ||
               (head[0] == 'M' && head[1] == 'M')) {
        struct va_srw_segs segs;
        if (va_srw_find(fd, fsize, &segs)) {
            orientation = segs.orientation;
            for (int attempt = 0; attempt < 2 && !ok; attempt++) {
                long long off, slen;
                if (attempt == 0) {
                    if (!segs.have_preview) continue;
                    off = segs.p_off; slen = segs.p_len;
                } else {
                    if (!segs.have_thumb) continue;
                    off = segs.t_off; slen = segs.t_len;
                }
                seg = malloc((size_t)slen);
                if (!seg) break;
                if (!va_pread_all(fd, seg, (size_t)slen, off))
                    ok = va_jpeg_decode(seg, (size_t)slen, thumb);
                free(seg);
                seg = NULL;
            }
        } else {
            va_log("ghost: no jpeg segment in SRW");
        }
    } else {
        va_log("ghost: unsupported photo container");
    }
    free(seg);
    close(fd);
    if (ok) thumb->orientation = orientation;
    return ok;
}

/* ---------------------- ghost change watcher -----------------------
 * Incremental detection instead of polling the card: inotify watches on
 * the media root and its photo folders report create/close-write/move/
 * delete, and a 1 Hz stamp check (one stat per watched directory, never
 * per photo) catches watch gaps, new folders and card switches (root
 * dev/ino change). The full per-photo scan runs only after a reported
 * change. A candidate is adopted only after its (size, mtime sec+nsec)
 * stays unchanged for a stability window, so a half-written file is
 * never shown; if it keeps changing the window restarts. Disabling the
 * ghost releases the fd, the watches and the decoded image. */
#define VA_GHOST_MAX_DIRS 24
#define VA_GHOST_WATCH_MASK (IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | \
                             IN_DELETE | IN_MOVED_FROM | IN_MOVE_SELF | \
                             IN_DELETE_SELF)
struct va_dir_stamp {
    char path[512];
    dev_t dev;
    ino_t ino;
    long mtime_sec;
    long mtime_nsec;
    long long size;
};
struct va_ghost_watch {
    int fd;
    int active;
    struct va_dir_stamp dirs[VA_GHOST_MAX_DIRS];
    int ndirs;
    int have_pending;
    struct va_photo_candidate pending;
    long long pending_since_ms;
    long long last_stamp_check_ms;
    /* Bounded set of exact identities whose decode just failed. Scans
     * exclude them (trying same-stem siblings first), and while any of
     * them still exists an older-stem candidate is suppressed, so the
     * last good ghost is never replaced or cleared by broken files.
     * When BOTH files of a stem have failed, both identities stay
     * excluded: the watcher goes quiet instead of alternating rescans.
     * A completed rewrite has a new identity and is picked up at once;
     * deletion prunes the entry and re-enables fallback. */
    struct va_photo_candidate failed[4];
    int nfailed;
    int force_scan;
};
static void va_ghost_close_fd(struct va_ghost_watch *w) {
    if (w->fd >= 0) close(w->fd);
    w->fd = -1;
}
static void va_stamp_fill(struct va_dir_stamp *s, const char *path,
                          const struct stat64 *st) {
    snprintf(s->path, sizeof s->path, "%s", path);
    s->dev = st->st_dev;
    s->ino = st->st_ino;
    s->mtime_sec = (long)st->st_mtime;
    s->mtime_nsec = (long)st->st_mtim.tv_nsec;
    s->size = (long long)st->st_size;
}
static int va_stamp_same(const struct va_dir_stamp *s,
                         const struct stat64 *st) {
    return s->dev == st->st_dev && s->ino == st->st_ino &&
           s->mtime_sec == (long)st->st_mtime &&
           s->mtime_nsec == (long)st->st_mtim.tv_nsec &&
           s->size == (long long)st->st_size;
}
/* Snapshot root (dirs[0]) plus immediate subdirectories. Returns the
 * count, or -1 when the media root is unavailable. */
static int va_ghost_snapshot(struct va_ghost_watch *w,
                             const char *media_root) {
    DIR *root = opendir(media_root);
    if (!root) return -1;
    int n = 0;
    struct stat64 st;
    if (va_stat64(media_root, &st) && S_ISDIR(st.st_mode)) {
        va_stamp_fill(&w->dirs[n++], media_root, &st);
    }
    struct dirent *de;
    while ((de = readdir(root)) != NULL && n < VA_GHOST_MAX_DIRS) {
        if (de->d_name[0] == '.') continue;
        char sub[512];
        if (snprintf(sub, sizeof sub, "%s/%s", media_root, de->d_name) >=
            (int)sizeof sub)
            continue;
        if (va_stat64(sub, &st) && S_ISDIR(st.st_mode))
            va_stamp_fill(&w->dirs[n++], sub, &st);
    }
    closedir(root);
    w->ndirs = n;
    return n;
}
static void va_ghost_add_watches(struct va_ghost_watch *w) {
    if (w->fd < 0) return;
    for (int i = 0; i < w->ndirs; i++)
        (void)inotify_add_watch(w->fd, w->dirs[i].path, VA_GHOST_WATCH_MASK);
}
/* (Re)initialise watching. Returns 1 when the card was present (the
 * caller should run one scan), 0 when it is unavailable (cheap retry
 * via the stamp check). */
static int va_ghost_setup(struct va_ghost_watch *w,
                          const char *media_root) {
    va_ghost_close_fd(w);
    w->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    w->active = 1;
    w->have_pending = 0;
    int n = va_ghost_snapshot(w, media_root);
    if (n < 0) {
        w->ndirs = 0;
        return 0;
    }
    va_ghost_add_watches(w);
    return 1;
}
static void va_ghost_release(struct va_ghost_watch *w,
                             struct va_thumb *t) {
    va_ghost_close_fd(w);
    w->active = 0;
    w->ndirs = 0;
    w->have_pending = 0;
    w->pending_since_ms = 0;
    w->nfailed = 0;
    w->force_scan = 0;
    memset(w->failed, 0, sizeof w->failed);
    va_thumb_clear(t);
}
static void va_ghost_remember_failure(struct va_ghost_watch *w,
                                      const struct va_photo_candidate *cand) {
    for (int i = 0; i < w->nfailed; i++)
        if (va_photo_same(&w->failed[i], cand)) return;
    if (w->nfailed >= 4) {
        /* Stay bounded: evict the oldest-ordered identity. Realistic
         * stems hold at most RAW+JPEG, so this is only a safety cap. */
        int victim = 0;
        for (int i = 1; i < w->nfailed; i++)
            if (va_photo_newer(&w->failed[victim], &w->failed[i]))
                victim = i;
        w->failed[victim] = w->failed[--w->nfailed];
    }
    w->failed[w->nfailed++] = *cand;
}
static void va_ghost_tick(struct va_ghost_watch *w, struct va_thumb *t,
                          const char *media_root, long long now,
                          int enabled) {
    if (!enabled) {
        if (w->active || w->fd >= 0 || t->rgb || t->path[0])
            va_ghost_release(w, t);
        return;
    }
    int dirty = 0;
    if (!w->active) dirty = va_ghost_setup(w, media_root);
    if (w->fd >= 0) {
        char buf[4096];
        ssize_t got;
        while ((got = read(w->fd, buf, sizeof buf)) > 0) {
            size_t off = 0;
            while (off + sizeof(struct inotify_event) <= (size_t)got) {
                const struct inotify_event *ev =
                    (const struct inotify_event *)(buf + off);
                if (ev->mask & (VA_GHOST_WATCH_MASK | IN_Q_OVERFLOW))
                    dirty = 1;
                off += sizeof(struct inotify_event) + ev->len;
            }
            if (got < (ssize_t)sizeof buf) break;
        }
    }
    if (now - w->last_stamp_check_ms >= 1000) {
        w->last_stamp_check_ms = now;
        struct stat64 rst;
        if (!va_stat64(media_root, &rst) || !S_ISDIR(rst.st_mode)) {
            /* Card absent/unreadable: forget the ghost and the watches;
             * the next tick retries with this single root stat only. */
            if (w->active || t->rgb || t->path[0])
                va_ghost_release(w, t);
            return;
        }
        if (w->ndirs == 0) {
            dirty = va_ghost_setup(w, media_root);
        } else if (rst.st_dev != w->dirs[0].dev ||
                   rst.st_ino != w->dirs[0].ino) {
            /* Card switched (or root replaced): forget everything. */
            va_ghost_release(w, t);
            dirty = va_ghost_setup(w, media_root);
        } else {
            int changed = 0;
            for (int i = 0; i < w->ndirs; i++) {
                struct stat64 st;
                if (!va_stat64(w->dirs[i].path, &st) ||
                    !va_stamp_same(&w->dirs[i], &st)) {
                    changed = 1;
                    break;
                }
            }
            if (changed) {
                dirty = 1;
                if (va_ghost_snapshot(w, media_root) >= 0)
                    va_ghost_add_watches(w);
            }
        }
    }
    if (w->force_scan) { dirty = 1; w->force_scan = 0; }
    if (dirty) {
        struct va_photo_candidate cand;
        /* Prune failed identities whose files vanished; identities still
         * present stay excluded (never retried unchanged). */
        for (int i = 0; i < w->nfailed;) {
            struct stat64 fst;
            if (!va_stat64(w->failed[i].path, &fst) ||
                !S_ISREG(fst.st_mode))
                w->failed[i] = w->failed[--w->nfailed];
            else
                i++;
        }
        int found = va_scan_newest_photo(media_root, &cand, w->failed,
                                         w->nfailed);
        const struct va_photo_candidate *newest_failed = NULL;
        for (int i = 0; i < w->nfailed; i++)
            if (!newest_failed || va_photo_newer(&w->failed[i], newest_failed))
                newest_failed = &w->failed[i];
        if (!found) {
            w->have_pending = 0;
            /* No usable photo: clear, unless a newer unusable file is
             * still present, in which case the last good ghost stays. */
            if (!newest_failed) va_thumb_clear(t);
        } else if (newest_failed &&
                   !va_photo_same_stem(cand.path, newest_failed->path) &&
                   va_photo_newer(newest_failed, &cand)) {
            w->have_pending = 0; /* suppress older shot, keep last good */
        } else {
            struct va_photo_candidate cur;
            memset(&cur, 0, sizeof cur);
            snprintf(cur.path, sizeof cur.path, "%s", t->path);
            cur.size = t->size;
            cur.mtime_sec = t->mtime;
            cur.mtime_nsec = t->mtime_nsec;
            cur.valid = t->path[0] != 0;
            if (va_photo_same(&cand, &cur)) {
                w->have_pending = 0; /* already showing this exact file */
            } else if (!w->have_pending ||
                       !va_photo_same(&cand, &w->pending)) {
                w->pending = cand;
                w->have_pending = 1;
                w->pending_since_ms = now;
            }
        }
    }
    if (w->have_pending && now - w->pending_since_ms >= 250) {
        struct stat64 fst;
        if (!va_stat64(w->pending.path, &fst) || !S_ISREG(fst.st_mode)) {
            if (!strcmp(t->path, w->pending.path)) va_thumb_clear(t);
            w->have_pending = 0;
        } else if ((long long)fst.st_size != w->pending.size ||
                   (long)fst.st_mtime != w->pending.mtime_sec ||
                   (long)fst.st_mtim.tv_nsec != w->pending.mtime_nsec) {
            /* Still being written (or replaced under the same name):
             * restart the stability window with the new snapshot. */
            w->pending.size = (long long)fst.st_size;
            w->pending.mtime_sec = (long)fst.st_mtime;
            w->pending.mtime_nsec = (long)fst.st_mtim.tv_nsec;
            w->pending_since_ms = now;
        } else {
            struct va_thumb loaded;
            memset(&loaded, 0, sizeof loaded);
            if (va_load_ghost(w->pending.path, &loaded)) {
                unsigned keep = t->version;
                free(t->rgb);
                *t = loaded;
                t->version = keep + 1;
                snprintf(t->path, sizeof t->path, "%s", w->pending.path);
                t->mtime = w->pending.mtime_sec;
                t->mtime_nsec = w->pending.mtime_nsec;
                t->size = w->pending.size;
                w->nfailed = 0;
                va_log("ghost loaded %ux%u orientation=%d version=%u",
                       t->w, t->h, t->orientation, t->version);
            } else {
                /* Decode failure never clears the last good ghost, not
                 * even for the same path (half-write/rewrite in flight):
                 * remember this exact identity so the next scan tries
                 * the same-stem sibling. A completed rewrite has a new
                 * identity (size/mtime) and is retried normally. */
                va_log("ghost unavailable for newest photo");
                va_ghost_remember_failure(w, &w->pending);
                w->force_scan = 1;
            }
            w->have_pending = 0;
        }
    }
}

/* ------------------------- canvas drawing ---------------------------- */
static unsigned *va_canvas;
static unsigned va_cw, va_ch;
static int va_depth; /* root window depth: 24 on the camera body */
struct va_dirty_box {
    int valid, x0, y0, x1, y1;
};
static struct va_dirty_box va_prev_dirty, va_cur_dirty;
static void va_dirty_mark(int x0, int y0, int x1, int y1) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)va_cw) x1 = (int)va_cw;
    if (y1 > (int)va_ch) y1 = (int)va_ch;
    if (x0 >= x1 || y0 >= y1) return;
    if (!va_cur_dirty.valid) {
        va_cur_dirty = (struct va_dirty_box){1, x0, y0, x1, y1};
        return;
    }
    if (x0 < va_cur_dirty.x0) va_cur_dirty.x0 = x0;
    if (y0 < va_cur_dirty.y0) va_cur_dirty.y0 = y0;
    if (x1 > va_cur_dirty.x1) va_cur_dirty.x1 = x1;
    if (y1 > va_cur_dirty.y1) va_cur_dirty.y1 = y1;
}
static void va_dirty_full(void) {
    if (va_cw && va_ch)
        va_prev_dirty = (struct va_dirty_box){1, 0, 0, (int)va_cw, (int)va_ch};
}
/* (t + 127) / 255 for t in [0, 65025], identical to the division but
 * without a software divide (Cortex-A9 has no integer divide). */
static inline unsigned va_div255_round(unsigned t) {
    unsigned u = t + 128u;
    return (u + (u >> 8)) >> 8;
}
static inline unsigned va_premult(unsigned r, unsigned g, unsigned b,
                                  unsigned a) {
    if (a > 255) a = 255;
    return VA_ARGB(a, va_div255_round(r * a), va_div255_round(g * a),
                   va_div255_round(b * a));
}
/* On depth 24 the server ignores alpha, and a premultiplied pixel would
 * display darkened (or black when alpha is 0). Aid pixels are opaque there;
 * XShape clipping exposes the stock frame everywhere else. */
static unsigned va_aid_color(unsigned r, unsigned g, unsigned b,
                             unsigned a) {
    if (va_depth == 24) return VA_ARGB(255, r, g, b);
    return va_premult(r, g, b, a);
}
static inline void va_blend_px_raw(int x, int y, unsigned src) {
    unsigned *p = &va_canvas[(size_t)y * va_cw + x];
    unsigned sa = (src >> 24) & 0xff;
    if (!sa) return;
    unsigned dst = *p;
    if (!dst) { *p = src; return; }
    unsigned inv = 255 - sa;
    unsigned r = ((src >> 16) & 0xff) + va_div255_round(((dst >> 16) & 0xff) * inv);
    unsigned g = ((src >> 8) & 0xff) + va_div255_round(((dst >> 8) & 0xff) * inv);
    unsigned b = (src & 0xff) + va_div255_round((dst & 0xff) * inv);
    unsigned a = sa + va_div255_round(((dst >> 24) & 0xff) * inv);
    *p = VA_ARGB(a > 255 ? 255 : a, r > 255 ? 255 : r, g > 255 ? 255 : g,
                 b > 255 ? 255 : b);
}
static void va_blend_px(int x, int y, unsigned src) {
    if (x < 0 || y < 0 || x >= (int)va_cw || y >= (int)va_ch) return;
    if (!((src >> 24) & 0xff)) return;
    va_dirty_mark(x, y, x + 1, y + 1);
    va_blend_px_raw(x, y, src);
}
static void va_fill_rect(struct va_rect r, unsigned color) {
    if (!((color >> 24) & 0xff)) return;
    int x0 = r.x < 0 ? 0 : r.x, y0 = r.y < 0 ? 0 : r.y;
    int x1 = r.x + r.w, y1 = r.y + r.h;
    if (x1 > (int)va_cw) x1 = (int)va_cw;
    if (y1 > (int)va_ch) y1 = (int)va_ch;
    if (x0 >= x1 || y0 >= y1) return;
    va_dirty_mark(x0, y0, x1, y1);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            va_blend_px_raw(x, y, color);
}
static void va_hline(int x, int y, int w, int thick, unsigned color) {
    va_fill_rect((struct va_rect){x, y - thick / 2, w, thick}, color);
}
static void va_vline(int x, int y, int h, int thick, unsigned color) {
    va_fill_rect((struct va_rect){x - thick / 2, y, thick, h}, color);
}
/* Pre-scaled ARGB ghost overlay: nearest-neighbour sampling, EXIF
 * orientation and the constant alpha=110 premultiply depend only on the
 * decoded thumbnail and the destination rect, not on the liveview frame.
 * Rebuilt only when one of those identities changes. */
struct va_ghost_cache {
    unsigned *argb;
    int x, y, w, h;
    unsigned version, tw, th;
    int orientation;
    int valid;
};
static struct va_ghost_cache va_ghost_cache;
static void va_ghost_cache_reset(void) {
    free(va_ghost_cache.argb);
    memset(&va_ghost_cache, 0, sizeof va_ghost_cache);
}
static const unsigned *va_ghost_scale(const struct va_thumb *thumb,
                                      struct va_rect dest) {
    if (va_ghost_cache.valid && va_ghost_cache.argb &&
        va_ghost_cache.version == thumb->version &&
        va_ghost_cache.tw == thumb->w && va_ghost_cache.th == thumb->h &&
        va_ghost_cache.orientation == thumb->orientation &&
        va_ghost_cache.x == dest.x && va_ghost_cache.y == dest.y &&
        va_ghost_cache.w == dest.w && va_ghost_cache.h == dest.h)
        return va_ghost_cache.argb;
    if (dest.w <= 0 || dest.h <= 0) return NULL;
    unsigned *scaled =
        malloc((size_t)dest.w * (size_t)dest.h * sizeof *scaled);
    if (!scaled) {
        /* Drop a stale cache so the caller's direct fallback never
         * shares pixels with an older thumbnail or geometry. */
        va_ghost_cache_reset();
        return NULL;
    }
    for (int dy = 0; dy < dest.h; dy++) {
        for (int dx = 0; dx < dest.w; dx++) {
            unsigned sx, sy;
            va_thumb_sample(thumb->orientation, dx, dy, dest.w, dest.h,
                            thumb->w, thumb->h, &sx, &sy);
            const unsigned char *px =
                thumb->rgb + ((size_t)sy * thumb->w + sx) * 3;
            scaled[(size_t)dy * dest.w + dx] =
                va_depth == 24
                    ? VA_ARGB(255, px[0], px[1], px[2])
                    : va_premult(px[0], px[1], px[2], 110);
        }
    }
    free(va_ghost_cache.argb);
    va_ghost_cache.argb = scaled;
    va_ghost_cache.x = dest.x;
    va_ghost_cache.y = dest.y;
    va_ghost_cache.w = dest.w;
    va_ghost_cache.h = dest.h;
    va_ghost_cache.version = thumb->version;
    va_ghost_cache.tw = thumb->w;
    va_ghost_cache.th = thumb->h;
    va_ghost_cache.orientation = thumb->orientation;
    va_ghost_cache.valid = 1;
    return scaled;
}
/* 3x5 mini font for the few numeric readouts the overlay shows. */
struct va_glyph { char ch; const char *rows[5]; };
static const struct va_glyph va_font[] = {
    {'0', {"111", "101", "101", "101", "111"}},
    {'1', {"010", "110", "010", "010", "111"}},
    {'2', {"111", "001", "111", "100", "111"}},
    {'3', {"111", "001", "111", "001", "111"}},
    {'4', {"101", "101", "111", "001", "001"}},
    {'5', {"111", "100", "111", "001", "111"}},
    {'6', {"111", "100", "111", "101", "111"}},
    {'7', {"111", "001", "001", "010", "010"}},
    {'8', {"111", "101", "111", "101", "111"}},
    {'9', {"111", "101", "111", "001", "111"}},
    {'.', {"000", "000", "000", "000", "010"}},
    {':', {"000", "010", "000", "010", "000"}},
    {'%', {"101", "001", "010", "100", "101"}},
    {' ', {"000", "000", "000", "000", "000"}},
};
static int va_text_w(const char *s, int scale) {
    return (int)strlen(s) * 4 * scale - scale;
}
static void va_draw_text(int x, int y, const char *s, int scale,
                         unsigned color) {
    unsigned shadow = va_aid_color(0, 0, 0, 170);
    for (int pass = 0; pass < 2; pass++) {
        int is_shadow = pass == 0;
        int ox = x + (is_shadow ? scale : 0), oy = y + (is_shadow ? scale : 0);
        unsigned col = is_shadow ? shadow : color;
        for (int i = 0; s[i]; i++) {
            const struct va_glyph *g = NULL;
            for (size_t k = 0; k < sizeof va_font / sizeof va_font[0]; k++)
                if (va_font[k].ch == s[i]) g = &va_font[k];
            if (!g) continue;
            for (int row = 0; row < 5; row++)
                for (int col_i = 0; col_i < 3; col_i++)
                    if (g->rows[row][col_i] == '1')
                        va_fill_rect((struct va_rect){
                                         ox + (i * 4 + col_i) * scale,
                                         oy + row * scale, scale, scale},
                                     col);
        }
    }
}

/* ------------------------------ X11 ---------------------------------- */
static Display *va_display;
static Window va_window;
static Window va_parent;
static XImage *va_image;
static GC va_gc;
static int va_mapped;        /* window is mapped with a non-empty shape */
static int va_window_mapped; /* window is mapped (shape may be empty) */
static unsigned va_raw_w, va_raw_h;
static int va_x_error;
static int va_shape_ok, va_shape_major, va_shape_minor;
static Pixmap va_shape_pixmap;
static Pixmap va_backing;
static XImage *va_shape_image;
static unsigned char *va_shape_scratch;
static int va_shape_committed;
static int va_shape_pixmap_valid;
static GC va_shape_gc;
static int va_force_redraw = 1;
static int va_force_full_upload = 1;
static int va_have_drawn;
static int va_on_x_error(Display *d, XErrorEvent *e) {
    (void)d; (void)e;
    va_x_error = 1;
    return 0;
}
/* Stock shooting-state gate, read-only via /proc/<camera-pid>/mem: the
 * verified accessor bytes and stable double-reads come from
 * remote/custom_key_context.h. Half/full press (Super_L/Super_R held,
 * the proven S1/S2 mapping) yields the overlay on top of the idle check,
 * which itself already requires preview+UI1, capture-run bit clear and
 * no movie recording. Returns 1 idle, 0 not idle, -1 unreadable. */
static struct custom_key_context va_ctx;
static int va_ctx_open;
static long long va_ctx_retry_ms;
static int va_ctx_log_pending = 1;
static KeyCode va_s1_code, va_s2_code;
static int va_shutter_held(void) {
    if (!va_s1_code || !va_s2_code) return 1; /* unverifiable: yield */
    char held[32];
    XQueryKeymap(va_display, held);
    return ((unsigned char)held[va_s1_code >> 3] &
            (1u << (va_s1_code & 7))) ||
           ((unsigned char)held[va_s2_code >> 3] &
            (1u << (va_s2_code & 7)));
}
static int va_stock_idle(long long now) {
    if (!va_ctx_open) {
        if (now < va_ctx_retry_ms) return -1;
        va_ctx_open = custom_key_context_open(&va_ctx);
        if (!va_ctx_open) {
            va_ctx_retry_ms = now + 2000;
            if (va_ctx_log_pending) {
                va_log("stock context unavailable (fail closed)");
                va_ctx_log_pending = 0;
            }
            return -1;
        }
        va_ctx_log_pending = 1;
        va_log("stock context open pid=%d", va_ctx.pid);
    }
    unsigned failures = va_ctx.failure_count;
    int ready = custom_key_context_ready_capture_idle(&va_ctx);
    if (va_ctx.failure_count != failures) {
        /* Process identity changed (camera restart / PID reuse) or a
         * /proc/<pid>/mem read failed: drop the context and re-find/
         * reopen it after a short retry. A normal not-idle result
         * (menu, playback, recording, AF selection) keeps the verified
         * fd open instead of re-opening it on every retry tick. */
        custom_key_context_close(&va_ctx);
        va_ctx_open = 0;
        va_ctx_retry_ms = now + 500;
        return -1;
    }
    if (!ready || va_shutter_held()) return 0;
    return 1;
}
static int va_is_stock_parent(Window candidate) {
    XClassHint hint;
    XWindowAttributes attributes;
    memset(&hint, 0, sizeof hint);
    int match = 0;
    if (XGetClassHint(va_display, candidate, &hint)) {
        match = (hint.res_name &&
                 (!strcmp(hint.res_name, "di-camera-app") ||
                  !strcmp(hint.res_name, "di-camera-app-nx300"))) ||
                (hint.res_class &&
                 (!strcmp(hint.res_class, "di-camera-app") ||
                  !strcmp(hint.res_class, "di-camera-app-nx300")));
        if (hint.res_name) XFree(hint.res_name);
        if (hint.res_class) XFree(hint.res_class);
    }
    if (!match || !XGetWindowAttributes(va_display, candidate, &attributes) ||
        attributes.map_state != IsViewable ||
        attributes.class != InputOutput ||
        attributes.depth != DefaultDepth(va_display,
                                          DefaultScreen(va_display)) ||
        attributes.width < (int)va_raw_w || attributes.height < (int)va_raw_h)
        return 0;
    return 1;
}
/* Same lookup contract as nxui's panel_stock_parent: the focused stock
 * window, walking up, else the topmost viewable stock window in the tree
 * when focus is PointerRoot/None. */
static Window va_stock_parent(void) {
    Window candidate, focus;
    int revert;
    XGetInputFocus(va_display, &focus, &revert);
    candidate = focus;
    XErrorHandler old = XSetErrorHandler(va_on_x_error);
    Window found = None;
    for (unsigned depth = 0; depth < 16 && candidate != None &&
                            candidate != PointerRoot &&
                            candidate != RootWindow(va_display,
                                                     DefaultScreen(va_display));
         depth++) {
        if (va_is_stock_parent(candidate)) { found = candidate; break; }
        Window tree_root, parent, *children = NULL;
        unsigned count = 0;
        if (!XQueryTree(va_display, candidate, &tree_root, &parent, &children,
                        &count))
            break;
        if (children) XFree(children);
        candidate = parent;
    }
    if (found == None && (focus == None || focus == PointerRoot ||
                          focus == RootWindow(va_display,
                                               DefaultScreen(va_display)))) {
        Window roots[1];
        roots[0] = RootWindow(va_display, DefaultScreen(va_display));
        for (unsigned depth = 0; depth < 4 && found == None; depth++) {
            Window tree_root, parent, *children = NULL;
            unsigned count = 0;
            Window tree = roots[0];
            if (depth) break;
            if (!XQueryTree(va_display, tree, &tree_root, &parent, &children,
                            &count))
                break;
            for (unsigned i = count; i > 0 && found == None; i--)
                if (va_is_stock_parent(children[i - 1]))
                    found = children[i - 1];
            if (children) XFree(children);
            break;
        }
    }
    XSync(va_display, False);
    XSetErrorHandler(old);
    return found;
}
static int va_panel_name(const char *name) {
    return name && (!strcmp(name, "Metol-NX300M") ||
                    !strcmp(name, "NX300M Quick Share"));
}
static int va_find_panel_tree(Window parent, unsigned depth) {
    if (depth > 6) return 0;
    Window tree_root, returned_parent, *children = NULL;
    unsigned count = 0;
    if (!XQueryTree(va_display, parent, &tree_root, &returned_parent,
                    &children, &count))
        return 0;
    int found = 0;
    for (unsigned i = 0; i < count && !found; i++) {
        Window child = children[i];
        XWindowAttributes a;
        if (!XGetWindowAttributes(va_display, child, &a) ||
            a.map_state != IsViewable || a.class != InputOutput)
            continue;
        char *name = NULL;
        if (XFetchName(va_display, child, &name)) {
            if (va_panel_name(name)) found = 1;
            if (name) XFree(name);
        }
        if (!found) found = va_find_panel_tree(child, depth + 1);
    }
    if (children) XFree(children);
    return found;
}
static int va_panel_visible(void) {
    int saved = va_x_error;
    va_x_error = 0;
    int found = va_find_panel_tree(
        RootWindow(va_display, DefaultScreen(va_display)), 0);
    /* A vanished transient may set BadWindow while scanning; that must not
     * mask a later real error from a drawing request. */
    va_x_error = saved;
    return found;
}
/* The window tree only changes when a panel maps/unmaps; visibility events
 * hide immediately, and a fresh scan is forced before mapping a new window.
 * Between those points cache the result to avoid walking the whole tree on
 * every dynamic frame. */
#define VA_PANEL_WINDOW_SCAN_MS 1000LL
static long long va_panel_window_check_ms;
static int va_panel_window_found;
static int va_panel_window_valid;
static void va_panel_window_invalidate(void) {
    va_panel_window_valid = 0;
    va_panel_window_check_ms = 0;
}
static int va_panel_window_cached(long long now, int force) {
    if (force || !va_panel_window_valid || now < va_panel_window_check_ms ||
        now - va_panel_window_check_ms >= VA_PANEL_WINDOW_SCAN_MS) {
        va_panel_window_found = va_panel_visible();
        va_panel_window_check_ms = now;
        va_panel_window_valid = 1;
    }
    return va_panel_window_found;
}
static int va_panel_blocking_ex(long long now, int force_window) {
    if (va_panel_alive(now)) return 1;
    return va_panel_window_cached(now, force_window);
}
static int va_panel_blocking(long long now) {
    return va_panel_blocking_ex(now, 0);
}
static int va_shape_init(void) {
    int event_base = 0, error_base = 0, major = 0, minor = 0;
    va_x_error = 0;
    if (!XShapeQueryExtension(va_display, &event_base, &error_base)) {
        va_log("shape unavailable; overlay disabled");
        return 0;
    }
    if (!XShapeQueryVersion(va_display, &major, &minor)) {
        va_log("shape version query failed; overlay disabled");
        return 0;
    }
    XSync(va_display, False);
    if (va_x_error) {
        va_x_error = 0;
        va_log("shape query error; overlay disabled");
        return 0;
    }
    /* Input shapes (ShapeInput) are part of SHAPE 1.1. Older servers only
     * bound clipping and cannot prove touch pass-through: fail closed. */
    if (major < 1 || (major == 1 && minor < 1)) {
        va_log("shape version %d.%d unsupported; overlay disabled", major,
               minor);
        return 0;
    }
    va_shape_major = major;
    va_shape_minor = minor;
    va_shape_ok = 1;
    va_log("shape ready=%d.%d event=%d error=%d", major, minor, event_base,
           error_base);
    return 1;
}
static int va_shape_resources(void) {
    int screen = DefaultScreen(va_display);
    if (!va_shape_pixmap) {
        va_shape_pixmap = XCreatePixmap(
            va_display, RootWindow(va_display, screen), va_raw_w, va_raw_h, 1);
        if (!va_shape_pixmap) return 0;
    }
    if (!va_shape_gc) {
        va_shape_gc = XCreateGC(va_display, va_shape_pixmap, 0, NULL);
        if (!va_shape_gc) return 0;
        XSetForeground(va_display, va_shape_gc, 1);
        XSetBackground(va_display, va_shape_gc, 0);
    }
    if (!va_backing) {
        va_backing = XCreatePixmap(va_display, RootWindow(va_display, screen),
                                   va_raw_w, va_raw_h, va_depth);
        if (!va_backing) return 0;
    }
    if (!va_shape_image) {
        va_shape_image = XCreateImage(
            va_display, DefaultVisual(va_display, screen), 1, XYBitmap, 0,
            NULL, va_raw_w, va_raw_h, 8, 0);
        if (!va_shape_image) return 0;
        va_shape_image->bitmap_bit_order = LSBFirst;
        va_shape_image->byte_order = LSBFirst;
        va_shape_image->data = calloc(
            (size_t)va_shape_image->bytes_per_line * va_raw_h, 1);
        if (!va_shape_image->data) {
            XDestroyImage(va_shape_image);
            va_shape_image = NULL;
            return 0;
        }
    }
    if (!va_shape_scratch) {
        va_shape_scratch = calloc(
            (size_t)va_shape_image->bytes_per_line * va_raw_h, 1);
        if (!va_shape_scratch) return 0;
    }
    return 1;
}
static void va_canvas_reset(void) {
    if (va_canvas)
        memset(va_canvas, 0, (size_t)va_cw * va_ch * sizeof *va_canvas);
    if (va_image && va_image->data)
        memset(va_image->data, 0,
               (size_t)va_image->bytes_per_line * va_raw_h);
    va_prev_dirty = (struct va_dirty_box){0, 0, 0, 0, 0};
    va_cur_dirty = (struct va_dirty_box){0, 0, 0, 0, 0};
    va_have_drawn = 0;
}
static void va_destroy_window(void) {
    if (va_window) {
        va_x_error = 0;
        XDestroyWindow(va_display, va_window);
        XSync(va_display, False);
        va_x_error = 0;
    }
    va_window = None;
    va_parent = None;
    va_window_mapped = 0;
    va_mapped = 0;
}
static int va_ensure_window(void) {
    if (!va_shape_ok) return 0;
    if (va_window) {
        XWindowAttributes a;
        va_x_error = 0;
        if (XGetWindowAttributes(va_display, va_window, &a)) return 1;
        va_x_error = 0;
        va_destroy_window();
    }
    Window parent = va_stock_parent();
    if (parent == None) {
        static int warned;
        if (!warned) { warned = 1; va_log("stock parent not found"); }
        return 0;
    }
    if (!va_shape_resources()) {
        static int warned;
        if (!warned) { warned = 1; va_log("shape mask resources failed"); }
        return 0;
    }
    va_parent = parent;
    XSetWindowAttributes attr;
    memset(&attr, 0, sizeof attr);
    attr.override_redirect = True;
    /* The backing pixmap is filled before every map and updated together
     * with the window, so mapping never exposes an undrawn (black) frame
     * and depth 24 needs no alpha. */
    attr.background_pixmap = va_backing;
    attr.border_pixel = 0;
    attr.event_mask = ExposureMask | VisibilityChangeMask | StructureNotifyMask;
    va_window = XCreateWindow(
        va_display, parent, 0, 0, va_raw_w, va_raw_h, 0, va_depth,
        InputOutput, DefaultVisual(va_display, DefaultScreen(va_display)),
        CWOverrideRedirect | CWBackPixmap | CWBorderPixel | CWEventMask,
        &attr);
    if (!va_window) return 0;
    XStoreName(va_display, va_window, "NX300M-ViewAssist");
    va_x_error = 0;
    XSync(va_display, False);
    if (va_x_error) {
        va_x_error = 0;
        va_destroy_window();
        return 0;
    }
    va_log("window created depth=%d shape=%d.%d", va_depth,
           va_shape_major, va_shape_minor);
    return 1;
}
static void va_hide_window(void) {
    if (va_window && va_window_mapped) {
        va_x_error = 0;
        if (va_shape_ok) {
            /* Empty the visible shape before unmapping so a hidden window
             * never leaves a frame of stale pixels on screen. */
            XShapeCombineRectangles(va_display, va_window, ShapeBounding, 0, 0,
                                    NULL, 0, ShapeSet, Unsorted);
        }
        XUnmapWindow(va_display, va_window);
        XSync(va_display, False);
        if (va_x_error) {
            va_x_error = 0;
            va_destroy_window();
        }
        va_window_mapped = 0;
    }
    va_mapped = 0;
    if (va_have_drawn || va_prev_dirty.valid || va_cur_dirty.valid)
        va_canvas_reset();
    va_force_redraw = 1;
    va_force_full_upload = 1;
}
/* Build the raw portrait 1-bit bounding mask from the logical canvas into
 * the scratch bitmap; the caller compares it with the committed copy before
 * uploading. 16x16 tiles keep the transposed writes local to L1 instead of
 * striding across the whole bit-row for every logical row.
 * XShape masks are window coordinates: raw_x = H-1-logical_y, raw_y = x. */
static unsigned va_shape_mask_build(void) {
    if (!va_shape_image || !va_shape_image->data || !va_shape_scratch)
        return 0;
    unsigned char *bits = va_shape_scratch;
    unsigned rb = (unsigned)va_shape_image->bytes_per_line;
    memset(bits, 0, (size_t)rb * va_raw_h);
    unsigned count = 0;
    for (unsigned ty = 0; ty < va_ch; ty += 16) {
        unsigned ty_end = ty + 16 < va_ch ? ty + 16 : va_ch;
        for (unsigned tx = 0; tx < va_cw; tx += 16) {
            unsigned tx_end = tx + 16 < va_cw ? tx + 16 : va_cw;
            for (unsigned y = ty; y < ty_end; y++) {
                unsigned rx = va_ch - 1U - y;
                unsigned col = rx >> 3;
                unsigned char bit = (unsigned char)(1u << (rx & 7u));
                const unsigned *row = va_canvas + (size_t)y * va_cw;
                for (unsigned x = tx; x < tx_end; x++) {
                    if (!(row[x] >> 24)) continue;
                    /* XYBitmap LSBFirst: leftmost pixel is its LSB. */
                    bits[(size_t)x * rb + col] |= bit;
                    count++;
                }
            }
        }
    }
    return count;
}
/* Logical 800x480 canvas -> raw portrait XImage, using 16x16 tiled
 * transpose, uploaded into the backing pixmap (never an unmapped window;
 * XShape bounding clipping also drops drawing into an empty-shaped map).
 * The caller copies the returned raw rect from backing to the mapped
 * window; full uploads are required after every fresh map. */
static int va_upload_canvas(int full, int *rx_out, int *ry_out,
                            unsigned *rw_out, unsigned *rh_out) {
    if (!va_backing || !va_image) return 0;
    int dx0 = 0, dy0 = 0, dx1 = 0, dy1 = 0;
    if (!full) {
        int has = 0;
        if (va_prev_dirty.valid) {
            has = 1;
            dx0 = va_prev_dirty.x0; dy0 = va_prev_dirty.y0;
            dx1 = va_prev_dirty.x1; dy1 = va_prev_dirty.y1;
        }
        if (va_cur_dirty.valid) {
            if (!has) {
                has = 1;
                dx0 = va_cur_dirty.x0; dy0 = va_cur_dirty.y0;
                dx1 = va_cur_dirty.x1; dy1 = va_cur_dirty.y1;
            } else {
                if (va_cur_dirty.x0 < dx0) dx0 = va_cur_dirty.x0;
                if (va_cur_dirty.y0 < dy0) dy0 = va_cur_dirty.y0;
                if (va_cur_dirty.x1 > dx1) dx1 = va_cur_dirty.x1;
                if (va_cur_dirty.y1 > dy1) dy1 = va_cur_dirty.y1;
            }
        }
        if (!has || dx0 >= dx1 || dy0 >= dy1) return 0;
    } else {
        dx1 = (int)va_cw;
        dy1 = (int)va_ch;
    }
    va_prev_dirty = va_cur_dirty;
    int stride = va_image->bytes_per_line;
    char *base = va_image->data;
    const int tile = 16;
    for (int ty = dy0; ty < dy1; ty += tile) {
        int ty_end = ty + tile < dy1 ? ty + tile : dy1;
        for (int tx = dx0; tx < dx1; tx += tile) {
            int tx_end = tx + tile < dx1 ? tx + tile : dx1;
            for (int y = ty; y < ty_end; y++) {
                unsigned rx = va_ch - 1U - (unsigned)y;
                const uint32_t *src = va_canvas + (size_t)y * va_cw;
                for (int x = tx; x < tx_end; x++) {
                    uint32_t *dst = (uint32_t *)(base + (size_t)x * stride) + rx;
                    *dst = src[x];
                }
            }
        }
    }
    int raw_x0 = (int)va_ch - dy1;
    int raw_y0 = dx0;
    unsigned raw_w = (unsigned)(dy1 - dy0);
    unsigned raw_h = (unsigned)(dx1 - dx0);
    XPutImage(va_display, va_backing, va_gc, va_image, raw_x0, raw_y0,
              raw_x0, raw_y0, raw_w, raw_h);
    *rx_out = raw_x0; *ry_out = raw_y0; *rw_out = raw_w; *rh_out = raw_h;
    return 1;
}
static int va_present_canvas(long long now, int panel_blocked) {
    if (!va_shape_ok) return 0;
    if (panel_blocked) {
        va_hide_window();
        return 0;
    }
    /* Before a first map or remap, do a fresh lock probe and tree scan so
     * a panel already open/starting cannot be covered by a stale cache. */
    if (!va_window_mapped &&
        (va_panel_lock_busy() > 0 || va_panel_blocking_ex(now, 1))) {
        va_hide_window();
        return 0;
    }
    if (!va_shape_resources()) {
        static int warned;
        if (!warned) {
            warned = 1;
            va_log("shape mask resources failed");
        }
        return 0;
    }
    /* The mask build itself is the content check: no separate full-canvas
     * pre-scan is needed to decide whether anything is visible. */
    unsigned visible = va_shape_mask_build();
    if (!visible) {
        va_hide_window();
        return 0;
    }
    if (!va_ensure_window()) return 0;
    size_t mask_bytes = (size_t)va_shape_image->bytes_per_line * va_raw_h;
    int shape_changed = !va_shape_committed ||
        memcmp(va_shape_scratch, va_shape_image->data, mask_bytes) != 0;
    int shape_dirty = shape_changed || !va_shape_pixmap_valid;
    int full = !va_window_mapped || va_force_full_upload;
    va_x_error = 0;
    int ux = 0, uy = 0;
    unsigned uw = 0, uh = 0;
    int shape_uploaded = 0;
    if (va_upload_canvas(full, &ux, &uy, &uw, &uh)) {
        if (shape_dirty) {
            if (shape_changed) {
                memcpy(va_shape_image->data, va_shape_scratch, mask_bytes);
                va_shape_committed = 1;
            }
            XPutImage(va_display, va_shape_pixmap, va_shape_gc, va_shape_image,
                      0, 0, 0, 0, va_raw_w, va_raw_h);
            shape_uploaded = 1;
        }
        if (!va_window_mapped) {
            /* Set the real bounding shape and empty input shape once before
             * mapping: background pixmap already holds the current image, so
             * neither first map nor remap shows a black cover. */
            XShapeCombineMask(va_display, va_window, ShapeBounding, 0, 0,
                              va_shape_pixmap, ShapeSet);
            XShapeCombineRectangles(va_display, va_window, ShapeInput, 0, 0,
                                    NULL, 0, ShapeSet, Unsorted);
            XMapWindow(va_display, va_window);
            va_window_mapped = 1;
        } else if (shape_dirty) {
            /* The mask and shape pixmap already hold this exact bitmap for
             * pure-PiP frame updates: skip both upload and shape commit. */
            XShapeCombineMask(va_display, va_window, ShapeBounding, 0, 0,
                              va_shape_pixmap, ShapeSet);
        }
        /* Draw into the mapped window; the bounding shape clips this to the
         * aid pixels, while XPutImage went to the unclipped backing pixmap. */
        if (!full) {
            XCopyArea(va_display, va_backing, va_window, va_gc,
                      ux, uy, uw, uh, ux, uy);
        } else {
            XCopyArea(va_display, va_backing, va_window, va_gc, 0, 0,
                      va_raw_w, va_raw_h, 0, 0);
        }
    }
    XSync(va_display, False);
    if (va_x_error) {
        va_x_error = 0;
        if (shape_uploaded) va_shape_pixmap_valid = 0;
        va_destroy_window();
        return 0;
    }
    if (shape_uploaded) va_shape_pixmap_valid = 1;
    if (va_panel_lock_busy() > 0) {
        va_hide_window();
        return 0;
    }
    va_mapped = 1;
    va_force_redraw = 0;
    va_force_full_upload = 0;
    return 1;
}

/* --------------------------- composition ----------------------------- */
struct va_source_frame {
    const unsigned char *y, *uv;
    unsigned w, h, stride, format;
    unsigned seq_token;
    int rotated; /* lcd plane: frame x -> logical -y, frame y -> logical +x */
    int source;  /* 1 lcd, 2 menu */
    struct va_rect eff; /* logical effective area */
    const struct va_stats *stats;
};
static void va_sample_uv(const struct va_source_frame *f, unsigned x,
                         unsigned y, int *cb, int *cr) {
    unsigned idx;
    if (f->format == 0)
        idx = (y / 2) * f->stride + (x & ~1U);
    else
        idx = y * f->stride + (x & ~1U);
    *cb = (int)f->uv[idx] - 128;
    *cr = (int)f->uv[idx + 1] - 128;
}
static void va_draw_assist(const struct va_prefs *p,
                           const struct va_source_frame *f,
                           const struct va_thumb *thumb) {
    /* Clear only the rows touched by the previous frame. */
    if (va_prev_dirty.valid) {
        size_t span = (size_t)(va_prev_dirty.x1 - va_prev_dirty.x0) *
                      sizeof(unsigned);
        for (int y = va_prev_dirty.y0; y < va_prev_dirty.y1; y++)
            memset(va_canvas + (size_t)y * va_cw + va_prev_dirty.x0, 0, span);
    }
    va_cur_dirty.valid = 0;
    struct va_rect eff = f->eff;
    struct va_rect inner = va_mask_rect(eff, p->mask);
    int show_mask = p->mask && (inner.w < eff.w || inner.h < eff.h);
    int show_ghost = p->ghost && thumb->rgb && thumb->w && thumb->h &&
                     eff.w > 8 && eff.h > 8;
    int show_zebra = p->zebra && f->stats && f->stats->samples &&
                     f->w && f->h && eff.w > 0 && eff.h > 0;
    int show_center = p->center && f->stats && f->stats->center_n &&
                      eff.w > 0 && eff.h > 0;
    int show_pip = p->pip && f->y && f->uv && f->w && f->h &&
                   eff.w > 0 && eff.h > 0;
    int show_any = show_mask || show_ghost || show_zebra || show_center ||
                   show_pip;
    /* Ghost first: previous photo, half-overlaid, under every other aid.
     * The destination is aspect-fitted and centred (a 3:2 photo is never
     * stretched over the whole 720x480 effective area), and the EXIF
     * orientation is applied exactly once in dest->source sampling: the
     * canvas is screen-logical while the decoded pixels are stored
     * (sensor) order, so orientations 5-8 swap the axes here and only
     * here, never a second rotation. */
    if (show_ghost) {
        struct va_rect dest = va_thumb_rect(eff, thumb->w, thumb->h,
                                            thumb->orientation);
        const unsigned *scaled = va_ghost_scale(thumb, dest);
        /* Ordered 4x4 stipple: 110/255 coverage (~43.75%) on depth 24, so
         * the photo is never an opaque full rectangle and the stock frame
         * remains visible between dots. */
        static const unsigned char bayer[4][4] = {
            {0, 8, 2, 10}, {12, 4, 14, 6},
            {3, 11, 1, 9}, {15, 7, 13, 5},
        };
        if (scaled) {
            for (int dy = 0; dy < dest.h; dy++) {
                const unsigned *srow = scaled + (size_t)dy * dest.w;
                for (int dx = 0; dx < dest.w; dx++) {
                    if (va_depth == 24 &&
                        bayer[(unsigned)dy & 3u][(unsigned)dx & 3u] * 255u >=
                            110u * 16u)
                        continue;
                    va_blend_px(dest.x + dx, dest.y + dy, srow[dx]);
                }
            }
        } else {
            /* Allocation failure: keep the original per-pixel draw. */
            for (int dy = 0; dy < dest.h; dy++) {
                for (int dx = 0; dx < dest.w; dx++) {
                    if (va_depth == 24 &&
                        bayer[(unsigned)dy & 3u][(unsigned)dx & 3u] * 255u >=
                            110u * 16u)
                        continue;
                    unsigned sx, sy;
                    va_thumb_sample(thumb->orientation, dx, dy, dest.w,
                                    dest.h, thumb->w, thumb->h, &sx, &sy);
                    const unsigned char *px =
                        thumb->rgb + ((size_t)sy * thumb->w + sx) * 3;
                    va_blend_px(dest.x + dx, dest.y + dy,
                                va_depth == 24
                                    ? VA_ARGB(255, px[0], px[1], px[2])
                                    : va_premult(px[0], px[1], px[2], 110));
                }
            }
        }
    }
    /* Zebra stripes sampled at 2x2 using 16.16 fixed-point stepping
     * instead of per-pixel 64-bit software division on ARMv7. */
    unsigned zebra_pct_x10 = 0;
    if (p->zebra && f->stats && f->stats->samples && f->w && f->h &&
        eff.w > 0 && eff.h > 0) {
        unsigned thr = va_zebra_threshold(p->zebra);
        zebra_pct_x10 = va_percent_x10(
            p->zebra == VA_ZEBRA_99 ? f->stats->clip99 : f->stats->clip95,
            f->stats->samples);
        unsigned white_stripe = va_aid_color(255, 255, 255, 235);
        unsigned black_stripe = va_aid_color(0, 0, 0, 235);
        int drew = 0;
        if (f->rotated) {
            uint32_t lx_step2 = (((uint32_t)eff.w << 16) / f->h) << 1;
            uint32_t ly_step2 = (((uint32_t)eff.h << 16) / f->w) << 1;
            uint32_t ly_start = ((uint32_t)(f->w - 1U) *
                                 (((uint32_t)eff.h << 16) / f->w));
            uint32_t lx_acc = 0;
            for (unsigned fy = 0; fy < f->h; fy += 2, lx_acc += lx_step2) {
                const unsigned char *line = f->y + (size_t)fy * f->stride;
                int lx = eff.x + (int)(lx_acc >> 16);
                if (lx < 0 || lx >= (int)va_cw) continue;
                int draw_x2 = lx + 1 < (int)va_cw;
                uint32_t ly_acc = ly_start;
                for (unsigned fx = 0; fx < f->w; fx += 2) {
                    if (line[fx] >= thr) {
                        int ly = eff.y + (int)(ly_acc >> 16);
                        if (ly >= 0 && ly < (int)va_ch) {
                            unsigned stripe = ((fx + fy) & 2U)
                                ? white_stripe : black_stripe;
                            va_blend_px_raw(lx, ly, stripe);
                            if (draw_x2) va_blend_px_raw(lx + 1, ly, stripe);
                            if (ly + 1 < (int)va_ch) {
                                va_blend_px_raw(lx, ly + 1, stripe);
                                if (draw_x2) va_blend_px_raw(lx + 1, ly + 1, stripe);
                            }
                            drew = 1;
                        }
                    }
                    ly_acc -= ly_step2;
                }
            }
        } else {
            uint32_t lx_step2 = (((uint32_t)eff.w << 16) / f->w) << 1;
            uint32_t ly_step2 = (((uint32_t)eff.h << 16) / f->h) << 1;
            uint32_t ly_acc = 0;
            for (unsigned fy = 0; fy < f->h; fy += 2, ly_acc += ly_step2) {
                const unsigned char *line = f->y + (size_t)fy * f->stride;
                int ly = eff.y + (int)(ly_acc >> 16);
                if (ly < 0 || ly >= (int)va_ch) continue;
                int draw_y2 = ly + 1 < (int)va_ch;
                uint32_t lx_acc = 0;
                for (unsigned fx = 0; fx < f->w; fx += 2, lx_acc += lx_step2) {
                    if (line[fx] >= thr) {
                        int lx = eff.x + (int)(lx_acc >> 16);
                        if (lx >= 0 && lx < (int)va_cw) {
                            unsigned stripe = ((fx + fy) & 2U)
                                ? white_stripe : black_stripe;
                            va_blend_px_raw(lx, ly, stripe);
                            if (draw_y2) va_blend_px_raw(lx, ly + 1, stripe);
                            if (lx + 1 < (int)va_cw) {
                                va_blend_px_raw(lx + 1, ly, stripe);
                                if (draw_y2) va_blend_px_raw(lx + 1, ly + 1, stripe);
                            }
                            drew = 1;
                        }
                    }
                }
            }
        }
        if (drew) va_dirty_mark(eff.x, eff.y, eff.x + eff.w, eff.y + eff.h);
    }
    if (show_mask) {
        unsigned dim = va_aid_color(0, 0, 0, 115);
        va_fill_rect((struct va_rect){eff.x, eff.y, eff.w,
                                      inner.y - eff.y}, dim);
        va_fill_rect((struct va_rect){eff.x, inner.y + inner.h, eff.w,
                                      eff.y + eff.h - (inner.y + inner.h)},
                     dim);
        va_fill_rect((struct va_rect){eff.x, inner.y, inner.x - eff.x,
                                      inner.h}, dim);
        va_fill_rect((struct va_rect){inner.x + inner.w, inner.y,
                                      eff.x + eff.w - (inner.x + inner.w),
                                      inner.h}, dim);
    }
    /* Effective-area border only when at least one real aid is present.
     * Grid and histogram are intentionally absent: stock provides both. */
    if (show_any) {
        unsigned border = va_aid_color(255, 255, 255, 70);
        va_hline(eff.x, eff.y, eff.w, 1, border);
        va_hline(eff.x, eff.y + eff.h - 1, eff.w, 1, border);
        va_vline(eff.x, eff.y, eff.h, 1, border);
        va_vline(eff.x + eff.w - 1, eff.y, eff.h, 1, border);
    }
    /* Highlight badge: threshold and overflow share, numbers only. */
    if (p->zebra && f->stats && f->stats->samples) {
        char text[32];
        snprintf(text, sizeof text, "%u%% %u.%u%%",
                 p->zebra == VA_ZEBRA_99 ? 99U : 95U, zebra_pct_x10 / 10,
                 zebra_pct_x10 % 10);
        va_draw_text(eff.x + 10, eff.y + 8, text, 2,
                     va_aid_color(255, 255, 255, 230));
    }
    /* Centre luma readout (IRE percent of the middle-sixth sample). */
    if (p->center && f->stats && f->stats->center_n) {
        unsigned avg = f->stats->center_sum / f->stats->center_n;
        unsigned pct = (avg * 100 + 127) / 255;
        char text[16];
        snprintf(text, sizeof text, "%u%%", pct);
        int cx = eff.x + eff.w / 2, cy = eff.y + eff.h / 2;
        unsigned tick = va_aid_color(255, 255, 255, 190);
        va_hline(cx - 14, cy, 8, 1, tick);
        va_hline(cx + 7, cy, 8, 1, tick);
        va_vline(cx, cy - 14, 8, 1, tick);
        va_vline(cx, cy + 7, 8, 1, tick);
        va_draw_text(cx - va_text_w(text, 3) / 2, cy - 26, text, 3,
                     va_aid_color(255, 255, 255, 235));
    }
    /* Picture-in-picture check focus (frame required): centre crop of the liveview frame at
     * native pixels, nearest-neighbour enlarged. It magnifies the captured
     * plane, so it is labelled with its source scale only. */
    if (p->pip && f->y && f->uv && f->w && f->h) {
        int pw = 240, ph = 160;
        int bx = eff.x + eff.w - pw - 10, by = eff.y + 10;
        if (bx < eff.x + 4) bx = eff.x + 4;
        /* Crop in displayed (logical) orientation; the LCD plane is stored
         * rotated, so sampling maps logical x to frame y and logical y to
         * frame x in reverse (the same transpose as the zebra overlay). */
        unsigned lw = f->rotated ? f->h : f->w;
        unsigned lh = f->rotated ? f->w : f->h;
        unsigned cw = lw / 3, ch = lh / 3;
        unsigned x0 = (lw - cw) / 2, y0 = (lh - ch) / 2;
        uint32_t sx_step = (cw << 16) / (unsigned)pw;
        uint32_t sy_step = (ch << 16) / (unsigned)ph;
        uint32_t sy_acc = 0;
        unsigned prev_ly = 0;
        int have_prev_row = 0;
        for (int yy = 0; yy < ph; yy++, sy_acc += sy_step) {
            unsigned ly = y0 + (sy_acc >> 16);
            if (ly >= lh) ly = lh - 1;
            unsigned *dst_row = va_canvas + (size_t)(by + yy) * va_cw + bx;
            /* Nearest-neighbour vertical repeat: the row depends only on ly,
             * so reuse the previous output row without resampling it. */
            if (have_prev_row && ly == prev_ly) {
                memcpy(dst_row, dst_row - va_cw,
                       (size_t)pw * sizeof *dst_row);
                continue;
            }
            have_prev_row = 1;
            prev_ly = ly;
            uint32_t sx_acc = 0;
            int have_prev_col = 0;
            unsigned prev_lx = 0;
            unsigned cached_px = 0;
            if (f->rotated) {
                unsigned fx = f->w - 1 - ly;
                for (int xx = 0; xx < pw; xx++, sx_acc += sx_step) {
                    unsigned lx = x0 + (sx_acc >> 16);
                    if (lx >= lw) lx = lw - 1;
                    if (have_prev_col && lx == prev_lx) {
                        dst_row[xx] = cached_px;
                        continue;
                    }
                    int cb, cr;
                    va_sample_uv(f, fx, lx, &cb, &cr);
                    unsigned char rgb[3];
                    va_yuv_to_rgb(f->y[(size_t)lx * f->stride + fx], cb, cr, rgb);
                    cached_px = VA_ARGB(255, rgb[0], rgb[1], rgb[2]);
                    dst_row[xx] = cached_px;
                    prev_lx = lx;
                    have_prev_col = 1;
                }
            } else {
                const unsigned char *y_row = f->y + (size_t)ly * f->stride;
                for (int xx = 0; xx < pw; xx++, sx_acc += sx_step) {
                    unsigned lx = x0 + (sx_acc >> 16);
                    if (lx >= lw) lx = lw - 1;
                    if (have_prev_col && lx == prev_lx) {
                        dst_row[xx] = cached_px;
                        continue;
                    }
                    int cb, cr;
                    va_sample_uv(f, lx, ly, &cb, &cr);
                    unsigned char rgb[3];
                    va_yuv_to_rgb(y_row[lx], cb, cr, rgb);
                    cached_px = VA_ARGB(255, rgb[0], rgb[1], rgb[2]);
                    dst_row[xx] = cached_px;
                    prev_lx = lx;
                    have_prev_col = 1;
                }
            }
        }
        unsigned border = va_aid_color(255, 255, 255, 230);
        va_dirty_mark(bx, by, bx + pw, by + ph);
        va_hline(bx, by, pw, 1, border);
        va_hline(bx, by + ph - 1, pw, 1, border);
        va_vline(bx, by, ph, 1, border);
        va_vline(bx + pw - 1, by, ph, 1, border);
        va_draw_text(bx + 8, by + ph - 18, "1:1", 2,
                     va_aid_color(255, 255, 255, 235));
    }
}
/* Status contract for the settings page: heartbeat_ms is
 * CLOCK_MONOTONIC milliseconds at write time (the same clock as nxui's
 * now_ms() on this device). While alive the daemon rewrites the file
 * every 1000 ms and once more with state=hidden, overlay=hidden,
 * dynamic=off on clean exit, so no stale live numbers survive a normal
 * stop. After a crash/kill the last heartbeat simply ages: readers must
 * treat all numbers as expired once the heartbeat age exceeds 3000 ms.
 * Absent clip/center lines mean no fresh frame, never a zero reading. */
static void va_write_status(const char *state_txt, int source,
                            const struct va_prefs *p,
                            const struct va_stats *st,
                            struct va_rect eff, int overlay_shown,
                            int stock_state, int dynamic_state,
                            long long now_ms) {
    char tmp[sizeof VA_STATUS_PATH + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", VA_STATUS_PATH);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    /* state/source/numbers keep their first-round semantics for the
     * existing settings page (state=live only with a fresh frame);
     * overlay/stock/dynamic are the honest new keys: static aids can be
     * shown with dynamic=unavailable and no numeric lines at all. */
    fprintf(f, "state=%s\n", state_txt);
    fprintf(f, "heartbeat_ms=%lld\n", now_ms);
    fprintf(f, "overlay=%s\n", overlay_shown ? "shown" : "hidden");
    fprintf(f, "stock=%s\n", stock_state > 0 ? "idle"
                             : stock_state < 0 ? "unreadable" : "other");
    fprintf(f, "dynamic=%s\n", dynamic_state > 0 ? "on"
                               : dynamic_state == 0 ? "unavailable" : "off");
    fprintf(f, "source=%s\n", source == 1 ? "lcd" : source == 2 ? "menu" : "none");
    fprintf(f, "mask=%d\nzebra=%d\ncenter=%d\npip=%d\nghost=%d\n",
            p->mask, p->zebra, p->center, p->pip, p->ghost);
    if (st && st->samples) {
        fprintf(f, "clip95_x10=%u\nclip99_x10=%u\nlow_x10=%u\n",
                va_percent_x10(st->clip95, st->samples),
                va_percent_x10(st->clip99, st->samples),
                va_percent_x10(st->low_clip, st->samples));
        if (st->center_n)
            fprintf(f, "center_ire=%u\n",
                    (st->center_sum / st->center_n) * 100 / 255);
    }
    fprintf(f, "eff=%d,%d,%d,%d\n", eff.x, eff.y, eff.w, eff.h);
    if (!fclose(f)) rename(tmp, VA_STATUS_PATH);
    else remove(tmp);
}

int main(int argc, char **argv) {
    if (argc < 2 || argv[1][0] != '/') {
        fprintf(stderr, "usage: view_assist.arm <data-root> [media-root]\n");
        return 64;
    }
    const char *root = argv[1];
    struct nx_perf_tuning tuning;
    nx_perf_load(&tuning,root);
    const char *media_root = argc > 2 ? argv[2] : "/mnt/mmc/DCIM";
    signal(SIGTERM, va_on_signal);
    signal(SIGINT, va_on_signal);
    signal(SIGPIPE, SIG_IGN);
    va_display = XOpenDisplay(NULL);
    if (!va_display) { va_log("no X display"); return 69; }
    XSetErrorHandler(va_on_x_error);
    va_s1_code = XKeysymToKeycode(va_display, XK_Super_L);
    va_s2_code = XKeysymToKeycode(va_display, XK_Super_R);
    if (!va_s1_code || !va_s2_code)
        va_log("S1/S2 keycodes unavailable; shutter gate stays yielded");
    int screen = DefaultScreen(va_display);
    va_raw_w = (unsigned)DisplayWidth(va_display, screen);
    va_raw_h = (unsigned)DisplayHeight(va_display, screen);
    if (!va_raw_w || !va_raw_h) { va_log("empty display geometry"); return 70; }
    va_cw = va_raw_h; /* logical width  = raw height (rotated panel) */
    va_ch = va_raw_w; /* logical height = raw width */
    va_depth = DefaultDepth(va_display, screen);
    if (va_depth != 24 && va_depth != 32) {
        va_log("unsupported depth=%d", va_depth);
        return 70;
    }
    struct va_prefs prefs;
    memset(&prefs, 0, sizeof prefs);
    va_load_prefs(root, &prefs);
    if (!va_shape_init()) {
        /* Without SHAPE 1.1 bounding+input masks, depth 24 has no safe
         * transparency or touch pass-through: stay hidden and exit. */
        va_write_status("hidden", 0, &prefs, NULL,
                        (struct va_rect){0, 0, (int)va_cw, (int)va_ch}, 0, 0,
                        -1, va_now_ms());
        XCloseDisplay(va_display);
        return 0;
    }
    va_image = XCreateImage(va_display,
                            DefaultVisual(va_display, screen), va_depth,
                            ZPixmap, 0, NULL, (unsigned)va_raw_w,
                            (unsigned)va_raw_h, 32, 0);
    if (!va_image || va_image->bits_per_pixel != 32 ||
        va_image->byte_order != LSBFirst) {
        va_log("unsupported XImage path");
        return 70;
    }
    va_image->data = calloc((size_t)va_image->bytes_per_line * va_raw_h, 1);
    va_canvas = calloc((size_t)va_cw * va_ch, sizeof(unsigned));
    va_gc = XCreateGC(va_display, RootWindow(va_display, screen), 0, NULL);
    if (!va_image->data || !va_canvas || !va_gc) {
        va_log("allocation failed");
        return 71;
    }
    va_log("started raw=%ux%u logical=%ux%u depth=%d root=%s", va_raw_w,
           va_raw_h, va_cw, va_ch, va_depth, root);
    struct va_frame_buf fb;
    memset(&fb, 0, sizeof fb);
    struct va_thumb thumb;
    memset(&thumb, 0, sizeof thumb);
    struct va_ghost_watch ghost_watch;
    memset(&ghost_watch, 0, sizeof ghost_watch);
    ghost_watch.fd = -1;
    unsigned long long stamp = va_state_stamp(root);
    unsigned last_token = 0;
    int have_token = 0, parent_waited = 0;
    long long last_status_ms = 0;
    struct va_rect last_eff = {0, 0, 0, 0};
    int last_prefs_key = -1;
    int last_have_frame = 0;
    unsigned last_ghost_version = 0;
    while (!va_stop) {
        long long now = va_now_ms();
        int yield_now = 0;
        XEvent event;
        while (XPending(va_display)) {
            XNextEvent(va_display, &event);
            if (event.xany.window != va_window) continue;
            if (event.type == Expose) {
                if (event.xexpose.count == 0) {
                    va_force_redraw = 1;
                    va_force_full_upload = 1;
                    va_dirty_full();
                }
            } else if (event.type == VisibilityNotify) {
                if (event.xvisibility.state != VisibilityUnobscured) {
                    yield_now = 1;
                } else {
                    va_force_redraw = 1;
                    va_force_full_upload = 1;
                }
            } else if (event.type == DestroyNotify) {
                va_window = None;
                va_window_mapped = 0;
                va_mapped = 0;
            }
        }
        if (yield_now) {
            va_hide_window();
            va_panel_window_invalidate();
            have_token = 0;
            last_prefs_key = -1;
        }
        unsigned long long fresh_stamp = va_state_stamp(root);
        if (fresh_stamp != stamp) {
            stamp = fresh_stamp;
            va_load_prefs(root, &prefs);
            have_token = 0;
            va_force_redraw = 1;
        }
        if (!va_prefs_any(&prefs)) {
            va_log("all aids off, exiting");
            break;
        }
        int stock = va_stock_idle(now);
        int dyn_on = va_prefs_dynamic(&prefs);
        struct va_rect eff = {0, 0, (int)va_cw, (int)va_ch};
        struct va_source_frame frame;
        memset(&frame, 0, sizeof frame);
        int have_frame = 0;
        if (dyn_on && va_poll_lcd(&fb, va_raw_w, va_raw_h, now)) {
            frame.y = fb.data + VA_LCD_HEADER_SIZE;
            frame.uv = fb.data + VA_LCD_HEADER_SIZE +
                       (size_t)fb.video.width * fb.video.height;
            frame.w = fb.video.width;
            frame.h = fb.video.height;
            frame.stride = fb.video.width;
            frame.format = fb.video.format;
            frame.seq_token = fb.completed * 2654435761u ^ fb.sequence;
            frame.rotated = 1;
            frame.source = 1;
            frame.eff = va_raw_to_logical(fb.dest_raw, (int)va_raw_w);
            frame.stats = fb.stats_valid ? &fb.stats : NULL;
            have_frame = 1;
        } else if (dyn_on && va_poll_menu(now, 1)) {
            frame.y = va_menu_y;
            frame.uv = va_menu_uv;
            frame.w = va_menu_w;
            frame.h = va_menu_h;
            frame.stride = NX_MENU_FRAME_W;
            frame.format = 0;
            frame.seq_token = va_menu_seq;
            frame.rotated = 0;
            frame.source = 2;
            struct va_rect full = {0, 0, (int)va_cw, (int)va_ch};
            frame.eff = va_fit_aspect(full, va_menu_w, va_menu_h);
            frame.stats = va_menu_stats_valid ? &va_menu_stats : NULL;
            have_frame = 1;
        } else if (va_menu_map && !dyn_on) {
            /* Dynamic aids just turned off: run one lease-only poll so a
             * held mailbox lease is released. (When dynamic is on but no
             * fresh menu frame exists, the lease must stay held.) */
            (void)va_poll_menu(now, 0);
        }
        if (have_frame) {
            eff = frame.eff;
        } else if (va_poll_lcd_geometry(va_raw_w, va_raw_h, &eff)) {
            /* static aids align to the liveview dest even frameless */
        } else if (last_eff.w > 0) {
            eff = last_eff;
        }
        frame.eff = eff;
        va_ghost_tick(&ghost_watch, &thumb, media_root, now, prefs.ghost);
        int prefs_key = prefs.mask * 10000 + prefs.zebra * 1000 +
                        prefs.center * 10 + prefs.pip * 100000 + prefs.ghost * 1000000;
        int geo_changed = eff.x != last_eff.x || eff.y != last_eff.y ||
                          eff.w != last_eff.w || eff.h != last_eff.h;
        int frame_changed = have_frame &&
            (!have_token || frame.seq_token != last_token);
        int static_changed = geo_changed ||
            prefs_key != last_prefs_key ||
            thumb.version != last_ghost_version ||
            have_frame != last_have_frame || !va_mapped || va_force_redraw;
        int panel_blocked = va_panel_blocking(now);
        int want_show = stock > 0 && va_prefs_any(&prefs) &&
                        !panel_blocked;
        if (want_show) {
            int presented = va_mapped;
            if (static_changed || frame_changed) {
                if (va_force_redraw) {
                    va_canvas_reset();
                    va_force_full_upload = 1;
                }
                va_draw_assist(&prefs, &frame, &thumb);
                va_have_drawn = 1;
                last_token = frame.seq_token;
                have_token = have_frame;
                last_eff = eff;
                last_prefs_key = prefs_key;
                last_ghost_version = thumb.version;
                va_force_redraw = 0;
                presented = va_present_canvas(now, panel_blocked);
            }
            if (presented) {
                parent_waited = 0;
            } else if (!panel_blocked && stock > 0 &&
                       va_window == None) {
                if (++parent_waited > 30) {
                    va_log("no stock parent after retries, exiting");
                    break;
                }
            } else {
                parent_waited = 0;
            }
        } else {
            va_hide_window();
            have_token = 0;
            last_prefs_key = -1;
            va_force_redraw = 1;
            parent_waited = 0;
        }
        last_have_frame = have_frame;
        if (now - last_status_ms >= 1000) {
            last_status_ms = now;
            int dyn_state = !dyn_on ? -1 : have_frame ? 1 : 0;
            va_write_status(have_frame && va_mapped ? "live" : "hidden",
                            have_frame ? frame.source : 0, &prefs,
                            have_frame ? frame.stats : NULL, eff,
                            va_mapped && stock > 0, stock, dyn_state, now);
        }
        long long wait_ms = dyn_on ? (stock > 0 ? tuning.va_dynamic_ms : 500)
                                   : tuning.va_static_ms;
        if (!want_show && stock > 0 && wait_ms > 250) wait_ms = 250;
        fd_set rfds;
        FD_ZERO(&rfds);
        int xfd = ConnectionNumber(va_display);
        FD_SET(xfd, &rfds);
        struct timeval tv;
        tv.tv_sec = (long)(wait_ms / 1000);
        tv.tv_usec = (long)((wait_ms % 1000) * 1000);
        if (select(xfd + 1, &rfds, NULL, NULL, &tv) < 0 && errno != EINTR)
            break;
    }
    va_menu_release();
    if (va_ctx_open) custom_key_context_close(&va_ctx);
    va_ghost_release(&ghost_watch, &thumb);
    {
        /* Final clean-exit status: hidden/off with a fresh heartbeat, so
         * the settings page never shows live numbers from a dead daemon.
         * A SIGKILLed daemon cannot write this; then the heartbeat age
         * (contract above) is the expiry signal instead. */
        struct va_rect fin_eff = last_eff.w > 0
            ? last_eff
            : (struct va_rect){0, 0, (int)va_cw, (int)va_ch};
        va_write_status("hidden", 0, &prefs, NULL, fin_eff, 0, 0, -1,
                        va_now_ms());
    }
    va_hide_window();
    va_destroy_window();
    free(va_shape_scratch);
    va_shape_scratch = NULL;
    if (va_shape_image) {
        free(va_shape_image->data);
        va_shape_image->data = NULL;
        XDestroyImage(va_shape_image);
        va_shape_image = NULL;
    }
    if (va_backing) {
        XFreePixmap(va_display, va_backing);
        va_backing = 0;
    }
    if (va_shape_pixmap) {
        XFreePixmap(va_display, va_shape_pixmap);
        va_shape_pixmap = 0;
    }
    if (va_shape_gc) {
        XFreeGC(va_display, va_shape_gc);
        va_shape_gc = NULL;
    }
    if (va_image) {
        free(va_image->data);
        va_image->data = NULL;
        XDestroyImage(va_image);
        va_image = NULL;
    }
    if (va_gc) {
        XFreeGC(va_display, va_gc);
        va_gc = NULL;
    }
    XSync(va_display, False);
    XCloseDisplay(va_display);
    free(thumb.rgb);
    va_ghost_cache_reset();
    free(fb.data);
    va_log("stopped");
    return 0;
}
