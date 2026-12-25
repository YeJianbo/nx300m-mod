/* Freestanding NX300M 1.15 runtime-settings callbacks (2026-11-08 rev2).
 * Pure syscalls with proper ARM EABI register constraints.
 * The Ecore select wrapper is the natural-thread execution point; the
 * custom-key handler is installed by the loader into the liveview key table.
 * Stock Reset/Still IQ/Session/capture arbitration/RAW/LCD DMA untouched. */
#include "settings_runtime_stock.h"

/* ARM EABI syscall: r7=nr, r0-r5=args, r0=return.
 * Register-bound operands prevent the compiler from allocating conflicting
 * registers (the B3 bug: "r" constraints let r7 overlap arg registers). */
static inline int sys3(unsigned nr, unsigned a, unsigned b, unsigned c) {
    register unsigned r0 __asm__("r0") = a;
    register unsigned r1 __asm__("r1") = b;
    register unsigned r2 __asm__("r2") = c;
    register unsigned r7 __asm__("r7") = nr;
    __asm__ volatile("svc 0"
        : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
    return (int)r0;
}
static inline int sys1(unsigned nr, unsigned a) {
    register unsigned r0 __asm__("r0") = a;
    register unsigned r7 __asm__("r7") = nr;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7) : "memory");
    return (int)r0;
}
static inline unsigned now_sec(void) {
    /* Every caller measures a relative interval only: the pt watchdog
     * (pt_deadline = now + 45, the clamped select wait and its expiry
     * test) and the 2 s custom-key launch debounce (last_launch). None
     * needs wall time, and CLOCK_REALTIME must not be used here: a phone
     * time sync jumping +-1h would fire the watchdog at once or pin it
     * for an extra hour. CLOCK_BOOTTIME (7) is monotonic and includes
     * suspend time, so a lease also expires across suspend instead of
     * stretching by it; fall back to CLOCK_MONOTONIC (1) where BOOTTIME
     * is unavailable. Prefer clock_gettime64 (403) and fall back to the
     * legacy clock_gettime (263): kernels built without
     * CONFIG_COMPAT_32BIT_TIME reject 263 with ENOSYS, older kernels may
     * lack 403. Never fall back to REALTIME; if every monotonic form
     * fails, returning 0 keeps deadlines at their old disabled/past
     * behaviour instead of jumping with the wall clock. */
    unsigned long long ts64[2] = {0, 0};
    if (sys3(403 /*clock_gettime64*/, 7 /*CLOCK_BOOTTIME*/, (unsigned)ts64, 0) >= 0)
        return (unsigned)ts64[0];
    if (sys3(403, 1 /*CLOCK_MONOTONIC*/, (unsigned)ts64, 0) >= 0)
        return (unsigned)ts64[0];
    unsigned ts32[2] = {0, 0};
    if (sys3(263 /*clock_gettime*/, 7, (unsigned)ts32, 0) >= 0)
        return ts32[0];
    if (sys3(263, 1, (unsigned)ts32, 0) >= 0)
        return ts32[0];
    return 0;
}

/* ARM EABI/asm-generic fcntl values: O_WRONLY=01, O_CREAT=0100,
 * O_EXCL=0200, O_NOFOLLOW=0100000, O_DIRECTORY=040000, O_CLOEXEC=02000000.
 * Request/bootstrap files unlink a stale entry first, then create with
 * O_EXCL|O_NOFOLLOW so a symlink can never be followed and mode is 0600. */
