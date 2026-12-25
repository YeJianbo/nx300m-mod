/* Freestanding NX300M 1.15 Auto ISO ceiling, RAM-blob form (E01).
 *
 * Same semantics as the exposure_controls.so preload bridge
 * (runtime/exposure_controls.c), delivered without a firmware flash
 * or an app restart: the ptrace installer maps this blob into the
 * running camera app, patches the CIQDataRepeater::SetParameter entry
 * to the hook below, and chains the Ecore select slot (inserting
 * below any existing chain owner) so requests are serviced on the
 * main-loop thread.
 *
 * Ceilings: 3200/6400 are the stock UserData codes 0x003b000e/f.
 * 12800/25600 are bridge codes 0x003b0010/11 that never enter the
 * stock preference: UserData stays at 0x003b000f and IQ parameter 37
 * carries the real ceiling. A later stock choice (the menu calls
 * SetParameter with a different stock ceiling) clears the extension;
 * a stock re-assertion of 6400 is rewritten to the selected ceiling.
 * Manual ISO (parameter 36) is never rewritten here. The response
 * line mirrors the preload bridge's 15 fields so one host client
 * validates both owners:
 *   id code before_hex actual_hex applied notified ae_mask
 *   ae_iso_setting ae_iq_max ae_mode ae_sysinfo_max ae_current_sv
 *   stock_actual_hex extended_ready ae_capture_mode
 * File IO is raw syscalls; stock addresses arrive through the config.
 */
#include "auto_iso_ram_stock.h"
#include "auto_iso_ram_config.h"

static inline int sys3(unsigned nr, unsigned a, unsigned b, unsigned c) {
    register unsigned r0 __asm__("r0") = a;
    register unsigned r1 __asm__("r1") = b;
    register unsigned r2 __asm__("r2") = c;
    register unsigned r7 __asm__("r7") = nr;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
    return (int)r0;
}
static inline int sys1(unsigned nr, unsigned a) {
    register unsigned r0 __asm__("r0") = a;
    register unsigned r7 __asm__("r7") = nr;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7) : "memory");
    return (int)r0;
}
static unsigned now_sec(void) {
    /* Expires on the wire is Unix time. Both little-endian ARM syscall
     * layouts return the low seconds word at the start of this buffer. */
    static unsigned clock_call;
    unsigned ts[4] __attribute__((aligned(8)));
    unsigned call = clock_call;
    if (call && sys3(call, 0, (unsigned)ts, 0) >= 0) return ts[0];
    if (call != 403 && sys3(403, 0, (unsigned)ts, 0) >= 0) {
        clock_call = 403;
        return ts[0];
    }
    if (call != 263 && sys3(263, 0, (unsigned)ts, 0) >= 0) {
        clock_call = 263;
        return ts[0];
    }
    return 0;
}
/* ARM EABI/asm-generic fcntl values: O_WRONLY=01, O_CREAT=0100,
 * O_EXCL=0200, O_NOFOLLOW=0100000. O_EXCL plus O_NOFOLLOW keeps the
 * response temp path from following a symlink; stale temps are unlinked
 * before creation so a leftover file can never lock the channel. */
#define NX_O_WRONLY 01u
#define NX_O_CREAT 0100u
#define NX_O_EXCL 0200u
#define NX_O_NOFOLLOW 0100000u
static int sl_open(const char *path, unsigned flags, unsigned mode) { return sys3(5, (unsigned)path, flags, mode); }
static int sl_unlink(const char *path) { return sys1(10, (unsigned)path); }
static int sl_close(int fd) { return sys1(6, (unsigned)fd); }
static int sl_read(int fd, void *buf, unsigned size) { return sys3(3, (unsigned)fd, (unsigned)buf, size); }
static int sl_write(int fd, const void *buf, unsigned size) { return sys3(4, (unsigned)fd, (unsigned)buf, size); }
static int sl_rename(const char *oldp, const char *newp) {
    return sys3(38, (unsigned)oldp, (unsigned)newp, 0);
}
/* The compiler may emit these for struct/array copies even freestanding. */
void *memcpy(void *dst, const void *src, unsigned n) {
    unsigned char *d = dst; const unsigned char *s = src;
    while (n--) *d++ = *s++;
    return dst;
}
void *memset(void *dst, int v, unsigned n) {
    unsigned char *d = dst;
    while (n--) *d++ = (unsigned char)v;
    return dst;
}
int memcmp(const void *a, const void *b, unsigned n) {
    const unsigned char *x = a, *y = b;
    while (n--) { if (*x != *y) return (int)*x - (int)*y; x++; y++; }
    return 0;
}

