/* focus_ctl: K02 AF-point centring and K03 MF magnification through the
 * stock 1.15 UI key chain (verified in di-camera-app-nx300 and
 * libcapture-fw-slpcam-nx300.so):
 *
 *   internal key 4 = KP_Enter (OK), 12 = KP_Delete (Custom),
 *   8 = Super_L (S1). Capture UI state item 2 lives at 0x4de4d4:
 *   1 = liveview, 10 = AF selection, 18 = playback photo-single.
 *   Liveview OK press (action 1): Is_Kmount_Adaper_Equipped(0) (live
 *   ioctl) true -> UI_Set_Liveview_Enlarge(3) (toggle, ioctl 0x10);
 *   false -> mode-gated entry UI_Set_State(2,10). Selection is also
 *   verified as the CAPPGUISelectionAFState singleton: app-state at
 *   0x4c9c64 == 0x4da09c and its vptr == 0x24e2b8+8 (constructor
 *   0x10466c, getInstance 0x1023d8, guard 0x4da098). Selection Custom
 *   press (action 1) -> UI_Reset_Selection_Af_Position: centre =
 *   (ratio via UI_Change_Display_Ratio(0), box size item 0x30) from
 *   ratio0 {(422,222),(404,204),(386,186),(368,168)},
 *   ratio1 {(380,205),(360,185),(340,165),(320,145)},
 *   ratio2 {(382,222),(364,204),(346,186),(328,168)}, written via
 *   UI_Set_Value(0x2c/0x2d). Value storage (getter 0x1696a0 ->
 *   0x155660 -> ptr fn 0x1570fc, table 0x157120+(id-1)*4): item
 *   0x2c @0x4db01c, 0x2d @0x4db020, 0x30 @0x4db02c, 0x17 @0x4dafa4,
 *   0x3f0 @0x4db53c. Ratio: Value(0x3f0)==0 -> 0, else Value(0x17)
 *   table at 0x1c39b0: 0..7,25->0, 8..16->1, 17..24->2, 26->3,
 *   default (>26) -> 0. Ratio 3 has no centre pair in Reset (it
 *   would write 0,0), so centring refuses ratio 3 and any unreadable
 *   ratio, and read-back must match the exact ratio pair. Selection
 *   OK (key 4) ->
 *   Display_By_Navigation(0x3ed) + Manage_Capture_Menu_Info, whose
 *   save path (menu item 0x2c) calls UI_Save_Selection_Af_Value.
 *   MF enable flag: CLiveviewCommon singleton object at libcapture
 *   bias+0x4a7418 (GetInstance 0x26effc via PIC base bias+0x48d9d8,
 *   guard bias+0x4a7408); byte +0x10 (bias+0x4a7428) is what
 *   GetMFZoomEnable/SetMFZoomEnable (0x26fa18/0x26f338) read/write.
 *
 * Safety shape (serial, fail-closed): one held stock context (unique
 * pid+exe identity+start ticks, custom_key_context) and one locked
 * stock window (unique WM_CLASS di-camera-app window whose
 * _NET_WM_PID == stock pid, checked with the ancestor focus walk;
 * focus is never stolen and there is no largest-window fallback).
 * Identity, window, focus, S1/S2 and target-key occupancy are
 * re-verified before every injection and during every wait. Process
 * restart, window/focus loss, page or playback change, half-press,
 * physical OK/Custom hold, or a state mismatch stops the sequence
 * immediately: no confirm/restore key is ever sent after an abort,
 * and a key already pressed is always paired with its release.
 * Custom is the playback Delete key, so it is only ever injected
 * after ui==10 AND the selection singleton has been verified
 * (application 0x24c0b8, state 0x4da09c, vptr 0x24e2c0).
 * Centring success requires the read-back AF position (items
 * 0x2c/0x2d) to equal the exact centre pair for the read-back
 * ratio and box size. MF zoom: both directions request stock
 * changeState(14), and the enable byte at CLiveviewCommon+0x10
 * flips before the StreamMode reject/path switch, so the byte
 * alone never proves magnification. Success requires the stable
 * post-switch state: cur==7 && next==0 (14/15/20 are transient,
 * next==14 is a deferred pending switch), plus for enter
 * bit==1 && StreamMode==10 && stream ratio in {5,8} &&
 * CManualFocus state==2, or for exit bit==0 && StreamMode!=10
 * && ratio==0 && CManualFocus state==1. A flipped bit with
 * ratio==0/StreamMode!=10 is peak-only (no magnification), a
 * leftover 5/8 ratio after exit is a stale ratio, and any
 * missing field is missing evidence: all report rc 8 with a
 * detail token, never success. The key is only sent from a
 * verified stable pre-state matching the target direction
 * (re-checked on the last fresh read before injection), so a
 * pending switch is never blindly toggled a second time.
 * Anything unverified reports rc 8, never success.
 *
 * Subcommands: status | centre | mf-zoom   (aliases: center)
 * Exit codes: 0 verified ok, 1 delivery failure, 2 unavailable,
 * 3 refused precondition, 4 unexpected/no-enter state,
 * 5 aborted after the centre press, 6 confirm unverified,
 * 7 mf-zoom unavailable (selection restored), 8 unverified
 * (position or MF flag not confirmed), 9 context lost (restart,
 * window/focus, half-press, key held, or serial lock busy),
 * 64 usage.
 *
 * Mock mode (-DNX_FOCUS_MOCK, host builds only): files under
 * $NX_FOCUS_MOCK_DIR: ui_state, recording, cap_run, shutter_held,
 * ok_held, custom_held, window_ok, pid, preview_ok, selection_gui,
 * mf_enable (absent = unavailable), mf_stream, mf_ratio,
 * mf_lv_cur, mf_lv_next, mf_state (absent = unavailable),
 * pos_x, pos_y, box_size,
 * centre_x/centre_y (applied to pos on a KP_Delete injection),
 * transitions ("<KeySym> <from> <to> [mf] [win] [shutter] [pid]
 * [mf_stream] [mf_ratio] [lv_cur] [lv_next] [mf_state]",
 * "-" keeps a field), events.log ("key=<name> ui=<before>").
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <errno.h>

struct focus_status {
    long ui_state, cap_run, recording;
    long pos_x, pos_y, box_size, mf_enable;
    long mf_stream, mf_ratio, mf_lv_cur, mf_lv_next, mf_state;
    long val17, val3f0;
    int pid, preview_ok, selection_ok, mf_available, pos_available;
    int mf_stream_ok, mf_ratio_ok, mf_lv_ok, mf_state_ok;
    int ratio_values_ok;
};
/* Pure _NET_WM_PID reply validation (host-tested via the mock
 * pidprop-test subcommand): XGetWindowProperty returns Success with
 * type None when the atom exists but the window has no such property,
 * and that must never pass as a pid match. Require a real XA_CARDINAL
 * reply: format 32, count 1, remaining 0, non-NULL value equal to pid. */
static int focus_pid_property_ok(int call_ok, int type_is_cardinal,
                                 int format, unsigned long count,
                                 unsigned long remaining,
                                 const unsigned long *value,
                                 unsigned long pid) {
    return call_ok && type_is_cardinal && format == 32 && count == 1 &&
        remaining == 0 && value != NULL && *value == pid;
}
/* Pure focus-chain validation: owned[i] says window i (starting at the
 * focused window, ending at the stock window) is stock-owned (stock
 * WM_CLASS or a strict _NET_WM_PID match). A MOD panel child of the
 * stock window (Metol-NX300M) is neither, so a focus chain through it
 * is rejected even though the stock window is its ancestor. */
