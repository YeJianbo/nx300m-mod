/* interval_shutter: synthetic stock shutter edges + read-only capture
 * status for the in-camera intervalometer (I02) and B-gate timer (I03).
 *
 * Safety model follows mod/metol/focus_ctl.c (K02/K03): one locked
 * context (unique stock pid via custom_key_context identity, which
 * fences exe inode + /proc start ticks) and one locked stock window
 * (unique WM_CLASS di-camera-app window whose _NET_WM_PID is a
 * strict XA_CARDINAL/32/1/0 reply equal to the stock pid; focus is
 * legal only when every window from the focused window up to the
 * stock window is stock-owned by class or that strict pid, so a
 * MOD panel or foreign child holding focus never counts).
 * Focus is NEVER stolen: no focus-setting call and no
 * largest-window fallback. Identity, window, GUI state
 * (capture-idle: preview singleton, ui_state==1, cap_run bit 0x200
 * clear, not recording - custom_key_context_ready_capture_idle) and
 * physical key occupancy (XQueryKeymap) are re-verified before every
 * synthetic press and polled during the S1->S2 wait. Losing any of
 * them, or SIGTERM/SIGINT, aborts before the next press; keys this
 * process already pressed are always paired with their release
 * (S2 up, then S1 up). After our own S1, only the capture-idle fields
 * above are re-checked - the stock half-press exposure/AF lock bits
 * in cap_run do not block S2; the 0x200 busy bit still must be clear.
 *
 * Cross-process holds (I03 down1/down2 issued by separate helper
 * invocations) are fenced by a ledger file owned by the caller token
 * ($NX_INTERVAL_OWNER, set by interval.sh to the daemon pid). A key
 * entry is "<owner>:r" (reserved: granted, edge not sent yet),
 * "<owner>:p" (pressed), or a bare "<owner>" legacy entry treated
 * as pressed. Grant is all-or-nothing and never disturbs a live
 * entry (another owner's, another key's, or this owner's older
 * hold); an unreliable ledger read or a failed ledger write
 * (tmp+rename, error checked) refuses before any edge is sent.
 * Only entries this invocation recorded are ever cleared:
 * reservations on abort, pressed entries only after the matching
 * release edge is delivered. A failed release keeps the entry so
 * the same owner can retry via up1/up2/release-all; up1/up2/
 * release-all only ever release keys the ledger attributes to
 * that owner, and release order is always S2 then S1: S1 is held
 * back until this owner's S2 is fully released (edge delivered
 * and entry cleared), and a reserved (":r", never confirmed
 * pressed) entry is revoked without a release edge. A serial
 * flock guards each invocation (a whole tap sequence holds it).
 * Physical keys held by the user are never pressed over and never
 * released by us.
 *
 * B-gate press gate: real-mode down1/down2 refuse with rc 77 unless
 * this binary was built with -DNX_INTERVAL_BULB_VERIFIED (not set in
 * the shipped build; stock Bulb hold/release semantics are still
 * unverified). Releases stay available so cleanup pairing always
 * works. The host mock build (-DNX_INTERVAL_MOCK) exercises the same
 * sequence logic against files; it is never the camera binary.
 *
 * Mock files under $NX_INTERVAL_MOCK_DIR: mock_status (ui_state=,
 * cap_run=, recording=, preview_ok=, window_ok=, pid=; required),
 * phys_s1/phys_s2 (physical key held), after_down1 (key=value fields
 * materialised into mock_status right after a down1 edge, simulating
 * a context change during the AF wait), keys (server keymap ledger
 * S1=/S2=), keys.ledger, events.log, create_after (tap write-back
 * simulator, as before).
 *
 * LCD panel light (I01, lcd=off): `lcd on|off|recover|probe` drives
 * only the panel light through the stock device node
 * /dev/d4_lcd_panel_manager (ioctl _IO('l',5)=0x6c05 on / _IO('l',6)=
 * 0x6c06 off, the chain UI_Operate_Lcd_Panel -> device_set_lcd_panel
 * -> OEM_sys_set_lcd_panel_light in libslp_devman_plugin.so, verified
 * in the 1.15 disassembly; the node string is present in the plugin).
 * This never touches DP power or the power timers. Ownership is a
 * ledger file (lcd.ledger) holding the caller's LCD token
 * ($NX_INTERVAL_LCD_OWNER, else $NX_INTERVAL_OWNER): `off` writes
 * the ledger (tmp+rename, error checked) BEFORE darkening and rolls
 * it back if the ioctl fails, so a dark panel always has a
 * recoverable owner and a failed ledger write never darkens. The
 * daemon token is pid:startticks:boot_id; a plain pid token keeps
 * the legacy dead-pid check, and a non-pid token is never stale.
 * off refuses while another live owner holds the panel dark,
 * on refuses unless the ledger names the caller, recover acts only
 * when the ledger owner is that caller or a verified-dead daemon
 * (pid reused with different start ticks counts as dead, so a
 * successor is never mistaken for the predecessor), so one task
 * never overwrites or lights another user's panel choice. Hardware
 * behaviour of the ioctls is NOT yet verified on a real panel.
 *
 * Subcommands: tap [af_ms] | down1 | down2 | up1 | up2 | release-all |
 *              status | lcd on|off|recover|probe
 * Exit codes: 0 ok, 1 delivery/ioctl failed, 2 unavailable,
 * 3 refused precondition (busy/recording/ui/key-held/ledger/not-owned),
 * 9 context lost / cancelled / serial lock busy, 64 usage,
 * 77 bulb press gate closed (real build only).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <errno.h>

static volatile sig_atomic_t nx_cancel;
static void on_cancel_signal(int sig) {
    (void)sig;
    nx_cancel = 1;
}
static void install_cancel_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_cancel_signal;
    sa.sa_flags = 0; /* no SA_RESTART: sleeps must wake on cancel */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
}
static void sleep_slice_ms(long ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

struct ish_status {
    int pid;
    long ui_state, cap_run, recording, preview_ok, window_ok;
    long s1_held, s2_held;
};
static int snapshot_idle(const struct ish_status *st) {
    /* Capture-idle fields only: safe to re-check after our own S1,
     * whose exposure/AF lock bits must not block S2. */
    return st->preview_ok && st->ui_state == 1 &&
           !(st->cap_run & 0x200) && st->recording == 0;
}

/* ---------------- shared ledger / lock helpers ---------------- */
static char nx_lock_path[512], nx_ledger_path[512], nx_owner[128];
static char nx_lcd_owner[160];
static char nx_dir[512];
static int nx_lock_fd = -1;
static void ledger_paths(const char *dir) {
    snprintf(nx_dir, sizeof nx_dir, "%.480s", dir);
    snprintf(nx_lock_path, sizeof nx_lock_path, "%.480s/helper.lock", dir);
    snprintf(nx_ledger_path, sizeof nx_ledger_path, "%.480s/keys.ledger", dir);
    const char *owner = getenv("NX_INTERVAL_OWNER");
    if (owner && *owner)
        snprintf(nx_owner, sizeof nx_owner, "%s", owner);
    else
        snprintf(nx_owner, sizeof nx_owner, "%ld", (long)getpid());
    {
        const char *lcd_owner = getenv("NX_INTERVAL_LCD_OWNER");
        if (lcd_owner && *lcd_owner)
            snprintf(nx_lcd_owner, sizeof nx_lcd_owner, "%s", lcd_owner);
        else
            snprintf(nx_lcd_owner, sizeof nx_lcd_owner, "%s", nx_owner);
    }
}
static int serial_lock(void) {
    nx_lock_fd = open(nx_lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (nx_lock_fd < 0) return -1;
    if (flock(nx_lock_fd, LOCK_EX | LOCK_NB) < 0) {
        close(nx_lock_fd);
        nx_lock_fd = -1;
        return -2;
    }
    return 0;
}
static void serial_unlock(void) {
    if (nx_lock_fd >= 0) {
        flock(nx_lock_fd, LOCK_UN);
        close(nx_lock_fd);
        nx_lock_fd = -1;
    }
}
/* Ledger values: "" (free), "<owner>" (legacy pressed),
 * "<owner>:r" (reserved), "<owner>:p" (pressed). Owner tokens
 * ending in ":r"/":p" are therefore reserved syntax. */
static void ledger_split(const char *value, char *owner, size_t owner_n,
                         char *state) {
    owner[0] = 0;
    *state = 0;
    if (!value || !*value) return;
    const char *colon = strrchr(value, ':');
    if (colon > value && colon[1] && !colon[2] &&
        (colon[1] == 'r' || colon[1] == 'p')) {
        snprintf(owner, owner_n, "%.*s", (int)(colon - value), value);
        *state = colon[1];
    } else {
        snprintf(owner, owner_n, "%s", value);
        *state = 'p'; /* legacy bare owner: pressed */
    }
}
/* 0 ok (a missing ledger is an empty one), -1 unreliable read:
 * unreadable file, read error, over-long or duplicated key line.
 * Callers must not press, release, or clear anything on -1. */
static int ledger_read(char *s1, size_t s1n, char *s2, size_t s2n) {
    s1[0] = s2[0] = 0;
    FILE *f = fopen(nx_ledger_path, "r");
    if (!f) return errno == ENOENT ? 0 : -1;
    char line[256];
    int seen1 = 0, seen2 = 0, bad = 0;
    while (fgets(line, sizeof line, f)) {
        if (!strchr(line, '\n') && !feof(f)) { bad = 1; break; }
        if (!strncmp(line, "S1=", 3)) {
            if (seen1) { bad = 1; break; }
            seen1 = 1;
            snprintf(s1, s1n, "%.*s", (int)s1n - 1, line + 3);
        } else if (!strncmp(line, "S2=", 3)) {
            if (seen2) { bad = 1; break; }
            seen2 = 1;
            snprintf(s2, s2n, "%.*s", (int)s2n - 1, line + 3);
        }
    }
    if (ferror(f)) bad = 1;
    fclose(f);
    if (bad) return -1;
    s1[strcspn(s1, "\r\n")] = 0;
    s2[strcspn(s2, "\r\n")] = 0;
    return 0;
}
/* 0 ok, -1 write/close/rename failure (original ledger intact:
 * the new content lands via a sibling tmp file + rename, like
 * the LCD ledger). */
static int ledger_write(const char *s1, const char *s2) {
    char tmp_path[560];
    if (snprintf(tmp_path, sizeof tmp_path, "%s.tmp.%ld", nx_ledger_path,
                 (long)getpid()) >= (int)sizeof tmp_path)
        return -1;
    FILE *f = fopen(tmp_path, "w");
    if (!f) return -1;
    int bad = (*s1 && fprintf(f, "S1=%s\n", s1) < 0) ||
              (*s2 && fprintf(f, "S2=%s\n", s2) < 0) ||
              fflush(f) != 0 || ferror(f);
    if (fclose(f) != 0) bad = 1;
    if (bad) { unlink(tmp_path); return -1; }
    if (rename(tmp_path, nx_ledger_path) != 0) { unlink(tmp_path); return -1; }
    return 0;
}
static int ledger_owner_stale(const char *owner) {
    /* Numeric owner tokens are pids (daemon or a past helper process);
     * a dead owner's entry is reclaimable. Live owners never are. */
    if (!*owner) return 0;
    char *end = NULL;
    long pid = strtol(owner, &end, 10);
    if (!end || *end || pid <= 1) return 0;
    return kill((pid_t)pid, 0) < 0 && errno == ESRCH;
}
/* Reserve the requested keys for nx_owner (all-or-nothing).
 * 1 granted (requested keys now recorded ":r", other keys kept
 * unless stale), 0 refused (a live entry blocks a requested key;
 * the file is left exactly as found), -1 unreliable (read or
 * write failed; nothing was recorded). A live entry blocks even
 * this owner's own older hold: re-requesting a held key is a
 * refusal, never a silent takeover or clear. */
static int ledger_grant(int s1, int s2) {
    char v1[160], v2[160], o1[128], o2[128], st1, st2;
    if (ledger_read(v1, sizeof v1, v2, sizeof v2) < 0) return -1;
    ledger_split(v1, o1, sizeof o1, &st1);
    ledger_split(v2, o2, sizeof o2, &st2);
    if (s1 && *o1 && !ledger_owner_stale(o1)) return 0;
    if (s2 && *o2 && !ledger_owner_stale(o2)) return 0;
    char n1[160], n2[160];
    if (s1) snprintf(n1, sizeof n1, "%s:r", nx_owner);
    else snprintf(n1, sizeof n1, "%s", (*o1 && !ledger_owner_stale(o1)) ? v1 : "");
    if (s2) snprintf(n2, sizeof n2, "%s:r", nx_owner);
    else snprintf(n2, sizeof n2, "%s", (*o2 && !ledger_owner_stale(o2)) ? v2 : "");
    return ledger_write(n1, n2) < 0 ? -1 : 1;
}
/* 1 the requested keys are recorded for nx_owner, 0 they are
 * not, -1 unreliable read. */
static int ledger_owned(int s1, int s2) {
    char v1[160], v2[160], o1[128], o2[128], st1, st2;
    if (ledger_read(v1, sizeof v1, v2, sizeof v2) < 0) return -1;
    ledger_split(v1, o1, sizeof o1, &st1);
    ledger_split(v2, o2, sizeof o2, &st2);
    if (s1 && strcmp(o1, nx_owner)) return 0;
    if (s2 && strcmp(o2, nx_owner)) return 0;
    return 1;
}
/* Flip this owner's reserved entry for one key to pressed, after
 * its press edge was delivered. 0 ok, -1 unreliable read/write
 * or the reservation is no longer ours (entry left untouched). */
static int ledger_mark_pressed(int key) {
    char v1[160], v2[160], o1[128], o2[128], st1, st2;
    if (ledger_read(v1, sizeof v1, v2, sizeof v2) < 0) return -1;
    ledger_split(v1, o1, sizeof o1, &st1);
    ledger_split(v2, o2, sizeof o2, &st2);
    char *mine_o = key == 1 ? o1 : o2;
    char mine_st = key == 1 ? st1 : st2;
    if (strcmp(mine_o, nx_owner) || mine_st != 'r') return -1;
    char n1[160], n2[160];
    snprintf(n1, sizeof n1, "%s", key == 1 ? "" : v1);
    snprintf(n2, sizeof n2, "%s", key == 2 ? "" : v2);
    if (key == 1) snprintf(n1, sizeof n1, "%s:p", nx_owner);
    else snprintf(n2, sizeof n2, "%s:p", nx_owner);
    return ledger_write(n1, n2);
}
/* Clear this owner's entries for the requested keys in the given
 * state ('r', 'p', or 0 for any state). Other owners', other
 * keys', and other states' entries are never touched; a refusal
 * path therefore cannot delete a live hold. 0 ok (including
 * nothing matched), -1 unreliable read/write (entry retained). */
static int ledger_revoke(int s1, int s2, char want_state) {
    char v1[160], v2[160], o1[128], o2[128], st1, st2;
    if (ledger_read(v1, sizeof v1, v2, sizeof v2) < 0) return -1;
    ledger_split(v1, o1, sizeof o1, &st1);
    ledger_split(v2, o2, sizeof o2, &st2);
    int drop1 = s1 && !strcmp(o1, nx_owner) && *o1 &&
                (!want_state || st1 == want_state);
    int drop2 = s2 && !strcmp(o2, nx_owner) && *o2 &&
                (!want_state || st2 == want_state);
    if (!drop1 && !drop2) return 0;
    return ledger_write(drop1 ? "" : v1, drop2 ? "" : v2);
}

#ifdef NX_INTERVAL_MOCK
#include <sys/types.h>

static const char *mock_dir_path;
static int mock_ready(void) {
    const char *dir = getenv("NX_INTERVAL_MOCK_DIR");
    const char *on = getenv("NX_INTERVAL_MOCK");
    if (!dir || !*dir || !on || strcmp(on, "1")) return 0;
    mock_dir_path = dir;
    return 1;
}
static int mock_path(char *out, size_t size, const char *name) {
    return snprintf(out, size, "%s/%s", mock_dir_path, name) < (int)size;
}
static int mock_read_long_key(const char *path, const char *key, long *value) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[256];
    size_t klen = strlen(key);
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, key, klen)) {
            *value = strtol(line + klen, NULL, 10);
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}
static long mock_long_or(const char *name, long fallback) {
    char path[512];
    long v = fallback;
    if (mock_path(path, sizeof path, name))
        mock_read_long_key(path, "", &v); /* whole-file number */
    return v;
}
static void mock_write_status_file(const struct ish_status *st) {
    char path[512];
    if (!mock_path(path, sizeof path, "mock_status")) return;
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "ui_state=%ld\ncap_run=%ld\nrecording=%ld\n"
               "preview_ok=%ld\nwindow_ok=%ld\npid=%d\n",
            st->ui_state, st->cap_run, st->recording, st->preview_ok,
            st->window_ok, st->pid);
    fclose(f);
}
static int mock_snapshot(struct ish_status *st) {
    char path[512];
    memset(st, 0, sizeof *st);
    st->ui_state = -1;
    /* Absent optional fields take the idle defaults (older fixtures
     * write only ui_state/cap_run); an explicit 0 still refuses. */
    st->cap_run = 0;
    st->recording = 0;
    st->preview_ok = 1;
    st->window_ok = 1;
    st->pid = -1;
    if (!mock_path(path, sizeof path, "mock_status")) return 0;
    long v;
    if (!mock_read_long_key(path, "ui_state=", &v)) return 0;
    st->ui_state = v;
    if (mock_read_long_key(path, "cap_run=", &v)) st->cap_run = v;
    if (mock_read_long_key(path, "recording=", &v)) st->recording = v;
    if (mock_read_long_key(path, "preview_ok=", &v)) st->preview_ok = v;
    if (mock_read_long_key(path, "window_ok=", &v)) st->window_ok = v;
    if (mock_read_long_key(path, "pid=", &v)) st->pid = (int)v;
    if (st->pid < 0) st->pid = 4242;
    /* Server keymap (keys) OR physical occupancy (phys_s1/phys_s2). */
    long s1 = 0, s2 = 0;
    if (mock_path(path, sizeof path, "keys")) {
        mock_read_long_key(path, "S1=", &s1);
        mock_read_long_key(path, "S2=", &s2);
    }
    st->s1_held = (s1 != 0) || mock_long_or("phys_s1", 0) != 0;
    st->s2_held = (s2 != 0) || mock_long_or("phys_s2", 0) != 0;
    return 1;
}
static void mock_log(const char *action) {
    char path[512];
    if (!mock_path(path, sizeof path, "events.log")) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    FILE *f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "%lld %s\n",
            (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000, action);
    fclose(f);
}
static int mock_keys_bit(int set1, int set2) {
    char path[512];
    long cur1 = 0, cur2 = 0;
    if (mock_path(path, sizeof path, "keys")) {
        mock_read_long_key(path, "S1=", &cur1);
        mock_read_long_key(path, "S2=", &cur2);
    }
    if (set1 >= 0) cur1 = set1;
    if (set2 >= 0) cur2 = set2;
    if (mock_path(path, sizeof path, "keys")) {
        FILE *f = fopen(path, "w");
        if (f) { fprintf(f, "S1=%ld\nS2=%ld\n", cur1, cur2); fclose(f); }
    }
    return 1;
}
static int mock_send_edge(int key, int press) {
    if (!press) {
        /* One-shot release-delivery failure injection: a fail_up1 /
         * fail_up2 file drops (and consumes) the next release edge,
         * so caller-side retry gets a clean second attempt. */
        char path[512];
        if (mock_path(path, sizeof path, key == 1 ? "fail_up1" : "fail_up2") &&
            access(path, F_OK) == 0) {
            unlink(path);
            mock_log(key == 1 ? "up1-failed" : "up2-failed");
            return 0;
        }
    }
    /* key 1=S1, 2=S2. down1 materialises after_down1 over mock_status. */
    mock_keys_bit(key == 1 ? (press ? 1 : 0) : -1,
                  key == 2 ? (press ? 1 : 0) : -1);
    mock_log(press ? (key == 1 ? "down1" : "down2")
                   : (key == 1 ? "up1" : "up2"));
    if (press && key == 1) {
        char path[512];
        if (mock_path(path, sizeof path, "after_down1")) {
            struct ish_status st;
            if (access(path, F_OK) == 0 && mock_snapshot(&st)) {
                long v;
                if (mock_read_long_key(path, "ui_state=", &v)) st.ui_state = v;
                if (mock_read_long_key(path, "cap_run=", &v)) st.cap_run = v;
                if (mock_read_long_key(path, "recording=", &v)) st.recording = v;
                if (mock_read_long_key(path, "preview_ok=", &v)) st.preview_ok = v;
                if (mock_read_long_key(path, "window_ok=", &v)) st.window_ok = v;
                if (mock_read_long_key(path, "pid=", &v)) st.pid = (int)v;
                mock_write_status_file(&st);
            }
        }
    }
    return 1;
}
static void mock_maybe_create_file(void) {
    char path[512];
    if (!mock_path(path, sizeof path, "create_after")) return;
    FILE *f = fopen(path, "r");
    if (!f) return;
    char buf[64];
    double delay = 0;
    if (!fgets(buf, sizeof buf, f)) { fclose(f); return; }
    fclose(f);
    delay = strtod(buf, NULL);
    if (delay < 0 || fork() != 0) return;
    char media[512], counter[512], name[64], file[600];
    long n = 0;
    if (mock_path(counter, sizeof counter, "shot_count")) {
        FILE *cf = fopen(counter, "r+");
        if (cf) {
            if (fscanf(cf, "%ld", &n) != 1) n = 0;
            n++;
            rewind(cf);
            fprintf(cf, "%ld\n", n);
            fclose(cf);
        } else {
            n = 1;
            cf = fopen(counter, "w");
            if (cf) { fprintf(cf, "1\n"); fclose(cf); }
        }
    }
    struct timespec ts;
    ts.tv_sec = (time_t)delay;
    ts.tv_nsec = (long)((delay - (double)ts.tv_sec) * 1e9);
    nanosleep(&ts, NULL);
    if (mock_path(media, sizeof media, "media") &&
        snprintf(name, sizeof name, "shot%04ld.jpg", n) > 0) {
        snprintf(file, sizeof file, "%s/%s", media, name);
        FILE *out = fopen(file, "w");
        if (out) {
            fputs("mock-frame-part\n", out);
            fclose(out);
            sleep_slice_ms(300);
            out = fopen(file, "a");
            if (out) { fputs("mock-frame-rest\n", out); fclose(out); }
            mock_log("file-complete");
        }
    }
    _exit(0);
}
static int ops_snapshot(struct ish_status *st) { return mock_snapshot(st); }
static int ops_send_edge(int key, int press) { return mock_send_edge(key, press); }
static void ops_after_tap(void) { mock_maybe_create_file(); }
/* Mock panel light: state file `lcd` (on/off), failure injection via
 * an `lcd_fail` file (probe and ioctls then report unavailable). */