#define NX_O_WRONLY 01u
#define NX_O_CREAT 0100u
#define NX_O_EXCL 0200u
#define NX_O_NOFOLLOW 0100000u
#define NX_O_DIRECTORY 040000u
#define NX_O_CLOEXEC 02000000u
static int sl_open(const char *path,unsigned flags,unsigned mode){return sys3(5,(unsigned)path,flags,mode);}
static int sl_unlink(const char *path){return sys1(10,(unsigned)path);}
static int sl_close(int fd){return sys1(6,(unsigned)fd);}
static int sl_read(int fd,void *buf,unsigned size){return sys3(3,(unsigned)fd,(unsigned)buf,size);}
static int sl_write(int fd,const void *buf,unsigned size){return sys3(4,(unsigned)fd,(unsigned)buf,size);}
static int sys4(unsigned nr,unsigned a,unsigned b,unsigned c,unsigned d){
    register unsigned r0 __asm__("r0")=a;
    register unsigned r1 __asm__("r1")=b;
    register unsigned r2 __asm__("r2")=c;
    register unsigned r3 __asm__("r3")=d;
    register unsigned r7 __asm__("r7")=nr;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1),"r"(r2),"r"(r3),"r"(r7) : "memory");
    return (int)r0;
}
/* Close every inherited descriptor above 2 in a fork child using raw
 * getdents64/open/close syscalls (no libc, no allocator locks). */
struct nx_dirent64 { unsigned long long ino; long long off; unsigned short reclen; unsigned char type; char name[]; };
static int nx_close_inherited_fds(void){
    char entries[1024] __attribute__((aligned(8)));
    int dir=sl_open("/proc/self/fd",NX_O_DIRECTORY|NX_O_CLOEXEC,0);
    if(dir<0)return -1;
    for(;;){
        int bytes=sys3(217,(unsigned)dir,(unsigned)entries,(unsigned)sizeof entries);
        if(bytes==-4)continue;
        if(bytes<0){sl_close(dir);return -1;}
        if(!bytes)break;
        for(int offset=0;offset<bytes;){
            struct nx_dirent64 *entry=(void *)(entries+offset);
            if(entry->reclen<20||offset+(int)entry->reclen>bytes){sl_close(dir);return -1;}
            unsigned fd=0;const char *p=entry->name;
            while(*p>='0'&&*p<='9')fd=fd*10+(unsigned)(*p++-'0');
            if(!*p&&p!=entry->name&&fd>2&&fd!=(unsigned)dir)sl_close((int)fd);
            offset+=entry->reclen;
        }
    }
    sl_close(dir);return 0;
}

struct settings_config {
    unsigned magic, abi;
    volatile unsigned bootstrapped;
    unsigned select_slot;
    unsigned orig_select;
    unsigned wrapper_addr;
    unsigned pt_func;
    volatile unsigned pt_state;
    unsigned pt_deadline;
    unsigned key_entry;
    unsigned orig_key_handler;
    unsigned custom_enabled;
    unsigned launch_action;
    unsigned last_launch;
    char launch_cmd[128];
    char request_path[96];
    char bootstrap_marker[96];
    char seen[128];
    unsigned menu_abi;
    unsigned menu_installed;
};

__attribute__((visibility("hidden")))
struct settings_config nx_settings_config={0x4e585352,1,0,0,0,0,0,0,0,0,0,0,0,0,{0},{0},{0},{0},1,0};

struct nx_tv { int sec, usec; };

/* Stock Settings integration. The loader fills the 24th shadow row and
 * patches the stock confirmation handler to this blob's entry point. The
 * callback only publishes a one-shot intent file; it never starts services. */
__attribute__((used, aligned(16)))
static unsigned char nx_menu_shadow[24 * 32];
__attribute__((used, aligned(16)))
static unsigned char nx_menu_dummy[64];
__attribute__((used))
static const char nx_menu_label[] = "NXMOD";
static const char nx_menu_request_path[] = "/var/run/nx300m-nxmod-request";
static const char nx_menu_request_fallback[] = "/tmp/nx300m-nxmod-request";

/* Resume the stock handler after its copied prologue. The stock function
 * starts with push {r4,fp,lr}; add fp,sp,#8, so reproduce those two
 * instructions and jump to +8. The original epilogue returns to the caller
 * of this thunk, which is nx_menu_handler. */