static int focus_focus_chain_ok(const int *owned, int count) {
    if (count <= 0) return 0;
    for (int i = 0; i < count; i++)
        if (!owned[i]) return 0;
    return 1;
}
#ifdef NX_FOCUS_MOCK
/* Host-only assertions for the pure window validators above. */
static int run_pidprop_test(void) {
    int checks = 0, failures = 0;
    unsigned long pid = 4242, other = 9999;
    const struct { int call_ok, cardinal, format; unsigned long count, remaining;
                   const unsigned long *value; unsigned long want_pid; int expect; } cases[] = {
        {1,0,0,0,0,NULL,4242,0},      /* Success + type None: absent */
        {1,0,32,1,0,&pid,4242,0},     /* wrong type */
        {1,1,8,1,0,&pid,4242,0},      /* format 8 */
        {1,1,32,0,0,NULL,4242,0},     /* empty */
        {1,1,32,2,0,&pid,4242,0},     /* count 2 */
        {1,1,32,1,1,&pid,4242,0},     /* remaining > 0 */
        {1,1,32,1,0,NULL,4242,0},     /* NULL value */
        {0,1,32,1,0,&pid,4242,0},     /* call failed */
        {1,1,32,1,0,&pid,4242,1},     /* exact match */
        {1,1,32,1,0,&other,4242,0},   /* wrong pid */
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        checks++;
        if (focus_pid_property_ok(cases[i].call_ok, cases[i].cardinal,
                cases[i].format, cases[i].count, cases[i].remaining,
                cases[i].value, cases[i].want_pid) != cases[i].expect)
            failures++;
    }
    static const int chain_mod[2] = {0,1}, chain_stock[2] = {1,1};
    static const int chain_one[1] = {1}, chain_foreign[1] = {0};
    static const int chain_mid[3] = {1,0,1};
    checks += 5;
    if (focus_focus_chain_ok(chain_mod, 2)) failures++;
    if (!focus_focus_chain_ok(chain_stock, 2)) failures++;
    if (!focus_focus_chain_ok(chain_one, 1)) failures++;
    if (focus_focus_chain_ok(chain_foreign, 1)) failures++;
    if (focus_focus_chain_ok(chain_mid, 3)) failures++;
    printf("pidprop checks=%d failures=%d\n", checks, failures);
    return failures ? 1 : 0;
}
#endif
static int focus_serial_lock(const char *path) {
    int fd = open(path, O_CREAT|O_RDWR|O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX|LOCK_NB) < 0) { close(fd); return -2; }
    return fd;
}

#ifdef NX_FOCUS_MOCK
static const char *mock_dir(void) {
    const char *dir = getenv("NX_FOCUS_MOCK_DIR");
    if (!dir || !*dir) return NULL;
    const char *on = getenv("NX_FOCUS_MOCK");
    return on && !strcmp(on, "1") ? dir : NULL;
}
static int mock_path(char *out, size_t size, const char *name) {
    const char *dir = mock_dir();
    if (!dir) return 0;
    return snprintf(out, size, "%s/%s", dir, name) < (int)size;
}
static int mock_read_long(const char *name, long *value) {
    char path[512];
    if (!mock_path(path, sizeof path, name)) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    long v;
    int ok = fscanf(f, "%ld", &v) == 1;
    fclose(f);
    if (ok) *value = v;
    return ok;
}
static long mock_long_or(const char *name, long fallback) {
    long v;
    return mock_read_long(name, &v) ? v : fallback;
}
static void mock_write_long(const char *name, long v) {
    char path[512];
    if (!mock_path(path, sizeof path, name)) return;
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "%ld\n", v);
    fclose(f);
}
static int mock_status(struct focus_status *st) {
    /* Race fixture: flip_at/flip_* (if present) apply a mid-sequence
     * external state change on the Nth status read, simulating a
     * page switch between the caller's last verified read and the
     * inject-time re-read. Counter lives in the `reads` file. */
    {
        long reads = mock_long_or("reads", 0) + 1;
        long flip_at;
        mock_write_long("reads", reads);
        if (mock_read_long("flip_at", &flip_at) && reads == flip_at) {
            long v;
            if (mock_read_long("flip_ui", &v)) mock_write_long("ui_state", v);
            if (mock_read_long("flip_selection", &v)) mock_write_long("selection_gui", v);
            if (mock_read_long("flip_pos_x", &v)) mock_write_long("pos_x", v);
            if (mock_read_long("flip_pos_y", &v)) mock_write_long("pos_y", v);
            if (mock_read_long("flip_recording", &v)) mock_write_long("recording", v);
            if (mock_read_long("flip_mf_enable", &v)) mock_write_long("mf_enable", v);
            if (mock_read_long("flip_mf_stream", &v)) mock_write_long("mf_stream", v);
            if (mock_read_long("flip_mf_ratio", &v)) mock_write_long("mf_ratio", v);
            if (mock_read_long("flip_mf_lv_cur", &v)) mock_write_long("mf_lv_cur", v);
            if (mock_read_long("flip_mf_lv_next", &v)) mock_write_long("mf_lv_next", v);
            if (mock_read_long("flip_mf_state", &v)) mock_write_long("mf_state", v);
            char path[512];
            if (mock_path(path, sizeof path, "flip_at")) remove(path);
        }
    }
    memset(st, 0, sizeof *st);
    if (!mock_read_long("ui_state", &st->ui_state)) return 0;
    st->recording = mock_long_or("recording", 0);
    st->cap_run = mock_long_or("cap_run", 0);
    st->pid = (int)mock_long_or("pid", 4242);
    st->preview_ok = (int)mock_long_or("preview_ok", 1);
    st->selection_ok = (int)mock_long_or("selection_gui", 0) &&
        (int)mock_long_or("application_ok", 1);
    st->mf_available = mock_read_long("mf_enable", &st->mf_enable) &&
        (st->mf_enable == 0 || st->mf_enable == 1);
    st->mf_stream = st->mf_ratio = st->mf_lv_cur = st->mf_lv_next =
        st->mf_state = -1;
    st->mf_stream_ok = mock_read_long("mf_stream", &st->mf_stream);
    st->mf_ratio_ok = mock_read_long("mf_ratio", &st->mf_ratio);
    st->mf_lv_ok = mock_read_long("mf_lv_cur", &st->mf_lv_cur) &&
        mock_read_long("mf_lv_next", &st->mf_lv_next);
    st->mf_state_ok = mock_read_long("mf_state", &st->mf_state);
    st->val17 = mock_long_or("val_17", 0);
    st->val3f0 = mock_long_or("val_3f0", 0);
    st->ratio_values_ok = mock_long_or("ratio_unavailable", 0) == 0;
    st->pos_available = mock_read_long("pos_x", &st->pos_x) &&
        mock_read_long("pos_y", &st->pos_y) &&
        mock_read_long("box_size", &st->box_size);
    return 1;
}
static int mock_idle(const struct focus_status *st) {
    return st->preview_ok && st->ui_state == 1 && !(st->cap_run & 0x200) &&
        st->recording == 0;
}
static int mock_window_ok(void) {
    return mock_long_or("window_ok", 1) != 0;
}
static int mock_shutter_clear(void) {
    return mock_long_or("shutter_held", 0) == 0;
}
static int mock_key_free(const char *name) {
    return mock_long_or(name, 0) == 0;
}
static int mock_inject(const char *keyname) {
    struct focus_status st;
    if (!mock_status(&st)) return 0;
    char path[512];
    if (mock_path(path, sizeof path, "events.log")) {
        FILE *f = fopen(path, "a");
        if (f) { fprintf(f, "key=%s ui=%ld\n", keyname, st.ui_state); fclose(f); }
    }
    if (!strcmp(keyname, "KP_Delete")) {
        long cx, cy;
        if (mock_read_long("centre_x", &cx) && mock_read_long("centre_y", &cy)
            && mock_path(path, sizeof path, "centre_x")) {
            mock_write_long("pos_x", cx);
            mock_write_long("pos_y", cy);
        }
    }
    if (mock_path(path, sizeof path, "transitions")) {
        FILE *f = fopen(path, "r");
        if (f) {
            char line[512];
            while (fgets(line, sizeof line, f)) {
                char name[64], tok[12][32];
                int n = 0;
                /* Parse up to 12 whitespace tokens manually. */
                char *save = NULL;
                char *word = strtok_r(line, " \t\r\n", &save);
                while (word && n < 12) { snprintf(tok[n], sizeof tok[n], "%s", word); n++; word = strtok_r(NULL, " \t\r\n", &save); }
                (void)name;
                if (n < 3 || strcmp(tok[0], keyname)) continue;
                if (strtol(tok[1], NULL, 10) != st.ui_state) continue;
                mock_write_long("ui_state", strtol(tok[2], NULL, 10));
                if (n > 3 && strcmp(tok[3], "-")) mock_write_long("mf_enable", strtol(tok[3], NULL, 10));
                if (n > 4 && strcmp(tok[4], "-")) mock_write_long("window_ok", strtol(tok[4], NULL, 10));
                if (n > 5 && strcmp(tok[5], "-")) mock_write_long("shutter_held", strtol(tok[5], NULL, 10));
                if (n > 6 && strcmp(tok[6], "-")) mock_write_long("pid", strtol(tok[6], NULL, 10));
                if (n > 7 && strcmp(tok[7], "-")) mock_write_long("mf_stream", strtol(tok[7], NULL, 10));
                if (n > 8 && strcmp(tok[8], "-")) mock_write_long("mf_ratio", strtol(tok[8], NULL, 10));
                if (n > 9 && strcmp(tok[9], "-")) mock_write_long("mf_lv_cur", strtol(tok[9], NULL, 10));
                if (n > 10 && strcmp(tok[10], "-")) mock_write_long("mf_lv_next", strtol(tok[10], NULL, 10));
                if (n > 11 && strcmp(tok[11], "-")) mock_write_long("mf_state", strtol(tok[11], NULL, 10));
                break;
            }
            fclose(f);
        }
    }
    return 1;
}
static void mock_sleep_ms(long ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) && errno == EINTR) {
    }
}
static int focus_inject_ok(void) { return mock_inject("KP_Enter"); }
static int focus_inject_custom(void) { return mock_inject("KP_Delete"); }