static int mock_lcd_ioctl(int on) {
    char path[512];
    if (mock_path(path, sizeof path, "lcd_fail") && access(path, F_OK) == 0)
        return -1;
    if (!mock_path(path, sizeof path, "lcd")) return -1;
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    fprintf(f, "%s\n", on ? "on" : "off");
    fclose(f);
    mock_log(on ? "lcd-on" : "lcd-off");
    return 0;
}
static int mock_lcd_probe(void) {
    char path[512];
    return mock_path(path, sizeof path, "lcd_fail") &&
           access(path, F_OK) == 0 ? -1 : 0;
}
static int ops_lcd_ioctl(int on) { return mock_lcd_ioctl(on); }
static int ops_lcd_probe(void) { return mock_lcd_probe(); }
static int ops_bulb_press_allowed(void) { return 1; }

#else /* real X11 + stock-memory mode */

#include <sys/ioctl.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include "custom_key_context.h"

extern Bool XTestFakeKeyEvent(Display *, unsigned int, Bool, unsigned long);

static Display *nx_display;
static Window nx_window;
static KeyCode nx_s1_code, nx_s2_code;
static struct custom_key_context nx_context;
static int nx_locked_pid = -1;

static int window_class_ok(Window window) {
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
static void find_stock_windows(Window root, int depth, Window *found,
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
        if (window_class_ok(children[i])) { *found = children[i]; (*count)++; }
        else find_stock_windows(children[i], depth + 1, found, count);
    }
    if (children) XFree(children);
}
/* Pure _NET_WM_PID reply validation: XGetWindowProperty returns
 * Success with type None when the atom exists but the window has no
 * such property, and that must never pass as a pid match. Require a
 * real XA_CARDINAL reply: format 32, count 1, remaining 0, non-NULL
 * value equal to the stock pid. */