__attribute__((visibility("hidden")))
struct auto_iso_ram_config nx_auto_iso_config = {NX_AUTO_ISO_RAM_MAGIC, NX_AUTO_ISO_RAM_ABI};

/* Stock-entry trampoline: the relocated first two instructions run
 * verbatim, then control jumps through a literal word the installer
 * pokes with the entry+8 resume address while the mapping is RW.
 * The 1.15 SetParameter prologue (cmp/sub) is PC-independent. */
__asm__(
    ".syntax unified\n"
    ".text\n"
    ".global nx_setparam_orig\n"
    ".type nx_setparam_orig,%function\n"
    "nx_setparam_orig:\n"
    " .word " NX_SETPARAM_P0 "\n"
    " .word " NX_SETPARAM_P1 "\n"
    " ldr pc, [pc, #-4]\n"
    ".size nx_setparam_orig, .-nx_setparam_orig\n"
    ".global nx_setparam_resume_word\n"
    "nx_setparam_resume_word: .word 0\n");
extern int nx_setparam_orig(void *, int, int);

typedef void *(*GetInstanceFn)(void);
typedef int (*GetUserDataFn)(void *, int);
typedef int (*SetUserDataFn)(void *, int, int);
typedef int (*GetIntFn)(void *);

static const int auto_iso_stock_max[16] = {
    125, 160, 200, 250, 320, 400, 500, 640,
    800, 1000, 1250, 1600, 2000, 2500, 3200, 6400};

static void *iq_object(struct auto_iso_ram_config *c) {
    if (!c->iq_instance_slot) return 0;
    return *(void **)c->iq_instance_slot;
}

/* Mirror exposure_iq_access: the IQ singleton must exist and both the
 * writer (this hook's trampoline target) and the getter must be the
 * installer-verified stock addresses in the config. */
static int iq_access(struct auto_iso_ram_config *c, void **iq) {
    void *object = iq_object(c);
    if (!object || !c->get_iso_max || !c->setparam_entry) return 0;
    *iq = object;
    return 1;
}

static unsigned stock_code_for(int iso) {
    for (unsigned i = 0; i < 16; i++)
        if (auto_iso_stock_max[i] == iso) return 0x003b0000u + i;
    return 0;
}

/* Effective bridge raw for a stock UserData value, mirroring
 * exposure_effective_raw: the extended codes appear only while the
 * stock preference sits at 6400 *and* IQ parameter 37 still holds
 * the selected ceiling; anything else is reported as stock and the
 * extension is dropped rather than reported stale. */
static unsigned effective_raw(struct auto_iso_ram_config *c, unsigned stock) {
    unsigned selected = __atomic_load_n(&c->extended_iso, __ATOMIC_RELAXED);
    if (stock != 0x003b000fu) {
        if (selected) __atomic_store_n(&c->extended_iso, 0, __ATOMIC_RELAXED);
        return stock;
    }
    void *iq;
    if (selected && iq_access(c, &iq) &&
        ((GetIntFn)c->get_iso_max)(iq) == (int)selected)
        return selected == 12800 ? 0x003b0010u : 0x003b0011u;
    if (selected) __atomic_store_n(&c->extended_iso, 0, __ATOMIC_RELAXED);
    return stock;
}