#else /* real X11 + stock-memory mode */

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include "remote/custom_key_context.h"

extern Bool XTestFakeKeyEvent(Display *, unsigned int, Bool, unsigned long);

static Display *nx_display;
static Window nx_window;
static KeyCode nx_ok_code, nx_custom_code, nx_s1_code, nx_s2_code;
static struct custom_key_context nx_context;
static unsigned long nx_capture_bias;
static int nx_capture_bias_ok;

static int focus_idle(const struct focus_status *st) {
    return st->preview_ok && st->ui_state == 1 && !(st->cap_run & 0x200) &&
        st->recording == 0;
}
static int focus_capture_bias_find(int pid) {
    char path[64], line[512];
    snprintf(path, sizeof path, "/proc/%d/maps", pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        if (!strstr(line, "libcapture-fw-slpcam-nx300.so")) continue;
        char *dash = strchr(line, '-');
        char *space = strchr(line, ' ');
        if (!dash || !space) continue;
        /* offset field follows the perms token: start-end perms offset. */
        char *p = space + 1;
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
        char *off_end = NULL;
        unsigned long offset = strtoul(p, &off_end, 16);
        if (offset != 0) continue;
        nx_capture_bias = strtoul(line, NULL, 16);
        found = nx_capture_bias != 0;
        break;
    }
    fclose(f);
    return found;
}
/* MF magnification readback beyond the enable byte (all offsets
 * verified in the stock 1.15 libcapture ELF; bias = libcapture
 * load base, mapping identity checked in focus_open):
 *   CLiveviewCommon object bias+0x4a7418: +0x08 StreamMode (int),
 *     +0x10 MFZoomEnable byte. 10 = MFZoom path; 3..9 is the
 *     checkModeForRestartEnable reject range (bit already flipped,
 *     no path switch follows).
 *   CLiveview inline object bias+0x4a9884 (guard bias+0x4a986c):
 *     +0x34 curState, +0x38 nextState. Stable liveview is cur==7 &&
 *     next==0; 14/15/20 are transient switch states and next==14
 *     is a deferred pending switch.
 *   CManualFocus m_pInstance bias+0x4a7288 (pointer variable):
 *     object +4 state (1 = off/cancelled, 2 = Start/active).
 *   Stream ratio at stream object +0x54 (int). Preferred root:
 *     CCapCoreDataStrg::m_pInstance variable bias+0x4a4fec (the
 *     stream is that object itself, getVideoStream returns this).
 *     Cross-check root: CLiveviewPathListMFZoom inline object
 *     bias+0x4a9954 (guard bias+0x4a9950), +0x18 pathctrl ->
 *     +0x8 stream. When both roots yield a stream they must be
 *     the same object or the ratio is not trusted.
 * Each field is reported with its own *_ok flag; mf_available
 * keeps its original meaning (guard + strict 0/1 enable byte).
 * Nothing is written to stock memory. */