static int window_pid_property_ok(int call_ok, int type_is_cardinal,
                                  int format, unsigned long count,
                                  unsigned long remaining,
                                  const unsigned long *value,
                                  unsigned long pid) {
    return call_ok && type_is_cardinal && format == 32 && count == 1 &&
        remaining == 0 && value != NULL && *value == pid;
}
/* Pure focus-chain validation: owned[i] says window i (starting at
 * the focused window, ending at the stock window) is stock-owned
 * (stock WM_CLASS or a strict _NET_WM_PID match). A MOD panel child
 * of the stock window (Metol-NX300M) is neither, so a focus chain
 * through it is rejected even though the stock window is its
 * ancestor. */
static int window_focus_chain_ok(const int *owned, int count) {
    if (count <= 0) return 0;
    for (int i = 0; i < count; i++)
        if (!owned[i]) return 0;
    return 1;
}
static int window_pid_ok(Window window) {
    Atom property = XInternAtom(nx_display, "_NET_WM_PID", True);
    if (property == None) return 0;
    Atom type = None; int format = 0; unsigned long count = 0, remaining = 0;
    unsigned char *value = NULL;
    int call_ok = XGetWindowProperty(nx_display, window, property, 0, 1, False,
                                     XA_CARDINAL, &type, &format, &count,
                                     &remaining, &value) == Success;
    /* Success with type None means the property is absent: reject.
     * Only a complete XA_CARDINAL/32/1/0 reply is dereferenced. */
    int ok = window_pid_property_ok(call_ok, type == XA_CARDINAL, format,
                                    count, remaining,
                                    (const unsigned long *)value,
                                    (unsigned long)nx_context.pid);
    if (value) XFree(value);
    return ok;
}
static int window_is_focused(Window window) {
    Window focus; int revert;
    XGetInputFocus(nx_display, &focus, &revert);
    /* Legal stock focus only: climb from the focused window to the
     * stock window, requiring every window on the path (including
     * any intermediate child) to be stock-owned by class or strict
     * pid. A MOD panel child (Metol-NX300M, no stock class/pid) in
     * the chain rejects the whole focus instead of masquerading as
     * liveview focus. Focus is never stolen to fix this. */
    int owned[16]; int n = 0;
    for (unsigned i = 0; i < 16; i++) {
        if (focus == None || focus == PointerRoot ||
            focus == DefaultRootWindow(nx_display)) return 0;
        owned[n++] = window_class_ok(focus) || window_pid_ok(focus);
        if (focus == window) return window_focus_chain_ok(owned, n);
        Window root, parent, *children = NULL; unsigned count;
        if (!XQueryTree(nx_display, focus, &root, &parent, &children, &count))
            return 0;
        if (children) XFree(children);
        focus = parent;
    }
    return 0;
}
static int window_ok_now(void) {
    XWindowAttributes attributes;
    /* Re-find every time: the locked window must still be the unique
     * stock window, still owned by the same stock pid, still focused.
     * Nothing here ever moves focus to another window. */
    Window found = None; unsigned count = 0;
    find_stock_windows(DefaultRootWindow(nx_display), 0, &found, &count);
    if (count != 1 || found != nx_window) return 0;
    return XGetWindowAttributes(nx_display, nx_window, &attributes) &&
           attributes.map_state == IsViewable &&
           window_pid_ok(nx_window) && window_is_focused(nx_window);
}
static int key_held_now(KeyCode code) {
    char held[32];
    XQueryKeymap(nx_display, held);
    return !!((unsigned char)held[code >> 3] & (1u << (code & 7)));
}
static int keycode_resolve(const char *name, KeyCode *code) {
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
static int real_snapshot(struct ish_status *st) {
    uint32_t application = 0, state = 0, preview = 0, run = 0;
    unsigned char recording = 1;
    memset(st, 0, sizeof *st);
    if (!nx_context.fd) return 0;
    int ok = custom_key_context_identity(&nx_context) &&
             custom_key_context_read(&nx_context, 0x4c9c5c, &application, 4) &&
             custom_key_context_read(&nx_context, 0x4c9c64, &state, 4) &&
             custom_key_context_read(&nx_context, 0x4de4d4,
                                     (uint32_t *)&st->ui_state, 4) &&
             custom_key_context_read(&nx_context, 0x4de4d8, &run, 4) &&
             custom_key_context_recording(&nx_context, &recording) &&
             custom_key_context_identity(&nx_context);
    if (!ok) return 0;
    st->cap_run = run;
    st->recording = recording;
    st->pid = nx_context.pid;
    st->preview_ok = application == 0x24c0b8 && state == 0x4c9f04 &&
                     custom_key_context_read(&nx_context, 0x4c9f04,
                                             &preview, 4) &&
                     preview == 0x24c838;
    st->window_ok = window_ok_now();
    st->s1_held = key_held_now(nx_s1_code);
    st->s2_held = key_held_now(nx_s2_code);
    return 1;
}
static int real_send_edge(int key, int press) {
    KeyCode code = key == 1 ? nx_s1_code : nx_s2_code;
    int ok = XTestFakeKeyEvent(nx_display, code, press ? True : False, 0) != 0;
    XSync(nx_display, False);
    if (!ok && !press) {
        /* Paired release: retry so a pressed synthetic key is never
         * left down after a failed delivery acknowledgement. */
        for (int i = 0; i < 3 && !ok; i++) {
            ok = XTestFakeKeyEvent(nx_display, code, False, 0) != 0;
            XSync(nx_display, False);
        }
    }
    return ok;
}
static int real_open(void) {
    memset(&nx_context, 0, sizeof nx_context);
    nx_context.fd = -1;
    if (!custom_key_context_open(&nx_context)) {
        fprintf(stderr, "interval_shutter: stock context unavailable\n");
        return 0;
    }
    nx_display = XOpenDisplay(NULL);
    if (!nx_display) {
        fprintf(stderr, "interval_shutter: XOpenDisplay failed errno=%d\n",
                errno);
        custom_key_context_close(&nx_context);
        return 0;
    }
    if (!keycode_resolve("Super_L", &nx_s1_code) ||
        !keycode_resolve("Super_R", &nx_s2_code) ||
        nx_s1_code == nx_s2_code) {
        fprintf(stderr, "interval_shutter: stock keycodes unavailable\n");
        XCloseDisplay(nx_display);
        nx_display = NULL;
        custom_key_context_close(&nx_context);
        return 0;
    }
    Window found = None; unsigned count = 0;
    find_stock_windows(DefaultRootWindow(nx_display), 0, &found, &count);
    if (count != 1 || found == None || !window_pid_ok(found)) {
        fprintf(stderr,
                "interval_shutter: stock window not unique (count=%u)\n",
                count);
        XCloseDisplay(nx_display);
        nx_display = NULL;
        custom_key_context_close(&nx_context);
        return 0;
    }
    nx_window = found;
    nx_locked_pid = nx_context.pid;
    return 1;
}
static void real_close(void) {
    if (nx_display) XCloseDisplay(nx_display);
    nx_display = NULL;
    custom_key_context_close(&nx_context);
}
static int ops_snapshot(struct ish_status *st) { return real_snapshot(st); }
static int ops_send_edge(int key, int press) { return real_send_edge(key, press); }
static void ops_after_tap(void) { }
static const char *ops_dir(void) { return "/var/run/nx300m-interval"; }
static int ops_bulb_press_allowed(void) {
#ifdef NX_INTERVAL_BULB_VERIFIED
    return 1;
#else
    return 0;
#endif
}
/* Panel-light ioctls on the stock device node. _IOC_NONE requests:
 * _IO('l', 5) = light on, _IO('l', 6) = light off. DP and power
 * timers are untouched by construction. */
#define NX_LCD_LIGHT_ON 0x6c05
#define NX_LCD_LIGHT_OFF 0x6c06
static int real_lcd_fd(void) {
    int fd = open("/dev/d4_lcd_panel_manager", O_RDWR | O_CLOEXEC);
    if (fd < 0 && errno == EACCES)
        fd = open("/dev/d4_lcd_panel_manager", O_WRONLY | O_CLOEXEC);
    return fd;
}
static int real_lcd_ioctl(int on) {
    int fd = real_lcd_fd();
    if (fd < 0) return -1;
    int rc = ioctl(fd, on ? NX_LCD_LIGHT_ON : NX_LCD_LIGHT_OFF, 0);
    int saved = errno;
    close(fd);
    errno = saved;
    return rc;
}
static int real_lcd_probe(void) {
    int fd = real_lcd_fd();
    if (fd < 0) return -1;
    close(fd);
    return 0;
}
static int ops_lcd_ioctl(int on) { return real_lcd_ioctl(on); }
static int ops_lcd_probe(void) { return real_lcd_probe(); }

#endif /* mode selection */

/* ---------------- shared sequence logic ---------------- */
static int locked_pid = -1;
/* 0 ok, 2 unavailable, 3 refused, 9 context-lost. `stage` in messages. */
static int verify_snapshot(const char *stage, int want_s1, int want_s2,
                           int *s1_held, int *s2_held) {
    struct ish_status st;
    if (!ops_snapshot(&st)) {
        printf("ok=0 result=unavailable stage=%s\n", stage);
        return 2;
    }
    if (locked_pid >= 0 && st.pid != locked_pid) {
        printf("ok=0 result=context-lost stage=%s pid=%d locked=%d\n",
               stage, st.pid, locked_pid);
        return 9;
    }
    if (s1_held) *s1_held = (int)st.s1_held;
    if (s2_held) *s2_held = (int)st.s2_held;
    if (!st.window_ok) {
        printf("ok=0 result=context-lost stage=%s window=0 ui=%ld\n",
               stage, st.ui_state);
        return 9;
    }
    if (!snapshot_idle(&st)) {
        printf("ok=0 result=refused stage=%s ui=%ld busy=%ld "
               "recording=%ld preview=%ld\n",
               stage, st.ui_state, (st.cap_run >> 9) & 1L, st.recording,
               st.preview_ok);
        return 3;
    }
    if (want_s1 >= 0 && (int)st.s1_held != want_s1) {
        printf("ok=0 result=refused stage=%s s1_held=%ld want=%d\n",
               stage, st.s1_held, want_s1);
        return 3;
    }
    if (want_s2 >= 0 && (int)st.s2_held != want_s2) {
        printf("ok=0 result=refused stage=%s s2_held=%ld want=%d\n",
               stage, st.s2_held, want_s2);
        return 3;
    }
    return 0;
}
/* Cancellable wait poll: 50 ms slices, full re-verify each slice.
 * Returns 0 when the whole wait elapsed clean, else the abort code. */
static int wait_clean(long total_ms, const char *stage) {
    long waited = 0;
    for (;;) {
        if (nx_cancel) {
            printf("ok=0 result=cancelled stage=%s\n", stage);
            return 9;
        }
        int rc = verify_snapshot(stage, -1, -1, NULL, NULL);
        if (rc == 3) {
            /* Idle lost mid-wait is a context change, not a refusal. */
            printf("ok=0 result=context-lost stage=%s\n", stage);
            return 9;
        }
        if (rc) return rc;
        if (waited >= total_ms) return 0;
        sleep_slice_ms(50);
        waited += 50;
    }
}
static int do_status(void) {
    struct ish_status st;
    locked_pid = -1;
    if (!ops_snapshot(&st)) {
        printf("status ok=0 result=unavailable\n");
        return 2;
    }
    printf("status ok=1 pid=%d ui_state=%ld cap_run=%ld busy_bit=%ld "
           "recording=%ld preview_ok=%ld window_ok=%ld s1_held=%ld "
           "s2_held=%ld\n",
           st.pid, st.ui_state, st.cap_run, (st.cap_run >> 9) & 1L,
           st.recording, st.preview_ok, st.window_ok, st.s1_held,
           st.s2_held);
    return 0;
}
/* Best-effort record that a key this invocation pressed (held
 * flag set from its own delivered press edge, never from physical
 * key state) is on the ledger as pressed. 0 already ":p" or newly
 * marked. -1: entry missing/not ours/unreadable, or the mark
 * write failed again — the physical state is then uncertain and
 * no later release may claim it released on ledger evidence. */
static int ledger_note_held(int key) {
    char v1[160], v2[160], o1[128], o2[128], st1, st2;
    if (ledger_read(v1, sizeof v1, v2, sizeof v2) < 0) return -1;
    ledger_split(v1, o1, sizeof o1, &st1);
    ledger_split(v2, o2, sizeof o2, &st2);
    const char *mine_o = key == 1 ? o1 : o2;
    char mine_st = key == 1 ? st1 : st2;
    if (!*mine_o || strcmp(mine_o, nx_owner)) return -1;
    if (mine_st == 'p') return 0;
    if (mine_st != 'r') return -1;
    return ledger_mark_pressed(key);
}
static int pair_release(int held1, int held2) {
    /* S2 must actually be up before S1 is touched: a failed S2
     * edge leaves S1 held (both ledger entries retained) for a
     * same-owner retry, never released out of order. Each key's
     * ledger entry is cleared as soon as its own release edge
     * lands, before the next key is touched: an S2 successfully
     * released here is never retained for a later retry to
     * release a second time when only S1 still needs its edge. */
    int ok = 1;
    if (held2) {
        if (ledger_note_held(2) < 0) {
            ok = 0;
            fprintf(stderr, "interval_shutter: S2 pressed state "
                            "uncertain on ledger; release cannot "
                            "be guaranteed from ledger evidence\n");
        }
        if (!ops_send_edge(2, 0)) return 0;
        if (ledger_revoke(0, 1, 0) < 0) {
            ok = 0;
            fprintf(stderr, "interval_shutter: S2 release edge "
                            "delivered but ledger clear failed; "
                            "entry retained\n");
        }
    }
    if (held1) {
        if (ledger_note_held(1) < 0) {
            ok = 0;
            fprintf(stderr, "interval_shutter: S1 pressed state "
                            "uncertain on ledger; release cannot "
                            "be guaranteed from ledger evidence\n");
        }
        if (!ops_send_edge(1, 0)) return 0;
        if (ledger_revoke(1, 0, 0) < 0) {
            ok = 0;
            fprintf(stderr, "interval_shutter: S1 release edge "
                            "delivered but ledger clear failed; "
                            "entry retained\n");
        }
    }
    return ok;
}
static int do_tap(long af_ms) {
    if (serial_lock() < 0) {
        printf("ok=0 result=busy stage=lock\n");
        return 9;
    }
    int rc = 0, held1 = 0, held2 = 0;
    /* A refused/unavailable grant recorded nothing for this tap:
     * leave the ledger exactly as found (a live hold by A, or by
     * this owner's older request, is never cleared here). */
    int granted = ledger_grant(1, 1);
    if (granted == 0) {
        printf("ok=0 result=refused stage=ledger\n");
        serial_unlock();
        return 3;
    }
    if (granted < 0) {
        printf("ok=0 result=unavailable stage=ledger\n");
        serial_unlock();
        return 2;
    }
    rc = verify_snapshot("down1", 0, 0, NULL, NULL);
    if (rc) goto out;
    if (nx_cancel) { printf("ok=0 result=cancelled stage=down1\n"); rc = 9; goto out; }
    if (!ops_send_edge(1, 1)) { rc = 1; goto out; }
    held1 = 1;
    if (ledger_mark_pressed(1) < 0) {
        /* S1 is physically down but could not be recorded pressed:
         * abort this tap (out pairs the release). The ledger keeps
         * our reservation until the key is confirmed up. */
        rc = 1;
        goto out;
    }
    rc = wait_clean(af_ms, "af-wait");
    if (rc) goto out;
    /* Re-verify immediately before S2: same stock pid, window still
     * focused, still capture-idle, our S1 still the held one, S2 free.
     * Half-press lock bits do not enter this check. */
    rc = verify_snapshot("down2", 1, 0, NULL, NULL);
    if (rc) goto out;
    if (nx_cancel) { printf("ok=0 result=cancelled stage=down2\n"); rc = 9; goto out; }
    if (!ops_send_edge(2, 1)) { rc = 1; goto out; }
    held2 = 1;
    if (ledger_mark_pressed(2) < 0) { rc = 1; goto out; }
    {
        long waited = 0;
        while (waited < 120 && !nx_cancel) {
            sleep_slice_ms(10);
            waited += 10;
        }
    }
    /* Paired release, S2 then S1. Each key's ledger entry is
     * cleared only after its release edge lands; a failed edge or
     * ledger clear keeps that entry for a same-owner retry. */
    if (!ops_send_edge(2, 0)) rc = 1;
    else {
        held2 = 0;
        if (ledger_revoke(0, 1, 0) < 0) {
            fprintf(stderr, "interval_shutter: S2 ledger clear "
                            "failed after release; entry retained\n");
            rc = 1;
        }
    }
    /* S1 only once S2 is actually up (held2 clears only on a
     * delivered S2 edge). If S2 is still down, S1 stays held and
     * the out: pairing retries S2 then S1 in order. */
    if (!held2) {
        if (!ops_send_edge(1, 0)) rc = 1;
        else {
            held1 = 0;
            if (ledger_revoke(1, 0, 0) < 0) {
                fprintf(stderr, "interval_shutter: S1 ledger clear "
                                "failed after release; entry retained\n");
                rc = 1;
            }
        }
    }
    if (!rc) ops_after_tap();
out:
    if (held1 || held2) {
        if (pair_release(held1, held2)) {
            if (ledger_revoke(1, 1, 0) < 0)
                fprintf(stderr, "interval_shutter: ledger retained "
                                "after release (clear failed)\n");
        } else {
            if (!rc) rc = 1;
            fprintf(stderr, "interval_shutter: paired release "
                            "incomplete; remaining ledger entries "
                            "retained for up/release-all\n");
        }
    } else if (ledger_revoke(1, 1, 'r') < 0) {
        /* Only this tap's reservations (nothing was pressed, or
         * the pressed entries above were already handled). */
        fprintf(stderr, "interval_shutter: reservation revoke "
                        "failed; ledger retained\n");
    }
    serial_unlock();
    if (rc == 1)
        fprintf(stderr, "interval_shutter: tap failed; see "
                        "ledger/stderr retention notes\n");
    else if (!rc)
        printf("ok=1 action=tap af_ms=%ld delivered=1\n", af_ms);
    return rc;
}
static int do_down(int key) {
    if (!ops_bulb_press_allowed()) {
        printf("ok=0 result=bulb-gate-closed stage=down%d\n", key);
        return 77;
    }
    if (serial_lock() < 0) {
        printf("ok=0 result=busy stage=lock\n");
        return 9;
    }
    int rc = 0;
    /* Refused/unavailable grant: nothing was recorded for this
     * call and the ledger is not touched (no clearing another
     * owner's — or this owner's older — live hold). */
    int granted = ledger_grant(key == 1, key == 2);
    if (granted == 0) {
        printf("ok=0 result=refused stage=ledger\n");
        serial_unlock();
        return 3;
    }
    if (granted < 0) {
        printf("ok=0 result=unavailable stage=ledger\n");
        serial_unlock();
        return 2;
    }
    if (key == 2) {
        int owned = ledger_owned(1, 0);
        if (owned != 1) {
            if (owned < 0) {
                printf("ok=0 result=unavailable stage=ledger s1-check\n");
                rc = 2;
            } else {
                printf("ok=0 result=refused stage=ledger s1-not-owned\n");
                rc = 3;
            }
            if (ledger_revoke(0, 1, 'r') < 0)
                fprintf(stderr, "interval_shutter: S2 reservation "
                                "retained after s1 check failure\n");
            goto out;
        }
    }
    /* down1: both keys physically free. down2 (bulb): S1 already held
     * by our own down1 (ledger-owned), S2 must be free. Every abort
     * below revokes only this call's reservation (state 'r'); a
     * delivered press that cannot be recorded pressed is rolled
     * back with its release edge before returning failure. */
    rc = verify_snapshot(key == 1 ? "down1" : "down2",
                         key == 1 ? 0 : 1, 0, NULL, NULL);
    if (rc) {
        if (ledger_revoke(key == 1, key == 2, 'r') < 0)
            fprintf(stderr, "interval_shutter: down%d reservation "
                            "retained after verify failure\n", key);
        goto out;
    }
    if (nx_cancel) {
        printf("ok=0 result=cancelled stage=down%d\n", key);
        rc = 9;
        if (ledger_revoke(key == 1, key == 2, 'r') < 0)
            fprintf(stderr, "interval_shutter: down%d reservation "
                            "retained after cancel\n", key);
        goto out;
    }
    if (!ops_send_edge(key, 1)) {
        rc = 1;
        if (ledger_revoke(key == 1, key == 2, 'r') < 0)
            fprintf(stderr, "interval_shutter: down%d reservation "
                            "retained after delivery failure\n", key);
        goto out;
    }
    if (ledger_mark_pressed(key) < 0) {
        rc = 1;
        if (ops_send_edge(key, 0)) {
            if (ledger_revoke(key == 1, key == 2, 'r') < 0)
                fprintf(stderr, "interval_shutter: down%d reservation "
                                "retained after rollback\n", key);
        } else if (ledger_note_held(key) == 0) {
            /* The press edge landed but its first ledger mark and
             * the rollback edge both failed: record the key as
             * pressed now (the reservation still names this owner)
             * so a same-owner release retry sends a real release
             * edge instead of revoking a mere reservation. */
            fprintf(stderr, "interval_shutter: down%d press could "
                            "not be recorded and rollback release "
                            "failed; entry recorded pressed for "
                            "same-owner release retry\n", key);
        } else {
            /* Cannot even record the press: the key may remain
             * physically held while the ledger shows only a
             * reservation (or nothing reliable). That window is
             * uncertain — never reported as released, and no
             * ownership is guessed from physical key state. */
            fprintf(stderr, "interval_shutter: down%d pressed state "
                            "uncertain: press not recordable and "
                            "rollback failed; physical key may "
                            "remain held, release cannot be "
                            "guaranteed\n", key);
        }
        goto out;
    }
    printf("ok=1 action=down%d\n", key);
out:
    serial_unlock();
    return rc;
}
static int do_up(int key, int all) {
    if (serial_lock() < 0) {
        printf("ok=0 result=busy stage=lock\n");
        return 9;
    }
    int rc = 0;
    char v1[160], v2[160], o1[128], o2[128], st1, st2;
    /* Ownership must be read reliably before any release edge:
     * an unreadable ledger keeps every key untouched. */
    if (ledger_read(v1, sizeof v1, v2, sizeof v2) < 0) {
        printf("ok=0 result=unavailable stage=ledger\n");
        serial_unlock();
        return 2;
    }
    ledger_split(v1, o1, sizeof o1, &st1);
    ledger_split(v2, o2, sizeof o2, &st2);
    if (all) {
        int own1 = *o1 && !strcmp(o1, nx_owner);
        int own2 = *o2 && !strcmp(o2, nx_owner);
        int released1 = 0, released2 = 0;
        int fail1 = 0, fail2 = 0;
        /* Actual-success order S2 then S1, this owner only. A
         * pressed entry ("p"/legacy) is released by its edge and
         * cleared only if the edge lands; a reserved entry ("r")
         * was never confirmed pressed, so it is revoked without
         * faking a release edge. Either step failing leaves that
         * entry retained. S1 is attempted only once an owned S2
         * is fully released: while S2 is still pending S1 stays
         * held (key and entry) for a same-owner retry, while an
         * S1-only hold (no owned S2) releases normally. Reported
         * released_s* are actual fully-released results, never
         * mere ownership. Other owners' entries are untouched. */
        if (own2) {
            if (st2 == 'r') {
                if (ledger_revoke(0, 1, 'r') == 0) released2 = 1;
                else fail2 = 1;
            } else if (ops_send_edge(2, 0) &&
                       ledger_revoke(0, 1, 0) == 0) {
                released2 = 1;
            } else fail2 = 1;
        }
        if (own1 && (!own2 || released2)) {
            if (st1 == 'r') {
                if (ledger_revoke(1, 0, 'r') == 0) released1 = 1;
                else fail1 = 1;
            } else if (ops_send_edge(1, 0) &&
                       ledger_revoke(1, 0, 0) == 0) {
                released1 = 1;
            } else fail1 = 1;
        } else if (own1) {
            fail1 = 1; /* held back behind the still-pending S2 */
        }
        if (fail1 || fail2) {
            printf("ok=0 action=release-all result=release-failed "
                   "released_s1=%d released_s2=%d "
                   "failed_s1=%d failed_s2=%d\n",
                   released1, released2, fail1, fail2);
            rc = 1;
        } else {
            printf("ok=1 action=release-all released_s1=%d released_s2=%d\n",
                   released1, released2);
        }
    } else {
        const char *cur = key == 1 ? o1 : o2;
        char cur_st = key == 1 ? st1 : st2;
        if (!*cur || strcmp(cur, nx_owner)) {
            printf("ok=0 result=refused stage=up%d not-owned\n", key);
            rc = 3;
        } else if (cur_st == 'r') {
            /* Mere reservation: never confirmed pressed (a failed
             * down may leave one behind), so revoke it without
             * sending a release edge for a key not known held. */
            if (ledger_revoke(key == 1, key == 2, 'r') < 0) {
                printf("ok=0 result=unavailable stage=ledger-clear "
                       "up%d ledger-retained\n", key);
                rc = 2;
            } else {
                printf("ok=1 action=up%d\n", key);
            }
        } else if (!ops_send_edge(key, 0)) {
            printf("ok=0 result=delivery-failed stage=up%d "
                   "ledger-retained\n", key);
            rc = 1;
        } else if (ledger_revoke(key == 1, key == 2, 0) < 0) {
            printf("ok=0 result=unavailable stage=ledger-clear "
                   "up%d ledger-retained\n", key);
            rc = 2;
        } else {
            printf("ok=1 action=up%d\n", key);
        }
    }
    serial_unlock();
    return rc;
}

/* ---------------- LCD panel light (shared logic) ---------------- */
static void lcd_ledger_path(char *out, size_t size) {
    snprintf(out, size, "%.480s/lcd.ledger", nx_dir);
}
/* 0 ok: owner holds the token, "" only when the ledger file
 * does not exist (ENOENT). -1 unreliable: any other open/read
 * error, or invalid content (empty file, missing "owner="
 * prefix, empty/over-long/whitespace token, non-blank trailing
 * lines). Callers must not treat -1 as "no owner": no takeover,
 * no already-lit/none claim, and the caller stays retryable. */
static int lcd_ledger_read(char *owner, size_t size) {
    char path[512];
    owner[0] = 0;
    lcd_ledger_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return errno == ENOENT ? 0 : -1;
    char line[256];
    int bad = 0, saved_errno = 0;
    if (!fgets(line, sizeof line, f)) {
        saved_errno = errno;
        bad = 1; /* read error (e.g. a directory) or empty file:
                    invalid here, distinct from a missing ledger */
    } else if (!strchr(line, '\n') && !feof(f)) {
        bad = 1; /* over-long first line */
    } else if (ferror(f)) {
        saved_errno = errno;
        bad = 1;
    } else if (strncmp(line, "owner=", 6)) {
        bad = 1;
    } else {
        char *tok = line + 6;
        size_t len = strcspn(tok, "\r\n");
        if (len == 0 || len >= size) bad = 1;
        for (size_t i = 0; !bad && i < len; i++) {
            unsigned char c = (unsigned char)tok[i];
            if (c <= 0x20 || c == 0x7f) bad = 1;
        }
        for (char *p = tok + len; !bad && *p; p++)
            if (*p != '\r' && *p != '\n') bad = 1;
        if (!bad) {
            memcpy(owner, tok, len);
            owner[len] = 0;
        }
    }
    if (!bad) {
        char extra[256];
        while (fgets(extra, sizeof extra, f)) {
            if (!strchr(extra, '\n') && !feof(f)) { bad = 1; break; }
            for (char *p = extra; *p; p++)
                if (*p != '\r' && *p != '\n') { bad = 1; break; }
            if (bad) break;
        }
        if (!bad && ferror(f)) { saved_errno = errno; bad = 1; }
    }
    fclose(f);
    if (bad) {
        owner[0] = 0;
        errno = saved_errno ? saved_errno : EIO;
        return -1;
    }
    return 0;
}
/* 0 ok, -1 any write/close/rename/unlink failure. Write goes to a
 * sibling tmp file and renames over the ledger, so a crash mid-write
 * cannot leave a truncated owner token that recover would misread. */
static int lcd_ledger_write(const char *owner) {
    char path[512], tmp_path[560];
    lcd_ledger_path(path, sizeof path);
    if (!owner || !*owner) {
        if (unlink(path) == 0 || errno == ENOENT) return 0;
        return -1;
    }
    snprintf(tmp_path, sizeof tmp_path, "%s.tmp.%ld", path,
             (long)getpid());
    FILE *f = fopen(tmp_path, "w");
    if (!f) return -1;
    int bad = fprintf(f, "owner=%s\n", owner) < 0 || fflush(f) != 0 ||
              ferror(f);
    if (fclose(f) != 0) bad = 1;
    if (bad) { unlink(tmp_path); return -1; }
    if (rename(tmp_path, path) != 0) { unlink(tmp_path); return -1; }
    return 0;
}
/* LCD token: `pid`, `pid:startticks`, or `pid:startticks:boot_id`.
 * Returns 0 for non-pid tokens (opaque owners, never stale). */
static int lcd_token_parts(const char *tok, long *pid,
                           char *start, size_t start_n,
                           char *boot, size_t boot_n,
                           int *has_start, int *has_boot) {
    char buf[256];
    *has_start = *has_boot = 0;
    if (start_n) start[0] = 0;
    if (boot_n) boot[0] = 0;
    if (!tok || !*tok) return 0;
    snprintf(buf, sizeof buf, "%s", tok);
    char *colon = strchr(buf, ':');
    if (colon) *colon = 0;
    char *end = NULL;
    long value = strtol(buf, &end, 10);
    if (end == buf || *end || value <= 0) return 0;
    *pid = value;
    if (!colon) return 1;
    char *rest = colon + 1;
    char *colon2 = strchr(rest, ':');
    if (colon2) *colon2 = 0;
    if (*rest) {
        snprintf(start, start_n, "%s", rest);
        *has_start = 1;
    }
    if (colon2 && colon2[1]) {
        snprintf(boot, boot_n, "%s", colon2 + 1);
        *has_boot = 1;
    }
    return 1;
}
/* 1 ok (start ticks in out), 0 definitively no such process
 * (/proc entry ENOENT), -1 unknown: any other open/read/parse
 * failure. Unknown must never be read as "dead owner". */
static int lcd_proc_start(long pid, char *out, size_t size) {
    char path[64], line[1024];
    snprintf(path, sizeof path, "/proc/%ld/stat", pid);
    FILE *f = fopen(path, "r");
    if (!f) return errno == ENOENT ? 0 : -1;
    if (!fgets(line, sizeof line, f)) { fclose(f); return -1; }
    int truncated = !strchr(line, '\n') && !feof(f);
    fclose(f);
    if (truncated) return -1;
    char *close_paren = strrchr(line, ')');
    if (!close_paren || close_paren[1] != ' ') return -1;
    /* Field 22 (starttime) is token 19, 0-based, after the comm. */
    char *p = close_paren + 2;
    for (int i = 0; i < 19; i++) {
        while (*p == ' ') p++;
        if (!*p) return -1;
        while (*p && *p != ' ') p++;
    }
    while (*p == ' ') p++;
    if (!*p) return -1;
    char *e = p;
    while (*e && *e != ' ' && *e != '\n') e++;
    if ((size_t)(e - p) >= size) return -1;
    memcpy(out, p, (size_t)(e - p));
    out[e - p] = 0;
    return 1;
}
static int lcd_boot_id_value(char *out, size_t size) {
    FILE *f = fopen("/proc/sys/kernel/random/boot_id", "r");
    if (!f) return 0;
    if (!fgets(out, (int)size, f)) { fclose(f); return 0; }
    fclose(f);
    out[strcspn(out, "\r\n")] = 0;
    return *out != 0;
}
/* 1 stale iff the named daemon is verifiably gone: dead pid, no
 * /proc entry, start ticks changed (pid reused by a successor),
 * or a different boot. 0 live-verified; -1 unknown (a transient
 * /proc or kill failure verifies nothing and must not judge a
 * possibly-live owner dead). Opaque non-pid owners are never
 * stale (0), as before. */
static int lcd_owner_stale_state(const char *owner) {
    long pid;
    char start[64], boot[64];
    int has_start, has_boot;
    if (!lcd_token_parts(owner, &pid, start, sizeof start,
                         boot, sizeof boot, &has_start, &has_boot))
        return 0;
    if (has_start) {
        char cur_start[64];
        int pr = lcd_proc_start(pid, cur_start, sizeof cur_start);
        if (pr == 0) return 1;
        if (pr < 0) return -1;
        if (strcmp(cur_start, start)) return 1;
        if (has_boot) {
            char cur_boot[64];
            if (lcd_boot_id_value(cur_boot, sizeof cur_boot) &&
                strcmp(cur_boot, boot)) return 1;
        }
        return 0;
    }
    if (kill((pid_t)pid, 0) == 0) return 0;
    return errno == ESRCH ? 1 : errno == EPERM ? 0 : -1;
}
/* Self iff ledger token names this caller: exact match for opaque
 * tokens, pid match (plus start/boot agreement where both sides
 * carry them) for pid tokens. This lets a daemon started with a
 * plain NX_INTERVAL_OWNER still turn off a ledger holding its own
 * extended token, while a successor daemon never matches. */
static int lcd_token_is_self(const char *owner) {
    long owner_pid, self_pid;
    char owner_start[32], self_start[32], owner_boot[64], self_boot[64];
    int owner_has_start, owner_has_boot, self_has_start, self_has_boot;
    if (!lcd_token_parts(owner, &owner_pid, owner_start,
                         sizeof owner_start, owner_boot,
                         sizeof owner_boot, &owner_has_start,
                         &owner_has_boot) ||
        !lcd_token_parts(nx_lcd_owner, &self_pid, self_start,
                         sizeof self_start, self_boot,
                         sizeof self_boot, &self_has_start,
                         &self_has_boot))
        return !strcmp(owner, nx_lcd_owner);
    if (owner_pid != self_pid) return 0;
    if (owner_has_start && self_has_start &&
        strcmp(owner_start, self_start)) return 0;
    if (owner_has_boot && self_has_boot &&
        strcmp(owner_boot, self_boot)) return 0;
    return 1;
}
static int do_lcd(const char *sub) {
    int is_on = sub && !strcmp(sub, "on");
    int is_off = sub && !strcmp(sub, "off");
    int is_recover = sub && !strcmp(sub, "recover");
    int is_probe = sub && !strcmp(sub, "probe");
    if (!is_on && !is_off && !is_recover && !is_probe) return 64;
    if (is_probe) {
        if (ops_lcd_probe() < 0) {
            printf("lcd ok=0 result=unavailable errno=%d\n", errno);
            return 2;
        }
        printf("lcd ok=1 available=1\n");
        return 0;
    }
    if (serial_lock() < 0) {
        printf("lcd ok=0 result=busy stage=lock\n");
        return 9;
    }
    char owner[160];
    if (lcd_ledger_read(owner, sizeof owner) < 0) {
        /* Unreadable/invalid ledger is NOT "no owner": never take
         * over, never claim off already done or recover none.
         * rc 2 keeps callers retryable (shell lcd-on retries and
         * the watcher fallback polling both rely on it). */
        printf("lcd ok=0 result=unavailable stage=ledger-read "
               "errno=%d\n", errno);
        serial_unlock();
        return 2;
    }
    int rc = 0;
    if (is_off) {
        int owner_stale = *owner ? lcd_owner_stale_state(owner) : 1;
        if (*owner && !lcd_token_is_self(owner) && owner_stale == 0) {
            printf("lcd ok=0 result=refused stage=off owned-by-other\n");
            rc = 3;
        } else if (*owner && !lcd_token_is_self(owner) &&
                   owner_stale < 0) {
            printf("lcd ok=0 result=unavailable stage=off "
                   "owner-unverified\n");
            rc = 2;
        } else if (*owner && lcd_token_is_self(owner)) {
            printf("lcd ok=1 action=off already-off\n");
        } else if (lcd_ledger_write(nx_lcd_owner) < 0) {
            /* Ledger first: a failed write must never leave a dark
             * panel with no recoverable owner, so stay lit. */
            printf("lcd ok=0 result=unavailable stage=ledger errno=%d\n",
                   errno);
            rc = 2;
        } else if (ops_lcd_ioctl(0) < 0) {
            int saved_errno = errno;
            char cur[160];
            if (lcd_ledger_read(cur, sizeof cur) == 0 && *cur &&
                lcd_token_is_self(cur))
                lcd_ledger_write(""); /* rollback; on failure the
                                         retained ledger is still
                                         recoverable after our exit */
            printf("lcd ok=0 result=unavailable stage=off errno=%d\n",
                   saved_errno);
            rc = 2;
        } else {
            printf("lcd ok=1 action=off\n");
        }
    } else if (is_on) {
        if (!*owner || !lcd_token_is_self(owner)) {
            printf("lcd ok=0 result=refused stage=on not-owned\n");
            rc = 3;
        } else if (ops_lcd_ioctl(1) < 0) {
            printf("lcd ok=0 result=unavailable stage=on errno=%d\n", errno);
            rc = 2;
        } else if (lcd_ledger_write("") < 0) {
            /* Panel lit but ledger retained: caller/watcher retries
             * see the same owner again and can finish clearing. */
            printf("lcd ok=0 result=unavailable stage=ledger-clear "
                   "errno=%d\n", errno);
            rc = 2;
        } else {
            printf("lcd ok=1 action=on\n");
        }
    } else { /* recover */
        int owner_stale = lcd_owner_stale_state(owner);
        if (!*owner) {
            printf("lcd ok=1 action=recover result=none\n");
        } else if (lcd_token_is_self(owner) || owner_stale == 1) {
            if (ops_lcd_ioctl(1) < 0) {
                printf("lcd ok=0 result=unavailable stage=recover "
                       "errno=%d\n", errno);
                rc = 2;
            } else if (lcd_ledger_write("") < 0) {
                printf("lcd ok=0 result=unavailable stage=ledger-clear "
                       "errno=%d\n", errno);
                rc = 2;
            } else {
                printf("lcd ok=1 action=recover result=lit\n");
            }
        } else if (owner_stale < 0) {
            /* Owner cannot be verified dead right now (transient
             * /proc failure): retryable, never a premature
             * owner-alive verdict for the watcher to exit on. */
            printf("lcd ok=0 result=unavailable stage=recover "
                   "owner-unverified\n");
            rc = 2;
        } else {
            printf("lcd ok=0 result=refused stage=recover owner-alive\n");
            rc = 3;
        }
    }
    serial_unlock();
    return rc;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr,
                "usage: interval_shutter tap [af_ms]|down1|down2|up1|up2|"
                "release-all|status\n");
        return 64;
    }
    const char *cmd = argv[1];
    int is_status = !strcmp(cmd, "status");
    int is_tap = !strcmp(cmd, "tap");
    int is_down = !strcmp(cmd, "down1") || !strcmp(cmd, "down2");
    int is_up = !strcmp(cmd, "up1") || !strcmp(cmd, "up2") ||
                !strcmp(cmd, "release-all");
    int is_lcd = !strcmp(cmd, "lcd");
    if (!is_status && !is_tap && !is_down && !is_up && !is_lcd) {
        fprintf(stderr,
                "usage: interval_shutter tap [af_ms]|down1|down2|up1|up2|"
                "release-all|status\n");
        return 64;
    }
    install_cancel_handlers();