__asm__(
    ".syntax unified\n"
    ".text\n"
    ".global nx_menu_orig\n"
    ".type nx_menu_orig,%function\n"
    "nx_menu_orig:\n"
    " push {r4, fp, lr}\n"
    " add fp, sp, #8\n"
    " ldr pc, =0x10600c\n"
    ".size nx_menu_orig, .-nx_menu_orig\n"
    ".ltorg\n"
);
extern int nx_menu_orig(void *self, void *event);

__attribute__((visibility("hidden")))
int nx_menu_handler(void *self, void *event) {
    int type = -1;
    if (event) {
        void **vt = *(void ***)event;
        if (vt) type = ((int (*)(void *))vt[0])(event);
    }
    if (type == 0x3ed && ((int (*)(void))0xa7e3c)() == 0x3b6) {
        sl_unlink(nx_menu_request_path);
        int fd = sl_open(nx_menu_request_path,
                         NX_O_WRONLY|NX_O_CREAT|NX_O_EXCL|NX_O_NOFOLLOW,0600);
        if (fd < 0) {
            sl_unlink(nx_menu_request_fallback);
            fd = sl_open(nx_menu_request_fallback,
                         NX_O_WRONLY|NX_O_CREAT|NX_O_EXCL|NX_O_NOFOLLOW,0600);
        }
        if (fd >= 0) { sl_write(fd, "start\n", 6); sl_close(fd); }
        return 0;
    }
    return nx_menu_orig(self, event);
}

/* Playback keeps a separate visible index. Rebuilding its backing list
 * under a displayed image can leave keys operating on a different item.
 * Consume a successful export only in the stock idle photo view. */
static void album_rescan(unsigned now) {
    static unsigned checked;
    static const char request[]="/var/run/nx300m-bake-rescan";
    if (checked==now || nx_settings_config.pt_func!=NX_PT_FUNC) return;
    if (*(volatile unsigned *)0x4c9c5c!=0x24c0b8 ||
        *(volatile unsigned *)0x4c9c64!=0x4c9f04 ||
        *(volatile unsigned *)0x4c9f04!=0x24c838 ||
        *(volatile unsigned *)0x4de4d4!=1 || *(volatile unsigned *)0x4de4d8 ||
        *(volatile unsigned char *)0x31f0b0) return;
    checked=now;
    if (sys1(224,0)!=sys1(20,0)) return; /* gettid == getpid: UI thread */
    int fd=sl_open(request,NX_O_NOFOLLOW|NX_O_CLOEXEC|04000,0);
    if (fd<0) return;
    sl_close(fd);
    if (sl_unlink(request)<0) return;
    /* getFilename(index) moves the cursor. Snapshot getCurr instead,
     * before Listup invalidates the returned storage. */
    char saved[128];
    unsigned len=0;
    if (((int (*)(void))NX_ALBUM_COUNT)()>0) {
        const char *p=((const char *(*)(unsigned char))NX_ALBUM_CURRENT)(0);
        if (p) while (len<sizeof saved && p[len]) {saved[len]=p[len];len++;}
    }
    ((void (*)(void))NX_ALBUM_RESET)();
    if (len && len<sizeof saved) {
        saved[len]=0;
        ((void (*)(char *))NX_ALBUM_SELECT)(saved);
    }
}

/* Parse an unsigned 32-bit decimal token from [*pp,end), skipping leading
 * spaces. Fails on overflow, missing digits, or a non-space token boundary. */