static int focus_mf_read(struct focus_status *st) {
    unsigned char guard = 0, flag = 0;
    st->mf_available = 0;
    st->mf_enable = -1;
    st->mf_stream = st->mf_ratio = st->mf_lv_cur = st->mf_lv_next =
        st->mf_state = -1;
    st->mf_stream_ok = st->mf_ratio_ok = st->mf_lv_ok =
        st->mf_state_ok = 0;
    if (!nx_capture_bias_ok) return 0;
    if (!custom_key_context_read(&nx_context,
            (uint32_t)(nx_capture_bias + 0x4a7408UL), &guard, 1) || !guard)
        return 0;
    if (!custom_key_context_read(&nx_context,
            (uint32_t)(nx_capture_bias + 0x4a7428UL), &flag, 1))
        return 0;
    if (flag > 1) return 0; /* enable byte is a strict bool in stock */
    st->mf_enable = flag;
    st->mf_available = 1;
    {
        uint32_t v = 0;
        if (custom_key_context_read(&nx_context,
                (uint32_t)(nx_capture_bias + 0x4a7420UL), &v, 4)) {
            st->mf_stream = (long)(int32_t)v;
            st->mf_stream_ok = 1;
        }
    }
    {
        unsigned char lv_guard = 0;
        uint32_t cur = 0, next = 0;
        if (custom_key_context_read(&nx_context,
                (uint32_t)(nx_capture_bias + 0x4a986cUL), &lv_guard, 1) &&
            lv_guard &&
            custom_key_context_read(&nx_context,
                (uint32_t)(nx_capture_bias + 0x4a98b8UL), &cur, 4) &&
            custom_key_context_read(&nx_context,
                (uint32_t)(nx_capture_bias + 0x4a98bcUL), &next, 4)) {
            st->mf_lv_cur = (long)(int32_t)cur;
            st->mf_lv_next = (long)(int32_t)next;
            st->mf_lv_ok = 1;
        }
    }
    {
        uint32_t mf_ptr = 0, state = 0;
        if (custom_key_context_read(&nx_context,
                (uint32_t)(nx_capture_bias + 0x4a7288UL), &mf_ptr, 4) &&
            mf_ptr &&
            custom_key_context_read(&nx_context, mf_ptr + 4, &state, 4)) {
            st->mf_state = (long)(int32_t)state;
            st->mf_state_ok = 1;
        }
    }
    {
        uint32_t strg = 0, mfz_stream = 0, stream_obj = 0, ratio = 0;
        unsigned char mfz_guard = 0;
        uint32_t pathctrl = 0;
        (void)custom_key_context_read(&nx_context,
            (uint32_t)(nx_capture_bias + 0x4a4fecUL), &strg, 4);
        if (custom_key_context_read(&nx_context,
                (uint32_t)(nx_capture_bias + 0x4a9950UL), &mfz_guard, 1) &&
            mfz_guard &&
            custom_key_context_read(&nx_context,
                (uint32_t)(nx_capture_bias + 0x4a996cUL), &pathctrl, 4) &&
            pathctrl)
            (void)custom_key_context_read(&nx_context,
                pathctrl + 8, &mfz_stream, 4);
        if (!strg || !mfz_stream || strg == mfz_stream) {
            stream_obj = strg ? strg : mfz_stream;
            if (stream_obj &&
                custom_key_context_read(&nx_context,
                    stream_obj + 0x54, &ratio, 4)) {
                st->mf_ratio = (long)(int32_t)ratio;
                st->mf_ratio_ok = 1;
            }
        }
        /*else: the two roots disagree on the stream object, so the
         * ratio field is not trusted (mf_ratio_ok stays 0). */
    }
    return 1;
}
static int focus_read_status(struct focus_status *st) {
    uint32_t application=0, state=0, preview=0, run=0, sel_vptr=0;
    unsigned char recording=1;
    memset(st, 0, sizeof *st);
    st->pos_x = st->pos_y = st->box_size = -1;
    if (!nx_context.fd) return 0;
    int ok = custom_key_context_identity(&nx_context) &&
        custom_key_context_read(&nx_context, 0x4c9c5c, &application, 4) &&
        custom_key_context_read(&nx_context, 0x4c9c64, &state, 4) &&
        custom_key_context_read(&nx_context, 0x4de4d4, (uint32_t *)&st->ui_state, 4) &&
        custom_key_context_read(&nx_context, 0x4de4d8, &run, 4) &&
        custom_key_context_recording(&nx_context, &recording) &&
        custom_key_context_identity(&nx_context);
    if (!ok) return 0;
    st->cap_run = run;
    st->recording = recording;
    st->pid = nx_context.pid;
    st->preview_ok = application == 0x24c0b8 && state == 0x4c9f04 &&
        custom_key_context_read(&nx_context, 0x4c9f04, &preview, 4) &&
        preview == 0x24c838;
    st->selection_ok = application == 0x24c0b8 && state == 0x4da09c &&
        custom_key_context_read(&nx_context, 0x4da09c, &sel_vptr, 4) &&
        sel_vptr == 0x24e2c0;
    {
        uint32_t x=0, y=0, box=0, v17=0, v3f0=0;
        st->pos_available =
            custom_key_context_read(&nx_context, 0x4db01c, &x, 4) &&
            custom_key_context_read(&nx_context, 0x4db020, &y, 4) &&
            custom_key_context_read(&nx_context, 0x4db02c, &box, 4) &&
            custom_key_context_identity(&nx_context);
        if (st->pos_available) {
            st->pos_x = x; st->pos_y = y; st->box_size = box;
        }
        st->ratio_values_ok =
            custom_key_context_read(&nx_context, 0x4dafa4, &v17, 4) &&
            custom_key_context_read(&nx_context, 0x4db53c, &v3f0, 4) &&
            custom_key_context_identity(&nx_context);
        if (st->ratio_values_ok) {
            st->val17 = v17; st->val3f0 = v3f0;
        }
    }
    focus_mf_read(st);
    return custom_key_context_identity(&nx_context);
}
static int focus_window_class(Window window) {
    XClassHint hint;
    int match = 0;
    if (XGetClassHint(nx_display, window, &hint)) {
        match = (hint.res_name && (!strcmp(hint.res_name, "di-camera-app") ||
                                   !strcmp(hint.res_name, "di-camera-app-nx300"))) ||
                (hint.res_class && (!strcmp(hint.res_class, "di-camera-app") ||
                                    !strcmp(hint.res_class, "di-camera-app-nx300")));
        if (hint.res_name) XFree(hint.res_name);
        if (hint.res_class) XFree(hint.res_class);
    }
    return match;
}
static void focus_find_windows(Window root, int depth, Window *found,
                               unsigned *count) {
    if (depth > 4) return;
    Window returned, parent, *children = NULL;
    unsigned number = 0;
    if (!XQueryTree(nx_display, root, &returned, &parent, &children, &number))
        return;
    for (unsigned i = 0; i < number; i++) {
        XWindowAttributes attributes;
        if (!XGetWindowAttributes(nx_display, children[i], &attributes) ||
            attributes.map_state != IsViewable) continue;
        if (focus_window_class(children[i])) { *found = children[i]; (*count)++; }
        else focus_find_windows(children[i], depth + 1, found, count);
    }
    if (children) XFree(children);
}
static int focus_window_pid_ok(Window window) {
    Atom property = XInternAtom(nx_display, "_NET_WM_PID", True);
    if (property == None) return 0;
    Atom type = None; int format = 0; unsigned long count = 0, remaining = 0;
    unsigned char *value = NULL;
    int call_ok = XGetWindowProperty(nx_display, window, property, 0, 1, False,
                                     XA_CARDINAL, &type, &format, &count,
                                     &remaining, &value) == Success;
    /* Success with type None means the property is absent: reject.
     * Only a complete XA_CARDINAL/32/1/0 reply is dereferenced. */
    int ok = focus_pid_property_ok(call_ok, type == XA_CARDINAL, format,
                                   count, remaining,
                                   (const unsigned long *)value,
                                   (unsigned long)nx_context.pid);
    if (value) XFree(value);
    return ok;
}
static int focus_window_focused(Window window) {
    Window focus; int revert;
    XGetInputFocus(nx_display, &focus, &revert);
    /* Legal stock focus only: climb from the focused window to the
     * stock window, requiring every window on the path (including any
     * intermediate child) to be stock-owned by class or strict pid.
     * A MOD panel child (Metol-NX300M, no stock class/pid) in the
     * chain rejects the whole focus instead of masquerading as
     * liveview focus. Focus is never stolen to fix this. */
    int owned[16]; int n = 0;
    for (unsigned i = 0; i < 16; i++) {
        if (focus == None || focus == PointerRoot ||
            focus == DefaultRootWindow(nx_display)) return 0;
        owned[n++] = focus_window_class(focus) || focus_window_pid_ok(focus);
        if (focus == window) return focus_focus_chain_ok(owned, n);
        Window root, parent, *children = NULL; unsigned count;
        if (!XQueryTree(nx_display, focus, &root, &parent, &children, &count))
            return 0;
        if (children) XFree(children);
        focus = parent;
    }
    return 0;
}
static int focus_window_ok(void) {
    XWindowAttributes attributes;
    return nx_window != None &&
        XGetWindowAttributes(nx_display, nx_window, &attributes) &&
        attributes.map_state == IsViewable &&
        focus_window_class(nx_window) &&
        focus_window_pid_ok(nx_window) &&
        focus_window_focused(nx_window);
}
static int focus_key_held(KeyCode code) {
    char held[32];
    XQueryKeymap(nx_display, held);
    return !!((unsigned char)held[code>>3] & (1u<<(code&7)));
}
static int focus_shutter_clear(void) {
    return !focus_key_held(nx_s1_code) && !focus_key_held(nx_s2_code);
}
static int focus_key_free(const char *name) {
    KeyCode code = !strcmp(name, "ok_held") ? nx_ok_code : nx_custom_code;
    return !focus_key_held(code);
}
static int focus_keycode(const char *name, KeyCode *code) {
    KeySym sym = XStringToKeysym(name);
    if (!sym) return 0;
    KeyCode kc = XKeysymToKeycode(nx_display, sym);
    if (!kc) return 0;
    int width;
    KeySym *mapping = XGetKeyboardMapping(nx_display, kc, 1, &width);
    if (!mapping) return 0;
    KeySym level0 = width > 0 ? mapping[0] : 0;
    XFree(mapping);
    if (level0 != sym) return 0;
    *code = kc;
    return 1;
}
static int focus_open(void) {
    memset(&nx_context, 0, sizeof nx_context);
    nx_context.fd = -1;
    if (!custom_key_context_open(&nx_context)) {
        fprintf(stderr, "focus_ctl: stock context unavailable\n");
        return 0;
    }
    nx_display = XOpenDisplay(NULL);
    if (!nx_display) {
        fprintf(stderr, "focus_ctl: XOpenDisplay failed errno=%d\n", errno);
        custom_key_context_close(&nx_context);
        return 0;
    }
    if (!focus_keycode("KP_Enter", &nx_ok_code) ||
        !focus_keycode("KP_Delete", &nx_custom_code) ||
        !focus_keycode("Super_L", &nx_s1_code) ||
        !focus_keycode("Super_R", &nx_s2_code) ||
        nx_ok_code == nx_custom_code || nx_s1_code == nx_s2_code) {
        fprintf(stderr, "focus_ctl: stock keycodes unavailable\n");
        goto fail;
    }
    {
        Window found = None; unsigned count = 0;
        focus_find_windows(DefaultRootWindow(nx_display), 0, &found, &count);
        if (count != 1 || found == None || !focus_window_pid_ok(found)) {
            fprintf(stderr, "focus_ctl: stock window not unique (count=%u)\n",
                    count);
            goto fail;
        }
        nx_window = found;
    }
    nx_capture_bias_ok = focus_capture_bias_find(nx_context.pid);
    if (nx_capture_bias_ok) {
        /* Mapping identity: PIC word and GetMFZoomEnable entry bytes
         * at the bias must match the extracted 1.15 ELF exactly, or
         * the MF byte is never trusted (and mf-zoom never sends). */
        static const unsigned char mf_code[16] = {
            0x04,0xb0,0x2d,0xe5, 0x00,0xb0,0x8d,0xe2,
            0x0c,0xd0,0x4d,0xe2, 0x08,0x00,0x0b,0xe5 };
        uint32_t pic = 0;
        unsigned char code[16];
        if (!custom_key_context_read(&nx_context,
                (uint32_t)(nx_capture_bias + 0x26f0c8UL), &pic, 4) ||
            pic != 0x21e9c8 ||
            !custom_key_context_read(&nx_context,
                (uint32_t)(nx_capture_bias + 0x26fa18UL), code, 16) ||
            memcmp(code, mf_code, 16))
            nx_capture_bias_ok = 0;
    }
    return 1;
fail:
    XCloseDisplay(nx_display);
    nx_display = NULL;
    custom_key_context_close(&nx_context);
    return 0;
}
static int focus_inject(KeyCode code) {
    int ok = XTestFakeKeyEvent(nx_display, code, True, 0) != 0;
    XSync(nx_display, False);
    if (!ok) return 0;
    struct timespec ts = {0, 120000000L};
    while (nanosleep(&ts, &ts) && errno == EINTR) {
    }
    ok = XTestFakeKeyEvent(nx_display, code, False, 0) != 0;
    XSync(nx_display, False);
    /* Paired release: retry the up edge so a pressed synthetic key is
     * never left down after a failed delivery. */
    for (int i = 0; !ok && i < 3; i++) {
        ok = XTestFakeKeyEvent(nx_display, code, False, 0) != 0;
        XSync(nx_display, False);
    }
    return ok;
}
static int focus_inject_ok(void) { return focus_inject(nx_ok_code); }
static int focus_inject_custom(void) { return focus_inject(nx_custom_code); }
static void focus_sleep_ms(long ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) && errno == EINTR) {
    }
}