int nx_setparam_hook(void *self, int parameter, int value) {
    struct auto_iso_ram_config *c = &nx_auto_iso_config;
    if (parameter == 37) {
        unsigned selected = __atomic_load_n(&c->extended_iso, __ATOMIC_RELAXED);
        void *iq;
        if (selected && iq_access(c, &iq) && iq == self) {
            /* A different stock ceiling is an explicit reset, including
             * menu edits. Do not keep overriding a later stock choice. */
            if (value == 6400) value = (int)selected;
            else if (value != (int)selected)
                __atomic_store_n(&c->extended_iso, 0, __ATOMIC_RELAXED);
            __atomic_add_fetch(&c->intercepts, 1, __ATOMIC_RELAXED);
        }
    }
    return nx_setparam_orig(self, parameter, value);
}

/* Apply one ceiling on the main-loop thread. Returns 0 on success or
 * the preload bridge's negative codes (-118 IQ unavailable, -119 IQ
 * write refused); a SetUserData result is passed through, mirroring
 * exposure_poll. On failure the previous extension is restored. */
static int ram_apply(struct auto_iso_ram_config *c, void *service, unsigned desired) {
    unsigned old_extended = __atomic_load_n(&c->extended_iso, __ATOMIC_RELAXED);
    int result = 0;
    void *iq = 0;
    int extended = desired > 6400;
    if (extended && !iq_access(c, &iq)) return -118;
    __atomic_store_n(&c->extended_iso, 0, __ATOMIC_RELAXED);
    result = ((SetUserDataFn)c->set_user_data)(service, 0x3b,
                (int)(extended ? 0x003b000fu : stock_code_for((int)desired)));
    if (!result && extended) {
        if (nx_setparam_orig(iq, 37, (int)desired) != 1) result = -119;
        else __atomic_store_n(&c->extended_iso, desired, __ATOMIC_RELAXED);
    } else if (!result && old_extended) {
        /* Setting a stock ceiling while UserData already holds it
         * produces no stock notification. Explicitly restore the real
         * IQ ceiling so the readback stays honest. */
        unsigned stock = (unsigned)((GetUserDataFn)c->get_user_data)(service, 0x3b);
        if ((stock & 0xffff0000u) != 0x003b0000u || (stock & 0xffffu) > 15u ||
            !iq_access(c, &iq))
            result = -118;
        else if (nx_setparam_orig(iq, 37, auto_iso_stock_max[stock & 15u]) != 1)
            result = -119;
    } else if (!result) {
        /* No extension was active in this blob, but IQ may still
         * carry a residual extended value from a previous owner
         * (fresh install over a legacy removal left it behind).
         * The same-value stock write above produced no
         * notification, so restore IQ to the stock preference
         * ceiling explicitly whenever it differs; a matching IQ
         * is left untouched, and manual ISO (parameter 36) is
         * never written here. */
        unsigned stock = (unsigned)((GetUserDataFn)c->get_user_data)(service, 0x3b);
        if ((stock & 0xffff0000u) == 0x003b0000u && (stock & 0xffffu) <= 15u &&
            iq_access(c, &iq)) {
            int want = auto_iso_stock_max[stock & 15u];
            if (((GetIntFn)c->get_iso_max)(iq) != want &&
                nx_setparam_orig(iq, 37, want) != 1)
                result = -119;
        }
    }
    if (result) {
        __atomic_store_n(&c->extended_iso, old_extended, __ATOMIC_RELAXED);
        return result;
    }
    __atomic_add_fetch(&c->applies, 1, __ATOMIC_RELAXED);
    return 0;
}

/* Restore the stock ceiling for uninstall, on the main-loop thread.
 * The current stock UserData preference is read here, at apply time
 * -- never a value captured by an earlier client read -- so a menu
 * change made since the extension was set (any of the sixteen
 * stock ceilings, including low ones such as 1600 that the set
 * operation does not accept) wins. UserData is not written at all:
 * only IQ parameter 37 is returned to the current stock ceiling
 * and the extension flag is cleared. Manual ISO (parameter 36) is
 * never written. On failure the previous extension is restored
 * and the negative code refuses the removal. */