#ifdef NX_INTERVAL_MOCK
    if (!mock_ready()) {
        fprintf(stderr,
                "interval_shutter(mock): NX_INTERVAL_MOCK_DIR unset or "
                "NX_INTERVAL_MOCK!=1\n");
        return 64;
    }
    ledger_paths(mock_dir_path);
    if (is_lcd) return do_lcd(argc > 2 ? argv[2] : NULL);
    if (is_status) return do_status();
    if (is_tap) {
        long af = argc > 2 ? strtol(argv[2], NULL, 10) : 350;
        if (af < 0 || af > 10000) return 64;
        struct ish_status seed;
        locked_pid = mock_snapshot(&seed) ? seed.pid : -1;
        return do_tap(af);
    }
    if (is_down) return do_down(cmd[4] - '0');
    return do_up(!strcmp(cmd, "up1") ? 1 : !strcmp(cmd, "up2") ? 2 : 0,
                 !strcmp(cmd, "release-all"));
#else
    {
        const char *rt = getenv("NX_INTERVAL_RUNTIME");
        char dirbuf[512];
        const char *dir = ops_dir();
        if (rt && *rt) {
            snprintf(dirbuf, sizeof dirbuf, "%s", rt);
            dir = dirbuf;
        } else {
            mkdir(dir, 0755);
        }
        ledger_paths(dir);
    }
    /* LCD light needs only the device node and the ledger: it must
     * work for crash recovery even when no stock window is focused. */
    if (is_lcd) return do_lcd(argc > 2 ? argv[2] : NULL);
    if (!real_open()) return is_status ? 2 : 1;
    struct ish_status seed;
    locked_pid = real_snapshot(&seed) ? seed.pid : nx_locked_pid;
    int rc;
    if (is_status) rc = do_status();
    else if (is_tap) {
        long af = argc > 2 ? strtol(argv[2], NULL, 10) : 350;
        rc = (af < 0 || af > 10000) ? 64 : do_tap(af);
    }
    else if (is_down) rc = do_down(cmd[4] - '0');
    else rc = do_up(!strcmp(cmd, "up1") ? 1 : !strcmp(cmd, "up2") ? 2 : 0,
                    !strcmp(cmd, "release-all"));
    real_close();
    return rc;
#endif
}