#endif /* NX_FOCUS_MOCK */

struct focus_ops {
    int (*status)(struct focus_status *st);
    int (*idle)(const struct focus_status *st);
    int (*window_ok)(void);
    int (*shutter_clear)(void);
    int (*key_free)(const char *name); /* "ok_held" | "custom_held" */
    void (*sleep_ms)(long ms);
};
#ifdef NX_FOCUS_MOCK
static const struct focus_ops ops = {
    mock_status, mock_idle, mock_window_ok, mock_shutter_clear,
    mock_key_free, mock_sleep_ms
};
#else
static const struct focus_ops ops = {
    focus_read_status, focus_idle, focus_window_ok, focus_shutter_clear,
    focus_key_free, focus_sleep_ms
};
#endif

/* Centre pairs verified in UI_Reset_Selection_Af_Position:
 * [ratio][box_size] = (x, y). */
static const long focus_centre[3][4][2] = {
    {{422,222},{404,204},{386,186},{368,168}},
    {{380,205},{360,185},{340,165},{320,145}},
    {{382,222},{364,204},{346,186},{328,168}}
};
/* UI_Change_Display_Ratio(0) reproduced from its verified control
 * flow: Value(0x3f0)==0 -> 0; else Value(0x17) via table 0x1c39b0
 * (0..7,25->0, 8..16->1, 17..24->2, 26->3, default ->0). Returns -1
 * when the values could not be read, 3 for the pair-less ratio. */
static int focus_ratio_of(const struct focus_status *st) {
    if (!st->ratio_values_ok) return -1;
    if (st->val3f0 == 0) return 0;
    long v = st->val17;
    if (v < 0 || v > 26) return 0;
    if (v <= 7 || v == 25) return 0;
    if (v <= 16) return 1;
    if (v <= 24) return 2;
    return 3;
}
static int focus_pos_centered(const struct focus_status *st, int ratio) {
    if (ratio < 0 || ratio > 2 || !st->pos_available ||
        st->box_size < 0 || st->box_size > 3) return 0;
    return st->pos_x == focus_centre[ratio][st->box_size][0] &&
        st->pos_y == focus_centre[ratio][st->box_size][1];
}

/* MF stable-state predicates over one status read. 14 is never a
 * stable cur: both directions request changeState(14), which
 * passes through 15 (and 20 on a map change) before settling at
 * cur==7, and may instead sit deferred in next==14. Enter needs
 * the MFZoom path (StreamMode 10) with a freshly written stream
 * ratio of 5 or 8; exit needs that path gone and the ratio
 * cleared (a leftover 5/8 after the bit clears is the previous
 * path's stale ratio, kept until the exit restart clears it).
 * Peak-only (bit on, ratio 0, StreamMode!=10, CManualFocus
 * state 1) satisfies neither direction: stock shows focus-peak
 * highlighting without any magnification. */