static int ram_restore_stock(struct auto_iso_ram_config *c, void *service) {
    unsigned old_extended = __atomic_load_n(&c->extended_iso, __ATOMIC_RELAXED);
    unsigned stock = (unsigned)((GetUserDataFn)c->get_user_data)(service, 0x3b);
    if ((stock & 0xffff0000u) != 0x003b0000u || (stock & 0xffffu) > 15u)
        return -104;
    void *iq = 0;
    if (!iq_access(c, &iq)) return -118;
    int want = auto_iso_stock_max[stock & 15u];
    __atomic_store_n(&c->extended_iso, 0, __ATOMIC_RELAXED);
    if (((GetIntFn)c->get_iso_max)(iq) != want &&
        nx_setparam_orig(iq, 37, want) != 1) {
        __atomic_store_n(&c->extended_iso, old_extended, __ATOMIC_RELAXED);
        return -119;
    }
    __atomic_add_fetch(&c->applies, 1, __ATOMIC_RELAXED);
    return 0;
}

/* Inspect the actual initialized IQ/AE objects; never create a second
 * solver merely to produce a successful-looking preference readback. */
static void ae_state(struct auto_iso_ram_config *c, int state[7]) {
    for (int i = 0; i < 7; i++) state[i] = 0;
    state[6] = -1;
    void *iq = iq_object(c);
    void *ae = c->ae_instance_slot ? *(void **)c->ae_instance_slot : 0;
    if (iq) {
        if (c->get_iso_setting) { state[1] = ((GetIntFn)c->get_iso_setting)(iq); state[0] |= 1; }
        if (c->get_iso_max) { state[2] = ((GetIntFn)c->get_iso_max)(iq); state[0] |= 2; }
        if (c->get_shooting_mode) { state[3] = ((GetIntFn)c->get_shooting_mode)(iq); state[0] |= 4; }
    }
    if (ae) {
        if (c->ae_sysinfo_max) { state[4] = ((GetIntFn)c->ae_sysinfo_max)(ae); state[0] |= 8; }
        if (c->ae_current_sv) { state[5] = ((GetIntFn)c->ae_current_sv)(ae); state[0] |= 16; }
        if (c->ae_capture_mode) state[6] = ((GetIntFn)c->ae_capture_mode)(ae);
    }
}

/* --- small file/parse helpers (poll thread only) ------------------- */

static int sl_read_file(const char *path, char *buf, unsigned size) {
    int fd = sl_open(path, 0, 0);
    if (fd < 0) return -1;
    unsigned used = 0;
    while (used < size - 1) {
        int n = sl_read(fd, buf + used, size - 1 - used);
        if (n < 0) { sl_close(fd); return -1; }
        if (!n) break;
        used += (unsigned)n;
    }
    sl_close(fd);
    buf[used] = 0;
    return (int)used;
}

static void skip_ws(const char **p) {
    while (**p == ' ' || **p == '\t' || **p == '\r' || **p == '\n') (*p)++;
}
static int parse_u32(const char **p, unsigned *out) {
    skip_ws(p);
    if (**p < '0' || **p > '9') return 0;
    unsigned v = 0;
    while (**p >= '0' && **p <= '9') { v = v * 10 + (unsigned)(**p - '0'); (*p)++; }
    *out = v;
    return 1;
}

static unsigned fmt_u32(char *buf, unsigned pos, unsigned v) {
    char tmp[11];
    unsigned n = 0;
    if (!v) { buf[pos++] = '0'; return pos; }
    while (v) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n) buf[pos++] = tmp[--n];
    return pos;
}
static unsigned fmt_i32(char *buf, unsigned pos, int v) {
    if (v < 0) { buf[pos++] = '-'; return fmt_u32(buf, pos, 0u - (unsigned)v); }
    return fmt_u32(buf, pos, (unsigned)v);
}
static unsigned fmt_hex8(char *buf, unsigned pos, unsigned v) {
    static const char hexd[] = "0123456789abcdef";
    for (int shift = 28; shift >= 0; shift -= 4) buf[pos++] = hexd[(v >> shift) & 15u];
    return pos;
}
static unsigned fmt_ch(char *buf, unsigned pos, char ch) { buf[pos++] = ch; return pos; }