static int pt_parse_u(unsigned *out, const char **pp, const char *end) {
    const char *p = *pp;
    unsigned v = 0;
    int digits = 0;
    while (p < end && *p == ' ') p++;
    while (p < end && *p >= '0' && *p <= '9') {
        unsigned d = (unsigned)(*p - '0');
        if (v > 429496729u || (v == 429496729u && d > 5u)) return 0;
        v = v * 10u + d;
        digits++;
        p++;
    }
    if (!digits) return 0;
    if (p < end && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') return 0;
    *out = v;
    *pp = p;
    return 1;
}
/* Request body: "pt 1 <tick> <expires_boottime> <camera_pid> <camera_start>". */
static int pt_parse_lease(const char *body, int n, unsigned *expires,
                          unsigned *pid, unsigned *start) {
    if (n < 5 || (body[4] != ' ' && body[4] != '\t')) return 0;
    const char *p = body + 4;
    const char *end = body + n;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p >= end) return 0;
    while (p < end && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    if (!pt_parse_u(expires, &p, end)) return 0;
    if (!pt_parse_u(pid, &p, end)) return 0;
    if (!pt_parse_u(start, &p, end)) return 0;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p == end;
}
/* Integer seconds from /proc/uptime (the monotonic timebase the shell
 * producer uses). Kept separate from now_sec() so request deadline checks
 * compare against the same clock even if an old kernel falls back from
 * CLOCK_BOOTTIME to CLOCK_MONOTONIC inside now_sec(). 0 when unreadable. */
static unsigned pt_uptime_sec(void) {
    int fd = sl_open("/proc/uptime", 0, 0);
    if (fd < 0) return 0;
    char buf[64];
    int n = sl_read(fd, buf, (unsigned)sizeof buf - 1);
    sl_close(fd);
    if (n <= 0) return 0;
    unsigned v = 0;
    int digits = 0;
    for (int i = 0; i < n; i++) {
        char ch = buf[i];
        if (ch >= '0' && ch <= '9') {
            unsigned d = (unsigned)(ch - '0');
            if (v > 429496729u || (v == 429496729u && d > 5u)) return 0;
            v = v * 10u + d;
            digits++;
        } else if (digits) {
            break;
        } else {
            return 0;
        }
    }
    return digits ? v : 0;
}
/* Field 22 (starttime) of /proc/self/stat; 0 when unreadable. */
static unsigned pt_self_start(void) {
    int fd = sl_open("/proc/self/stat", 0, 0);
    if (fd < 0) return 0;
    char buf[256];
    int n = sl_read(fd, buf, (unsigned)sizeof buf - 1);
    sl_close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    int close = -1;
    for (int i = 0; i < n; i++) if (buf[i] == ')') close = i;
    if (close < 0) return 0;
    int i = close + 1;
    for (int field = 3; field <= 22; field++) {
        while (i < n && (buf[i] == ' ' || buf[i] == '\t')) i++;
        if (i >= n) return 0;
        int begin = i;
        if (field < 22) {
            while (i < n && buf[i] != ' ') i++;
        } else {
            while (i < n && buf[i] >= '0' && buf[i] <= '9') i++;
            if (i == begin) return 0;
            const char *p = buf + begin;
            unsigned value = 0;
            if (!pt_parse_u(&value, &p, buf + i)) return 0;
            return value;
        }
    }
    return 0;
}

int nx_ecore_select_wrapper(int nfds, void *rfds, void *wfds, void *efds, void *timeout) {
    struct settings_config *c = &nx_settings_config;
    if (!c->bootstrapped) {
        c->bootstrapped = 1;
        sl_unlink(c->bootstrap_marker);
        int fd = sl_open(c->bootstrap_marker,
                         NX_O_WRONLY|NX_O_CREAT|NX_O_EXCL|NX_O_NOFOLLOW,0600);
        if (fd >= 0) { sl_write(fd, "bootstrap\n", 10); sl_close(fd); }
    }
    unsigned now = now_sec();
    /* Bound every wait so the request file is consumed promptly even
     * when the caller blocks indefinitely (NULL or a very long timeout)
     * and no fd ever becomes ready. The bound is 5 s while pt is
     * inactive, so a first "pt 1" is taken within 5 s instead of
     * waiting for unrelated activity; while pt is active it is
     * min(remaining watchdog, 5 s), so keeper ticks (5 s cadence) and
     * an explicit "pt 0" are read well before the 45 s deadline and a
     * stop is not delayed to the deadline. 5 s here is a hard cap on
     * this wrapper's own wait only: downstream wrappers in the chain
     * (shutter-safe / auto-iso) may shorten it further with their
     * existing 100 ms clamp, never lengthen it, and a shorter caller
     * timeout passes through untouched. No unconditional fast poll is
     * introduced - when nothing is ready the loop wakes at this;
     * cadence when E01/E02 are co-installed is unchanged. */
    void *tmo = timeout;
    struct nx_tv local;
    int clamped = 0;
    {
        int want_sec = 5;
        if (c->pt_state == 1) {
            int rem = (int)(c->pt_deadline - now);
            if (rem < 0) rem = 0;
            if (rem < want_sec) want_sec = rem;
        }
        if (!timeout) {
            local.sec = want_sec; local.usec = 0; tmo = &local; clamped = 1;
        } else {
            struct nx_tv *caller = (struct nx_tv *)timeout;
            if (caller->sec < 0 || caller->sec > want_sec ||
                (caller->sec == want_sec && caller->usec > 0)) {
                local.sec = want_sec; local.usec = 0; tmo = &local; clamped = 1;
            }
        }
    }
    int ret = ((int (*)(int,void*,void*,void*,void*))c->orig_select)(nfds, rfds, wfds, efds, tmo);
    if (clamped && timeout) {
        struct nx_tv *caller = (struct nx_tv *)timeout;
        caller->sec = local.sec; caller->usec = local.usec;
    }
    /* Consume the request file BEFORE the watchdog expiry test below.
     * A wait clamped to the deadline wakes exactly when the deadline
     * expires; testing expiry first would switch pt off and straight
     * back on (pt 0 then pt 1 in the same pass) even though the keeper
     * kept writing fresh ticks throughout the wait. Reading first
     * rolls the deadline on a changed tick (state unchanged, so no
     * duplicate pt call) and takes an explicit "pt 0" at once. The
     * content-change dedup below is unchanged: an unchanged stale
     * tick left behind by a dead keeper does not renew the deadline,
     * so the watchdog still fires 45 s after the last consumed tick. */
    int fd = sl_open(c->request_path, 0, 0);
    if (fd >= 0) {
        char body[128];
        int n = sl_read(fd, body, (unsigned)sizeof body - 1);
        sl_close(fd);
        if (n > 0) {
            body[n] = 0;
            int changed = 0;
            unsigned old_len = 0;
            while (old_len < 127 && c->seen[old_len]) old_len++;
            if (n != (int)old_len) changed = 1;
            for (int i = 0; i < n && !changed; i++)
                if (body[i] != c->seen[i]) changed = 1;
            if (changed) {
                for (int i = 0; i < n && i < 127; i++) c->seen[i] = body[i];
                c->seen[n < 127 ? n : 127] = 0;
                if (body[0]=='p' && body[1]=='t' && body[2]==' ' && c->pt_func &&
                    (body[3]=='0' || body[3]=='1') &&
                    (n == 4 || body[4]==' ' || body[4]=='\t' || body[4]=='\r' || body[4]=='\n')) {
                    if (body[3] == '1') {
                        /* Bind renewals to this exact camera process and a
                         * bounded CLOCK_BOOTTIME deadline. A residual request
                         * from an old/dead consumer (wrong pid/starttime) or
                         * past its deadline can never arm or extend a lease. */
                        unsigned now0 = now_sec();
                        unsigned upnow = pt_uptime_sec();
                        unsigned self_pid = (unsigned)sys1(20, 0);
                        unsigned self_start = pt_self_start();
                        unsigned expires = 0, rpid = 0, rstart = 0;
                        if (now0 && upnow && self_pid && self_start &&
                            pt_parse_lease(body, n, &expires, &rpid, &rstart) &&
                            rpid == self_pid && rstart == self_start &&
                            expires > upnow && expires <= upnow + 50u) {
                            unsigned remaining = expires - upnow;
                            if (remaining > 45u) remaining = 45u;
                            c->pt_deadline = now0 + remaining;
                            if (c->pt_state != 1) {
                                ((void (*)(int))c->pt_func)(1);
                                c->pt_state = 1;
                            }
                        }
                    } else {
                        c->pt_deadline = 0;
                        if (c->pt_state != 0) {
                            ((void (*)(int))c->pt_func)(0);
                            c->pt_state = 0;
                        }
                    }
                } else if (body[0]=='c' && body[1]=='k' && body[2]==' ') {
                    if (body[3] >= '0' && body[3] <= '9')
                        c->custom_enabled = (unsigned)(body[3]-'0') ? 1u : 0u;
                } else if (body[0]=='c' && body[1]=='k' && body[2]=='-' &&
                           body[3]=='a' && body[4]=='c' && body[5]=='t' &&
                           body[6]=='i' && body[7]=='o' && body[8]=='n') {
                    /* "ck-action N": body[2] is '-', so this branch is not
                     * reachable through the space-delimited "ck " test. */
                    unsigned v = 0;
                    int i = 9;
                    while (i < n && (body[i] < '0' || body[i] > '9')) i++;
                    while (i < n && body[i] >= '0' && body[i] <= '9')
                        v = v * 10 + (unsigned)(body[i++] - '0');
                    if (v <= 15) c->launch_action = v;
                }
            }
        }
    }
    /* Watchdog expiry, tested only after the consumption above: a
     * changed tick just read has already rolled pt_deadline (or an
     * explicit "pt 0" already cleared pt_state), so this fires only
     * when no new tick was consumed by the deadline. */
    now = now_sec();
    if (c->pt_state == 1 && c->pt_func && (int)(now - c->pt_deadline) >= 0) {
        ((void (*)(int))c->pt_func)(0);
        c->pt_state = 0;
    }
    if (ret==0) album_rescan(now);
    return ret;
}

void nx_settings_custom_handler(void *event) {
    struct settings_config *c = &nx_settings_config;
    unsigned action = event ? ((unsigned *)event)[2] : 0;
    unsigned now = now_sec();
    if (c->custom_enabled && action == (c->launch_action & 15u) &&
        (int)(now - c->last_launch) >= 2) {
        c->last_launch = now;
        int pid = sys1(2, 0);
        if (pid == 0) {
            /* Double-fork so the camera process can synchronously reap the
             * short-lived first child while the launched panel is adopted by
             * init; no zombie accumulates in the camera process. */
            int grandchild = sys1(2, 0);
            if (grandchild != 0) sys1(1, 0);
            /* Build argv/envp element by element at runtime.
             *
             * A `static char *av[]={"sh",...}` initializer makes the linker
             * bake link-time absolute addresses into .data. The blob is
             * copied to an arbitrary mmap region with no relocation pass, so
             * those words point outside the process and execve fails with
             * EFAULT (measured 0x0e with valid arrays, versus 0x02 for a bad
             * path, which proved the path argument itself was correct).
             * Assigning each element at runtime keeps every pointer valid. */
            static char sh_name[4] = {'s', 'h', 0, 0};
            static char dash_c[4] = {'-', 'c', 0, 0};
            static char env_home[] = "HOME=/root";
            static char env_path[] = "PATH=/bin:/usr/bin:/sbin";
            static char env_display[] = "DISPLAY=:0";
            static char env_root[] = "NX300M_MOD_ROOT=/mnt/mmc/nx300m-mod";
            char *av[4];
            char *ev[6];
            av[0] = sh_name;
            av[1] = dash_c;
            av[2] = c->launch_cmd;
            av[3] = 0;
            ev[0] = env_home;
            ev[1] = env_path;
            ev[2] = env_display;
            ev[3] = env_root;
            ev[4] = 0;
            ev[5] = 0;
            if (nx_close_inherited_fds() == 0)
                sys3(11, (unsigned)"/bin/sh", (unsigned)av, (unsigned)ev);
            sys1(1, 127);
        }
        if (pid > 0) {
            int status = 0;
            for (int attempt = 0; attempt < 16; attempt++) {
                int r = sys4(114, (unsigned)pid, (unsigned)&status, 0, 0);
                if (r != -4) break;
            }
        }
    }
    ((void (*)(void *))c->orig_key_handler)(event);
}