static int mf_all_ok(const struct focus_status *st) {
    return st->mf_available && st->mf_stream_ok && st->mf_ratio_ok &&
        st->mf_lv_ok && st->mf_state_ok;
}
static int mf_ratio_mag(const struct focus_status *st) {
    return st->mf_ratio == 5 || st->mf_ratio == 8;
}
static int mf_stable_on(const struct focus_status *st) {
    return mf_all_ok(st) && st->mf_enable == 1 && st->mf_lv_cur == 7 &&
        st->mf_lv_next == 0 && st->mf_stream == 10 &&
        mf_ratio_mag(st) && st->mf_state == 2;
}
static int mf_stable_off(const struct focus_status *st, int allow_initial) {
    return mf_all_ok(st) && st->mf_enable == 0 && st->mf_lv_cur == 7 &&
        st->mf_lv_next == 0 && st->mf_stream != 10 &&
        st->mf_ratio == 0 &&
        (st->mf_state == 1 || (allow_initial && st->mf_state == 0));
}
/* Verified pre-state from which the OK toggle may be sent toward
 * the opposite direction. State 0 is the never-toggled off state
 * (Toggle promotes it through Start); after any Cancel the off
 * state is 1. Anything pending, stale, peak-only or inconsistent
 * must not be blind-toggled. */
static int mf_pre_ok(const struct focus_status *st) {
    return mf_stable_off(st, 1) || mf_stable_on(st);
}
static int mf_post_ok(const struct focus_status *st, int want_on) {
    return want_on ? mf_stable_on(st) : mf_stable_off(st, 0);
}
static const char *mf_pending_detail(const struct focus_status *st) {
    return (st->mf_lv_cur == 14 || st->mf_lv_cur == 15 ||
            st->mf_lv_cur == 20 || st->mf_lv_next != 0) ? "pending" :
            "incomplete";
}
/* Why a read does not satisfy the wanted post-toggle direction
 * (or, with want_on taken from the current bit, why a pre-state
 * is not sendable). Detail tokens: no-toggle, pending,
 * stale-ratio, peak-only, inconsistent, incomplete,
 * evidence-missing. */
static const char *mf_detail(const struct focus_status *st, int want_on,
                             int is_post) {
    if (!mf_all_ok(st)) return "evidence-missing";
    if (is_post && st->mf_enable != (want_on ? 1 : 0)) return "no-toggle";
    if (st->mf_lv_cur != 7 || st->mf_lv_next != 0)
        return mf_pending_detail(st);
    if (!is_post) {
        if (st->mf_enable == 0) {
            if (st->mf_stream == 10 || st->mf_ratio != 0)
                return "stale-ratio";
            if (st->mf_state != 0 && st->mf_state != 1)
                return "inconsistent";
            return "incomplete";
        }
        if (st->mf_stream == 10 && mf_ratio_mag(st) && st->mf_state != 2)
            return "inconsistent";
        if (st->mf_stream != 10 && st->mf_ratio == 0 && st->mf_state == 1)
            return "peak-only";
        return "incomplete";
    }
    if (want_on) {
        if (st->mf_stream != 10 && st->mf_ratio == 0 && st->mf_state == 1)
            return "peak-only";
        if (st->mf_stream == 10 && mf_ratio_mag(st) && st->mf_state != 2)
            return "inconsistent";
        return "incomplete";
    }
    if (st->mf_stream == 10 || mf_ratio_mag(st)) return "stale-ratio";
    if (st->mf_state != 1) return "inconsistent";
    return "incomplete";
}
enum { WAIT_REACHED=0, WAIT_STILL, WAIT_OTHER, WAIT_UNAVAILABLE, WAIT_CONTEXT };
static long locked_pid = -1;
/* One poll of the held stock context: identity (pid) unchanged, the
 * locked window still focused, no shutter stage held. */
static int poll_context(struct focus_status *st) {
    if (!ops.status(st)) return WAIT_UNAVAILABLE;
    if (locked_pid >= 0 && st->pid != locked_pid) return WAIT_CONTEXT;
    if (!ops.window_ok()) return WAIT_CONTEXT;
    if (!ops.shutter_clear()) return WAIT_CONTEXT;
    return WAIT_REACHED;
}
/* Poll for ui==target with full context re-verification each pass. */
static int wait_ui(unsigned int from, unsigned int target, long timeout_ms,
                   unsigned int *observed) {
    long waited = 0;
    for (;;) {
        struct focus_status st;
        int w = poll_context(&st);
        if (w != WAIT_REACHED) return w;
        *observed = (unsigned int)st.ui_state;
        if (st.ui_state == (long)target) return WAIT_REACHED;
        if (st.ui_state != (long)from) return WAIT_OTHER;
        if (waited >= timeout_ms) return WAIT_STILL;
        ops.sleep_ms(50);
        waited += 50;
    }
}
/* Verify ui stays at `value` (and selection GUI holds) for the whole
 * window. Returns 1 stayed, 0 changed (observed set), -1 unavailable,
 * -2 context lost. */
static int wait_stay_selection(long window_ms, unsigned int *observed) {
    long waited = 0;
    for (;;) {
        struct focus_status st;
        int w = poll_context(&st);
        if (w == WAIT_UNAVAILABLE) return -1;
        if (w == WAIT_CONTEXT) return -2;
        *observed = (unsigned int)st.ui_state;
        if (st.ui_state != 10 || !st.selection_ok) return 0;
        if (waited >= window_ms) return 1;
        ops.sleep_ms(50);
        waited += 50;
    }
}
static int do_status(void) {
    struct focus_status st;
    locked_pid = -1;
    if (!ops.status(&st)) {
        printf("status ok=0 result=unavailable\n");
        return 2;
    }
    printf("status ok=1 pid=%d ui_state=%ld cap_run=%ld busy=%ld "
           "recording=%ld preview=%d selection=%d window=%d "
           "pos=%ld,%ld box=%ld mf_available=%d mf_enable=%ld "
           "mf_stream=%ld mf_ratio=%ld mf_lv_cur=%ld mf_lv_next=%ld "
           "mf_state=%ld mf_avail=%d/%d/%d/%d/%d mf_stable=%d "
           "ratio=%d val17=%ld val3f0=%ld\n",
           st.pid, st.ui_state, st.cap_run, (st.cap_run >> 9) & 1L,
           st.recording, st.preview_ok, st.selection_ok,
           ops.window_ok(), st.pos_x, st.pos_y, st.box_size,
           st.mf_available, st.mf_enable, st.mf_stream, st.mf_ratio,
           st.mf_lv_cur, st.mf_lv_next, st.mf_state, st.mf_available,
           st.mf_stream_ok, st.mf_ratio_ok, st.mf_lv_ok, st.mf_state_ok,
           mf_pre_ok(&st), focus_ratio_of(&st),
           st.val17, st.val3f0);
    return 0;
}
/* Preconditions for an injecting action. Returns 0 when capture-idle
 * with window, shutter and both target keys free; the exit code to
 * print otherwise (2 unavailable, 3 refused, 9 context). */
static int precondition(const char *what, struct focus_status *st) {
    if (!ops.status(st)) {
        printf("%s ok=0 result=unavailable stage=precondition\n", what);
        return 2;
    }
    locked_pid = st->pid;
    if (!ops.idle(st)) {
        printf("%s ok=0 result=refused stage=precondition ui_state=%ld "
               "recording=%ld busy=%ld preview=%d\n",
               what, st->ui_state, st->recording,
               (st->cap_run >> 9) & 1L, st->preview_ok);
        return 3;
    }
    if (!ops.window_ok()) {
        printf("%s ok=0 result=refused stage=window ui_state=%ld\n",
               what, st->ui_state);
        return 9;
    }
    if (!ops.shutter_clear() || !ops.key_free("ok_held") ||
        !ops.key_free("custom_held")) {
        printf("%s ok=0 result=refused stage=key-held ui_state=%ld\n",
               what, st->ui_state);
        return 3;
    }
    return 0;
}
enum focus_stage { FOCUS_STAGE_ENTER, FOCUS_STAGE_CUSTOM,
                     FOCUS_STAGE_CONFIRM, FOCUS_STAGE_RESTORE,
                     FOCUS_STAGE_MF_ENTER };