static void ram_poll(struct auto_iso_ram_config *c) {
    /* At most once a second even when fds keep the main loop active. */
    unsigned now = now_sec();
    if (now == c->poll_counter) return;
    c->poll_counter = now;

    /* Only extended ceilings need periodic reconciliation. Stock ceilings
     * need no camera calls while idle. Each real request below samples
     * UserData and IQ itself, including the restore before removal. */
    void *known_service = c->svc_instance_slot ? *(void **)c->svc_instance_slot : 0;
    if (__atomic_load_n(&c->extended_iso, __ATOMIC_RELAXED) &&
        known_service && c->get_user_data) {
        unsigned raw = (unsigned)((GetUserDataFn)c->get_user_data)(known_service, 0x3b);
        if ((raw & 0xffff0000u) == 0x003b0000u && (raw & 0xffffu) <= 15u) {
            __atomic_store_n(&c->last_stock, raw, __ATOMIC_RELAXED);
            (void)effective_raw(c, raw);
        }
        void *iq;
        if (iq_access(c, &iq))
            __atomic_store_n(&c->last_iq,
                             (unsigned)((GetIntFn)c->get_iso_max)(iq), __ATOMIC_RELAXED);
    }

    char body[128];
    if (sl_read_file("/var/run/nx300m-auto-iso-request", body, sizeof body) < 0) return;
    unsigned id = 0, expires = 0, operation = 0, requested = 0;
    const char *p = body;
    if (!parse_u32(&p, &id) || !parse_u32(&p, &expires) ||
        !parse_u32(&p, &operation) || !parse_u32(&p, &requested)) return;
    if (!id || id == __atomic_load_n(&c->last_request, __ATOMIC_RELAXED)) return;
    __atomic_store_n(&c->last_request, id, __ATOMIC_RELAXED);

    int result = 0;
    if (now > expires) result = -108;
    if (operation > NX_AUTO_ISO_OP_RESTORE_STOCK) result = -101;
    if (operation == NX_AUTO_ISO_OP_SET &&
        requested != 3200u && requested != 6400u && requested != 12800u && requested != 25600u)
        result = -102;
    /* Restore-stock carries no requested ceiling: ram_restore_stock
     * derives it from the live stock preference at apply time. */

    void *service = 0;
    int before = -1, actual = -1;
    int applied = 0, notified = 0;
    if (!result) {
        if (!c->get_instance || !c->get_user_data || !c->set_user_data) result = -100;
        else {
            service = ((GetInstanceFn)c->get_instance)();
            if (!service) result = -103;
        }
    }
    if (!service) service = known_service;
    if (service && c->get_user_data) {
        unsigned stock_before = (unsigned)((GetUserDataFn)c->get_user_data)(service, 0x3b);
        if (!result && stock_before == 0xffffffffu) result = -104;
        else if (stock_before != 0xffffffffu) {
            c->last_stock = stock_before;
            before = (int)effective_raw(c, stock_before);
        }
    }
    if (!result && operation == 1u) {
        result = ram_apply(c, service, requested);
        if (!result) {
            applied = 1;
            unsigned requested_raw = requested > 6400
                ? (requested == 12800 ? 0x003b0010u : 0x003b0011u)
                : stock_code_for((int)requested);
            notified = before != (int)requested_raw;
        }
    } else if (!result && operation == NX_AUTO_ISO_OP_RESTORE_STOCK) {
        result = ram_restore_stock(c, service);
        if (!result) applied = 1;
    }
    int stock_actual = -1;
    if (service && c->get_user_data) {
        unsigned raw = (unsigned)((GetUserDataFn)c->get_user_data)(service, 0x3b);
        if (raw != 0xffffffffu) {
            stock_actual = (int)raw;
            c->last_stock = raw;
            actual = (int)effective_raw(c, raw);
            void *iq;
            if (iq_access(c, &iq))
                c->last_iq = (unsigned)((GetIntFn)c->get_iso_max)(iq);
        }
    }
    if (!result && operation == NX_AUTO_ISO_OP_RESTORE_STOCK)
        notified = before != actual;
    void *iq;
    int extended_ready = iq_access(c, &iq) ? 1 : 0;
    int ae[7];
    ae_state(c, ae);

    char out[256];
    unsigned pos = 0;
    pos = fmt_u32(out, pos, id); pos = fmt_ch(out, pos, ' ');
    pos = fmt_i32(out, pos, result); pos = fmt_ch(out, pos, ' ');
    pos = fmt_hex8(out, pos, (unsigned)before); pos = fmt_ch(out, pos, ' ');
    pos = fmt_hex8(out, pos, (unsigned)actual); pos = fmt_ch(out, pos, ' ');
    pos = fmt_i32(out, pos, applied); pos = fmt_ch(out, pos, ' ');
    pos = fmt_i32(out, pos, notified); pos = fmt_ch(out, pos, ' ');
    pos = fmt_i32(out, pos, ae[0]); pos = fmt_ch(out, pos, ' ');
    pos = fmt_i32(out, pos, ae[1]); pos = fmt_ch(out, pos, ' ');
    pos = fmt_i32(out, pos, ae[2]); pos = fmt_ch(out, pos, ' ');
    pos = fmt_i32(out, pos, ae[3]); pos = fmt_ch(out, pos, ' ');
    pos = fmt_i32(out, pos, ae[4]); pos = fmt_ch(out, pos, ' ');
    pos = fmt_i32(out, pos, ae[5]); pos = fmt_ch(out, pos, ' ');
    pos = fmt_hex8(out, pos, (unsigned)stock_actual); pos = fmt_ch(out, pos, ' ');
    pos = fmt_i32(out, pos, extended_ready); pos = fmt_ch(out, pos, ' ');
    pos = fmt_i32(out, pos, ae[6]);
    pos = fmt_ch(out, pos, '\n');
    sl_unlink("/var/run/nx300m-auto-iso-response.tmp");
    int fd = sl_open("/var/run/nx300m-auto-iso-response.tmp",
                     NX_O_WRONLY | NX_O_CREAT | NX_O_EXCL | NX_O_NOFOLLOW, 0600);
    if (fd >= 0) {
        sl_write(fd, out, pos);
        sl_close(fd);
        sl_rename("/var/run/nx300m-auto-iso-response.tmp",
                  "/var/run/nx300m-auto-iso-response");
    }
}

struct nx_tv { int sec, usec; };

int nx_ecore_select_wrapper(int nfds, void *rfds, void *wfds, void *efds, void *timeout) {
    struct auto_iso_ram_config *c = &nx_auto_iso_config;
    /* The request poll only changes once a second. A 500 ms ceiling
     * bounds it even when Ecore has no other work. Shorter waits from
     * the caller or a chain owner still take precedence. */
    enum { POLL_MAX_USEC = 500000 };
    struct nx_tv local;
    void *tmo = timeout;
    int clamped = 0;
    if (!timeout) {
        local.sec = 0; local.usec = POLL_MAX_USEC; tmo = &local; clamped = 1;
    } else {
        struct nx_tv *caller = (struct nx_tv *)timeout;
        if (caller->sec != 0 || caller->usec > POLL_MAX_USEC) {
            local.sec = 0; local.usec = POLL_MAX_USEC; tmo = &local; clamped = 1;
        }
    }
    int ret = ((int (*)(int, void *, void *, void *, void *))c->orig_select)(nfds, rfds, wfds, efds, tmo);
    if (clamped && timeout) {
        struct nx_tv *caller = (struct nx_tv *)timeout;
        caller->sec = local.sec;
        caller->usec = local.usec;
    }
    ram_poll(c);
    return ret;
}