/* Last-read gate: the stage's real UI constraint is evaluated on the
 * status read taken here, after every earlier check, immediately
 * before the key is sent. A page switch to playback, a lost
 * selection GUI, or (for confirm) a moved AF position since the
 * read-back verification therefore sends zero keys. Selection stages
 * require ui==10 + selection singleton, never the capture-idle
 * (ui==1) predicate, which only the enter stage uses. The MF enter
 * stage additionally requires the fresh read to still be the verified
 * stable pre-state in the same direction (mf_enable unchanged), so
 * the context-sensitive OK key is never sent from a pending,
 * stale-ratio, peak-only or evidence-missing state. */
static int inject_checked(const char *what, const char *stage, int stage_kind,
                          int custom, int ratio_before, long box_before,
                          long mf_before, struct focus_status *st) {
    if (!ops.status(st) || st->pid != locked_pid) {
        printf("%s ok=0 result=unavailable stage=%s\n", what, stage);
        return 2;
    }
    if (!ops.window_ok() || !ops.shutter_clear() ||
        !ops.key_free(custom ? "custom_held" : "ok_held") ||
        st->recording != 0) {
        printf("%s ok=0 result=context-lost stage=%s ui_state=%ld\n",
               what, stage, st->ui_state);
        return 9;
    }
    int stage_ok;
    switch (stage_kind) {
    case FOCUS_STAGE_ENTER:
        stage_ok = ops.idle(st);
        break;
    case FOCUS_STAGE_MF_ENTER:
        stage_ok = ops.idle(st) && st->mf_enable == mf_before &&
            mf_pre_ok(st);
        break;
    case FOCUS_STAGE_CONFIRM:
        stage_ok = st->ui_state == 10 && st->selection_ok &&
            !(st->cap_run & 0x200) && focus_ratio_of(st) == ratio_before &&
            st->box_size == box_before && focus_pos_centered(st, ratio_before);
        break;
    default: /* CUSTOM and RESTORE: valid AF selection only */
        stage_ok = st->ui_state == 10 && st->selection_ok &&
            !(st->cap_run & 0x200);
        break;
    }
    if (!stage_ok) {
        printf("%s ok=0 result=context-lost stage=%s ui_state=%ld "
               "selection=%d pos=%ld,%ld ratio=%d\n",
               what, stage, st->ui_state, st->selection_ok,
               st->pos_x, st->pos_y, focus_ratio_of(st));
        return 9;
    }
    int ok = custom ? focus_inject_custom() : focus_inject_ok();
    if (!ok) {
        printf("%s ok=0 result=delivery-failed stage=%s\n", what, stage);
        return 1;
    }
    return 0;
}
static int do_centre(void) {
    struct focus_status st;
    unsigned int observed = 1;
    int rc = precondition("centre", &st);
    if (rc) return rc;
    int ratio_before = focus_ratio_of(&st);
    if (ratio_before < 0 || ratio_before > 2) {
        printf("centre ok=0 result=ratio-unavailable stage=precondition "
               "ratio=%d val17=%ld val3f0=%ld\n",
               ratio_before, st.val17, st.val3f0);
        return 3;
    }
    long pos_before_x = st.pos_x, pos_before_y = st.pos_y, box_before = st.box_size;
    int pos_before_known = st.pos_available;
    rc = inject_checked("centre", "enter", FOCUS_STAGE_ENTER, 0, ratio_before, box_before, -1, &st);
    if (rc) return rc;
    int w = wait_ui(1, 10, 1500, &observed);
    if (w == WAIT_UNAVAILABLE) {
        printf("centre ok=0 result=unavailable stage=enter\n");
        return 2;
    }
    if (w == WAIT_CONTEXT) {
        printf("centre ok=0 result=context-lost stage=enter ui_state=%u\n", observed);
        return 9;
    }
    if (w != WAIT_REACHED) {
        printf("centre ok=0 result=%s stage=enter ui_state=%u\n",
               w == WAIT_STILL ? "no-enter" : "unexpected-state", observed);
        return 4;
    }
    /* ui==10 alone is not enough: the selection GUI singleton must hold
     * before Custom (the playback Delete key) is ever injected. */
    {
        struct focus_status now;
        int have = ops.status(&now);
        if (!have || now.ui_state != 10 || !now.selection_ok) {
            printf("centre ok=0 result=selection-gui-unverified stage=enter ui_state=%ld selection=%d\n",
                   have ? now.ui_state : -1L, have ? now.selection_ok : 0);
            return 4;
        }
        st = now;
    }
    rc = inject_checked("centre", "custom", FOCUS_STAGE_CUSTOM, 1, ratio_before, box_before, -1, &st);
    if (rc) return rc;
    int stayed = wait_stay_selection(500, &observed);
    if (stayed != 1) {
        if (stayed < 0) {
            printf("centre ok=0 result=%s stage=custom ui_state=%u\n",
                   stayed == -2 ? "context-lost" : "unavailable", observed);
            return stayed == -2 ? 9 : 2;
        }
        printf("centre ok=0 result=aborted-after-centre-press stage=custom ui_state=%u\n",
               observed);
        return 5;
    }
    /* Read-back: position must equal the exact centre pair for the
     * precondition ratio and the unchanged box size; a ratio or box
     * change mid-sequence is unverified, never success. */
    {
        struct focus_status now;
        if (!ops.status(&now)) {
            printf("centre ok=0 result=unavailable stage=readback\n");
            return 2;
        }
        st = now;
    }
    if (!pos_before_known || st.box_size != box_before ||
        focus_ratio_of(&st) != ratio_before ||
        !focus_pos_centered(&st, ratio_before)) {
        printf("centre ok=0 result=reset-unverified stage=readback "
               "pos=%ld,%ld box=%ld ratio=%d before=%ld,%ld\n",
               st.pos_x, st.pos_y, st.box_size, focus_ratio_of(&st),
               pos_before_x, pos_before_y);
        return 8;
    }
    rc = inject_checked("centre", "confirm", FOCUS_STAGE_CONFIRM, 0, ratio_before, box_before, -1, &st);
    if (rc) return rc;
    w = wait_ui(10, 1, 1500, &observed);
    if (w == WAIT_REACHED) {
        printf("centre ok=1 result=centered ui_state=1 pos=%ld,%ld box=%ld ratio=%d\n",
               st.pos_x, st.pos_y, st.box_size, ratio_before);
        return 0;
    }
    printf("centre ok=0 result=%s stage=confirm ui_state=%u pos=%ld,%ld box=%ld\n",
           w == WAIT_UNAVAILABLE ? "unavailable" :
           w == WAIT_CONTEXT ? "context-lost" : "confirm-unverified",
           observed, st.pos_x, st.pos_y, st.box_size);
    return w == WAIT_UNAVAILABLE ? 2 : w == WAIT_CONTEXT ? 9 : 6;
}
static int do_mf_zoom(void) {
    struct focus_status st;
    unsigned int observed = 1;
    int rc = precondition("mf-zoom", &st);
    if (rc) return rc;
    if (!st.mf_available) {
        /* Mapping identity or the 0/1 enable byte could not be
         * verified: the enlarge key is never sent. */
        printf("mf-zoom ok=0 result=mf-unverified stage=precondition "
               "mf_available=0\n");
        return 8;
    }
    long mf_before = st.mf_enable;
    int want_on = mf_before == 0;
    if (!mf_pre_ok(&st)) {
        /* Not a verified stable pre-state (pending switch, stale
         * ratio, peak-only, inconsistent, or a field unreadable):
         * the context-sensitive OK key is never sent, so a toggle
         * already in flight is never blindly reversed and the
         * selection branch is never entered from a bad state. */
        printf("mf-zoom ok=0 result=mf-unverified stage=precondition "
               "ui_state=%ld mf_before=%ld mf_after=%ld stream=%ld "
               "ratio=%ld lv_cur=%ld lv_next=%ld mf_state=%ld "
               "avail=%d/%d/%d/%d/%d detail=%s\n",
               st.ui_state, mf_before, st.mf_enable, st.mf_stream,
               st.mf_ratio, st.mf_lv_cur, st.mf_lv_next, st.mf_state,
               st.mf_available, st.mf_stream_ok, st.mf_ratio_ok,
               st.mf_lv_ok, st.mf_state_ok,
               mf_detail(&st, want_on, 0));
        return 8;
    }
    rc = inject_checked("mf-zoom", "enter", FOCUS_STAGE_MF_ENTER, 0, -1, -1, mf_before, &st);
    if (rc) return rc;
    int w = wait_ui(1, 10, 800, &observed);
    if (w == WAIT_UNAVAILABLE) {
        printf("mf-zoom ok=0 result=unavailable stage=enter\n");
        return 2;
    }
    if (w == WAIT_CONTEXT) {
        printf("mf-zoom ok=0 result=context-lost stage=enter ui_state=%u\n", observed);
        return 9;
    }
    if (w == WAIT_OTHER) {
        printf("mf-zoom ok=0 result=unexpected-state stage=enter ui_state=%u\n", observed);
        return 4;
    }
    if (w == WAIT_REACHED) {
        struct focus_status now;
        int have = ops.status(&now);
        if (!have || !now.selection_ok) {
            printf("mf-zoom ok=0 result=selection-gui-unverified stage=enter ui_state=%ld\n",
                   have ? now.ui_state : -1L);
            return 4;
        }
        /* Stock took the selection branch: confirm-exit untouched. */
        rc = inject_checked("mf-zoom", "restore", FOCUS_STAGE_RESTORE, 0, -1, -1, -1, &st);
        if (rc) return rc;
        w = wait_ui(10, 1, 1500, &observed);
        if (w == WAIT_REACHED) {
            printf("mf-zoom ok=0 result=unavailable-selection-restored ui_state=1\n");
            return 7;
        }
        printf("mf-zoom ok=0 result=%s stage=restore ui_state=%u\n",
               w == WAIT_UNAVAILABLE ? "unavailable" :
               w == WAIT_CONTEXT ? "context-lost" : "confirm-unverified", observed);
        return w == WAIT_UNAVAILABLE ? 2 : w == WAIT_CONTEXT ? 9 : 6;
    }
    /* ui stayed 1: only the stable post-switch state proves the
     * toggle. The enable byte flips before the StreamMode/path
     * switch, so bit==target alone (or a timeout, or the key having
     * been sent) is never success; the OK key is never re-sent.
     * Half-press exit is stock behaviour and is never injected or
     * blocked here: a held shutter only aborts the wait as
     * context-lost, sending no further keys. */
    {
        long waited = 0;
        struct focus_status last = st;
        for (;;) {
            struct focus_status now;
            int pw = poll_context(&now);
            if (pw == WAIT_UNAVAILABLE) {
                printf("mf-zoom ok=0 result=unavailable stage=mf-readback\n");
                return 2;
            }
            if (pw == WAIT_CONTEXT) {
                printf("mf-zoom ok=0 result=context-lost stage=mf-readback ui_state=%ld\n",
                       now.ui_state);
                return 9;
            }
            last = now;
            if (now.ui_state == 10) {
                printf("mf-zoom ok=0 result=unexpected-state stage=mf-readback ui_state=10\n");
                return 4;
            }
            if (now.ui_state != 1) {
                printf("mf-zoom ok=0 result=unexpected-state stage=mf-readback ui_state=%ld\n",
                       now.ui_state);
                return 4;
            }
            if (mf_post_ok(&now, want_on)) {
                printf("mf-zoom ok=1 result=toggle-verified ui_state=1 "
                       "mf_before=%ld mf_after=%ld stream=%ld ratio=%ld "
                       "lv_cur=%ld lv_next=%ld mf_state=%ld\n",
                       mf_before, now.mf_enable, now.mf_stream,
                       now.mf_ratio, now.mf_lv_cur, now.mf_lv_next,
                       now.mf_state);
                return 0;
            }
            if (waited >= 3000) break;
            ops.sleep_ms(50);
            waited += 50;
        }
        printf("mf-zoom ok=0 result=mf-unverified stage=mf-readback "
               "ui_state=%ld mf_before=%ld mf_after=%ld stream=%ld "
               "ratio=%ld lv_cur=%ld lv_next=%ld mf_state=%ld "
               "avail=%d/%d/%d/%d/%d detail=%s\n",
               last.ui_state, mf_before, last.mf_enable, last.mf_stream,
               last.mf_ratio, last.mf_lv_cur, last.mf_lv_next,
               last.mf_state, last.mf_available, last.mf_stream_ok,
               last.mf_ratio_ok, last.mf_lv_ok, last.mf_state_ok,
               mf_detail(&last, want_on, 1));
    }
    return 8;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: focus_ctl status|centre|mf-zoom\n");
        return 64;
    }
    int is_status = !strcmp(argv[1], "status");
    int is_centre = !strcmp(argv[1], "centre") || !strcmp(argv[1], "center");
    int is_mf = !strcmp(argv[1], "mf-zoom");
#ifdef NX_FOCUS_MOCK
    int is_pidprop = !strcmp(argv[1], "pidprop-test");
#else
    int is_pidprop = 0;
#endif
    if (!is_status && !is_centre && !is_mf && !is_pidprop) {
        fprintf(stderr, "usage: focus_ctl status|centre|mf-zoom\n");
        return 64;
    }
    (void)is_pidprop;
#ifdef NX_FOCUS_MOCK
    if (!mock_dir()) {
        fprintf(stderr, "focus_ctl(mock): NX_FOCUS_MOCK_DIR unset or "
                        "NX_FOCUS_MOCK!=1\n");
        return 64;
    }
    if (!strcmp(argv[1], "pidprop-test")) return run_pidprop_test();
    if (!is_status) {
        char lockpath[512];
        int lockfd = -1;
        if (mock_path(lockpath, sizeof lockpath, "focus.lock")) {
            lockfd = focus_serial_lock(lockpath);
            if (lockfd < 0) {
                printf("%s ok=0 result=busy\n", is_centre ? "centre" : "mf-zoom");
                return 9;
            }
        }
        (void)lockfd;
    }
    if (is_status) return do_status();
    return is_centre ? do_centre() : do_mf_zoom();
#else
    if (!focus_open()) return is_status ? 2 : 1;
    int rc;
    if (is_status) {
        rc = do_status();
    } else {
        int lockfd = focus_serial_lock("/var/run/nx300m-focus.lock");
        if (lockfd < 0) {
            printf("%s ok=0 result=busy\n", is_centre ? "centre" : "mf-zoom");
            rc = 9;
        } else {
            rc = is_centre ? do_centre() : do_mf_zoom();
            (void)lockfd;
        }
    }
    if (nx_display) XCloseDisplay(nx_display);
    custom_key_context_close(&nx_context);
    return rc;
#endif
}
