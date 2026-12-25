/* NX300M DRIMeIV LUT adapter. A selected table is forwarded only when the
 * original firmware calls ipcs_3d_lut; this does not invent a reload event.
 * ABI/layout: NX300M 1.15 libudd + CIpcs3DLutD4::SetParam.
 */
extern void *dlsym(void *, const char *);
extern void *fopen(const char *, const char *);
extern unsigned int fread(void *, unsigned int, unsigned int, void *);
extern int fscanf(void *, const char *, ...);
extern int fprintf(void *, const char *, ...);
extern int fclose(void *);
extern int fgetc(void *);
extern int rename(const char *, const char *);
extern int strcmp(const char *, const char *);
extern char *strcpy(char *, const char *);
extern unsigned int strlen(const char *);
extern int snprintf(char *, unsigned int, const char *, ...);
extern int getpid(void);
extern void abort(void);
extern int *__errno_location(void);
extern int gettimeofday(void *, void *);
extern void *stderr;
typedef unsigned int u32;
typedef unsigned short u16;
#include "../mod/metol/mod_paths.h"
enum { WORDS = 730, PLANES = 3, TOTAL_WORDS = WORDS * PLANES, ENOENT = 2 };
/* Linux ARM EABI stat64, as filled by the camera's stock __xstat64. */
struct lut_file_stamp {
    unsigned long long device;
    unsigned char pad0[4];
    u32 old_inode, mode, links, uid, gid;
    unsigned long long rdev;
    unsigned char pad3[4];
    long long size;
    u32 block_size;
    unsigned long long blocks;
    u32 atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
    unsigned long long inode;
};
typedef char lut_stamp_size_check[sizeof(struct lut_file_stamp)==104?1:-1];
typedef char lut_stamp_size_offset_check[__builtin_offsetof(struct lut_file_stamp,size)==48?1:-1];
typedef char lut_stamp_mtime_offset_check[__builtin_offsetof(struct lut_file_stamp,mtime)==80?1:-1];
extern int __xstat64(int, const char *, struct lut_file_stamp *);
static u16 tables[TOTAL_WORDS];
static unsigned int generation, forwarded, table_epoch;
static unsigned int strength = 100;
static int active;
static int composed, triplet_published;
static const char *fallback_stage = "stock";
static char active_path[256];
static char selection_path[256];
static volatile int table_lock;
static void *updated_node;
static unsigned int updated_generation;
static int updated_active;
static unsigned int updated_strength;
static unsigned int updated_epoch;
static char updated_path[256];
static struct lut_file_stamp loaded_stamp;
static int loaded_stamp_valid;
static struct lut_file_stamp selection_stamp;
static int selection_cache_valid;
static unsigned int selection_cached_generation, selection_cached_strength;
static char selection_cached_path[256];
static void *param_update_original, *lut_vtable_symbol, *param_reset_original;
static void *ipcs_3d_lut_original, *factory_red_symbol, *ecore_begin_original;

static void *lut_dlsym(void **slot, void *handle, const char *name) {
    void *value = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (!value) {
        value = dlsym(handle, name);
        if (value) __atomic_store_n(slot, value, __ATOMIC_RELEASE);
    }
    return value;
}
static int same_stamp(const struct lut_file_stamp *a, const struct lut_file_stamp *b) {
    /* Reads update atime; it does not change the table contents. */
    return a->device == b->device && a->inode == b->inode && a->mode == b->mode &&
        a->size == b->size && a->mtime == b->mtime && a->mtime_ns == b->mtime_ns &&
        a->ctime == b->ctime && a->ctime_ns == b->ctime_ns;
}
static int stamp_path(const char *path, struct lut_file_stamp *stamp) {
    return __xstat64(3, path, stamp);
}
static int stamp_stable(const struct lut_file_stamp *stamp) {
    /* Coarse inode timestamps can repeat for writes in the same tick. Only
     * admit a cache entry once the observed stamp is old enough that any later
     * write must carry a different timestamp. Second-granularity filesystems
     * publish zero nanoseconds and need a correspondingly wider settle. */
    struct { long sec, usec; } now;
    if (gettimeofday(&now, (void *)0) != 0) return 0;
    long long now_us = (long long)now.sec * 1000000 + now.usec;
    long long ctime_us = (long long)stamp->ctime * 1000000 + stamp->ctime_ns / 1000;
    long long mtime_us = (long long)stamp->mtime * 1000000 + stamp->mtime_ns / 1000;
    long long settle = (stamp->mtime_ns == 0 && stamp->ctime_ns == 0) ? 2000000 : 25000;
    return now_us - ctime_us >= settle && now_us - mtime_us >= settle;
}

static int valid_path(const char *path) {
    const char *root = nx_mod_root();
    if (!root) return 0;
    while (*root) if (*path++ != *root++) return 0;
    const char *prefix = "/looks/";
    while (*prefix) if (*path++ != *prefix++) return 0;
    if (!*path) return 0;
    for (; *path; path++) {
        if (*path == '.' && path[1] == '.') return 0;
        unsigned char c = (unsigned char)*path;
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == '.' || c == '/')) return 0;
    }
    return 1;
}
static void publish(const char *stage) {
    void *file = fopen("/var/run/nx300m-lut-status.tmp", "w");
    if (!file) return;
    const char *root = nx_mod_root();
    fprintf(file, "{\"guest_pid\":%d,\"root\":\"%s\",\"selection_path\":\"%s\",\"generation\":%u,\"strength\":%u,\"active\":%d,\"forwarded_mask\":%u,\"stage\":\"%s\",\"composition\":\"%s\",\"image_verified\":false}\n",
        getpid(), root ? root : "", selection_path, generation, strength, active, forwarded, stage, active && composed ? "after-stock-3d-lut" : "direct");
    fclose(file);
    rename("/var/run/nx300m-lut-status.tmp", "/var/run/nx300m-lut-status.json");
}
static void select_table(int stock_source) {
    char path[256], counter[16], amount[16], trailing; unsigned int next_generation = 0, next_strength = 100;
    struct lut_file_stamp selection_before, selection_after;
    int selection_stamped = stamp_path("/var/run/nx300m-lut-selection", &selection_before) == 0;
    int selection_missing = !selection_stamped && *__errno_location() == ENOENT;
    int selection_valid = 0;
    if (!selection_missing && selection_stamped && selection_cache_valid &&
        same_stamp(&selection_before, &selection_stamp)) {
        next_generation = selection_cached_generation;
        next_strength = selection_cached_strength;
        strcpy(path, selection_cached_path);
        selection_valid = 1;
    } else if (!selection_missing) {
        void *selection = fopen("/var/run/nx300m-lut-selection", "r");
        if (!selection) {
            selection_missing = 1;
        } else {
            int parsed = fscanf(selection, "%15s %255s %15s %c", counter, path, amount, &trailing);
            fclose(selection);
            if (parsed >= 2) for (unsigned int i = 0; counter[i]; i++) {
                unsigned int digit = (unsigned int)(counter[i]-'0');
                if (digit > 9 || next_generation > 429496729U ||
                    (next_generation == 429496729U && digit > 5)) { parsed = 0; break; }
                next_generation = next_generation * 10 + digit;
            }
            if (parsed == 3) {
                next_strength = 0;
                for (unsigned int i = 0; amount[i]; i++) {
                    if (amount[i] < '0' || amount[i] > '9' || next_strength > 100) { parsed = 0; break; }
                    next_strength = next_strength * 10 + (unsigned int)(amount[i]-'0');
                }
                if (next_strength > 100) parsed = 0;
            }
            if ((parsed == 2 || parsed == 3) && next_generation && valid_path(path)) {
                selection_valid = 1;
                selection_cache_valid = 0;
                if (selection_stamped &&
                    stamp_path("/var/run/nx300m-lut-selection", &selection_after) == 0 &&
                    same_stamp(&selection_before, &selection_after) &&
                    stamp_stable(&selection_after)) {
                    selection_stamp = selection_after;
                    selection_cached_generation = next_generation;
                    selection_cached_strength = next_strength;
                    strcpy(selection_cached_path, path);
                    selection_cache_valid = 1;
                }
            }
        }
    }
    if (!selection_valid) {
        if (selection_missing) {
            selection_cache_valid = 0;
            if (!active && !generation && !selection_path[0] && forwarded == 7 && !strcmp(fallback_stage, "stock")) return;
            active = 0; forwarded = 0; generation = 0; strength = 100; selection_path[0] = 0;
            loaded_stamp_valid = 0;
            fallback_stage = "stock"; return;
        }
        active = 0; forwarded = 0; selection_path[0] = 0; loaded_stamp_valid = 0;
        selection_cache_valid = 0;
        fallback_stage = "invalid-selection"; return;
    }
    strcpy(selection_path, path);
    char direct_path[256];
    strcpy(direct_path, path);
    char candidates[2][256];
    int candidate_composed[2];
    int candidate_count = 0;
    unsigned int length = strlen(path);
    if (stock_source && length >= 12 && !strcmp(path+length-12, "/table.d4lut")) {
        char variant[256];
        int count = snprintf(variant, sizeof variant, "%.*s/table-stock3d.d4lut", (int)(length-12), path);
        if (count > 0 && count < (int)sizeof variant) {
            strcpy(candidates[candidate_count], variant);
            candidate_composed[candidate_count] = 1;
            candidate_count++;
        }
    }
    strcpy(candidates[candidate_count], direct_path);
    candidate_composed[candidate_count] = 0;
    candidate_count++;
    for (int ci = 0; ci < candidate_count; ci++) {
        const char *candidate = candidates[ci];
        int next_composed = candidate_composed[ci];
        struct lut_file_stamp before, after;
        int stamped = stamp_path(candidate, &before) == 0;
        if (stamped && active && loaded_stamp_valid &&
            !strcmp(active_path, candidate) && composed == next_composed &&
            same_stamp(&before, &loaded_stamp)) {
            if (next_generation != generation || next_strength != strength) {
                generation = next_generation; strength = next_strength;
                forwarded = 0;
                fprintf(stderr, "[NX LUT] selected generation=%u strength=%u file=%s bytes=4380\n",
                    generation, strength, active_path);
            }
            return;
        }
        if (!stamped && *__errno_location() == ENOENT) continue;
        void *file = fopen(candidate, "rb");
        if (!file) continue;
        strcpy(path, candidate);
        u16 pending[TOTAL_WORDS];
        unsigned int count = fread(pending, sizeof(u16), TOTAL_WORDS, file);
        int extra = fgetc(file); fclose(file);
        int valid = count == TOTAL_WORDS && extra == -1;
        for (unsigned int i = 0; valid && i < TOTAL_WORDS; i++)
            if (pending[i] > 1023 || (i % WORDS == WORDS-1 && pending[i])) valid = 0;
        if (!valid) {
            active = 0; forwarded = 0; generation = next_generation; strength = next_strength;
            loaded_stamp_valid = 0;
            fallback_stage = "invalid-table"; return;
        }
        int same_table = 1;
        for (unsigned int i = 0; i < TOTAL_WORDS; i++)
            if (tables[i] != pending[i]) { same_table = 0; break; }
        int state_changed = !same_table || !active || next_generation != generation ||
            next_strength != strength || next_composed != composed || strcmp(active_path, path);
        if (!same_table) {
            for (unsigned int i = 0; i < TOTAL_WORDS; i++) tables[i] = pending[i];
            table_epoch++;
        }
        generation = next_generation; strength = next_strength; forwarded = 0; active = 1; composed = next_composed;
        strcpy(active_path, path);
        loaded_stamp_valid = 0;
        if (stamped && stamp_path(candidate, &after) == 0 && same_stamp(&before, &after)) {
            loaded_stamp = after;
            loaded_stamp_valid = stamp_stable(&after);
        }
        if (state_changed)
            fprintf(stderr, "[NX LUT] selected generation=%u strength=%u file=%s bytes=4380\n", generation, strength, path);
        return;
    }
    active = 0; forwarded = 0; generation = next_generation; strength = next_strength;
    loaded_stamp_valid = 0;
    fallback_stage = "missing-table";
}
void parameter_update(void *, void *) __asm__("_ZN17CIpcParameterNode6UpdateEPv");
void parameter_update(void *self, void *parameters) {
    void (*original)(void *, void *) = (void (*)(void *, void *))
        lut_dlsym(&param_update_original, (void *)-1, "_ZN17CIpcParameterNode6UpdateEPv");
    if (!original) { fprintf(stderr, "[NX LUT] original parameter Update unavailable\n"); abort(); }
    void *lut_vtable = lut_dlsym(&lut_vtable_symbol, (void *)0, "_ZTV12CIpcs3DLutD4");
    if (lut_vtable && *(void **)self == (char *)lut_vtable+8) {
        while (__sync_lock_test_and_set(&table_lock, 1)) { }
        select_table(parameters && ((unsigned char *)parameters)[0x83] != 0);
        /* The firmware caches the parameter index, which does not include our
         * selected file. Reset only this node when that extra input changes. */
        int changed = updated_node != self || updated_active != active || updated_epoch != table_epoch ||
            (active && (updated_generation != generation || updated_strength != strength || strcmp(updated_path, active_path)));
        updated_node = self; updated_active = active; updated_generation = generation;
        updated_strength = strength; updated_epoch = table_epoch;
        strcpy(updated_path, active_path);
        __sync_lock_release(&table_lock);
        if (changed) {
            void (*reset)(void *) = (void (*)(void *))
                lut_dlsym(&param_reset_original, (void *)-1, "_ZN17CIpcParameterNode5ResetEv");
            if (!reset) { fprintf(stderr, "[NX LUT] original parameter Reset unavailable\n"); abort(); }
            reset(self);
            fprintf(stderr, "[NX LUT] invalidated stock LUT-node cache; active=%d generation=%u\n", active, generation);
        }
    }
    original(self, parameters);
}
void ipcs_3d_lut(unsigned int channel, const u16 *source) {
    void (*original)(unsigned int, const u16 *) = (void (*)(unsigned int, const u16 *))
        lut_dlsym(&ipcs_3d_lut_original, (void *)-1, "ipcs_3d_lut");
    if (!original) { fprintf(stderr, "[NX LUT] original ipcs_3d_lut unavailable\n"); }
    if (channel >= PLANES) { original(channel, source); return; }
    while (__sync_lock_test_and_set(&table_lock, 1)) { }
    /* Stock SetParam emits channels 0,1,2. Keep one generation for that triplet. */
    if (channel == 0) {
        const u16 *factory_red = (const u16 *)lut_dlsym(&factory_red_symbol, (void *)0, "_ZN12CIpcs3DLutD47m_sRLutE");
        select_table(factory_red && source == factory_red);
        forwarded = 0;
        triplet_published = 0;
    }
    if (active && source && strength) {
        /* Blend with the actual table supplied by this stock path. For the
         * composed variant this retains the factory transform at strength 0;
         * blending against an identity grid here would erase it. */
        if (strength == 100) {
            original(channel, tables + channel * WORDS);
        } else {
            u16 mixed[WORDS];
            const u16 *table = tables + channel * WORDS;
            for (unsigned int i = 0; i < WORDS; i++) {
                unsigned int mix = (unsigned int)source[i] * (100-strength) +
                    (unsigned int)table[i] * strength + 50;
                /* Exact unsigned division by 100 for the full halfword range. */
                mixed[i] = (u16)(((unsigned long long)mix * 0x51eb851fULL) >> 37);
            }
            original(channel, mixed);
        }
        forwarded |= 1U << channel;
    } else {
        original(channel, source);
        forwarded |= 1U << channel;
    }
    if (forwarded == 7 && !triplet_published) {
        const char *stage = active ? (source ? "forwarded-to-stock-api" : "missing-stock-source") : fallback_stage;
        publish(stage);
        triplet_published = 1;
    }
    __sync_lock_release(&table_lock);
}
static int camera_process(void) {
    /* App children inherit LD_PRELOAD. Their constructors must not replace
     * the camera's ready identity when stock code execs a helper command. */
    char command[4096];
    void *file = fopen("/proc/self/cmdline", "rb");
    if (!file) return 0;
    unsigned int bytes = fread(command, 1, sizeof command-1, file);
    fclose(file); command[bytes] = 0;
    for (unsigned int offset = 0; offset < bytes;) {
        const char *name = command+offset;
        for (const char *p = name; *p; p++) if (*p == '/') name = p+1;
        if (!strcmp(name, "di-camera-app-nx300") || !strcmp(name, "di-camera-app")) return 1;
        offset += strlen(command+offset)+1;
    }
    return 0;
}
static void publish_ready(void) {
    const char *root = nx_mod_root();
    if (!root) {
        fprintf(stderr, "[NX LUT] invalid NX300M_MOD_ROOT; custom tables are disabled\n");
        return;
    }
    if (!camera_process()) return;
    void *file = fopen("/var/run/nx300m-lut-hook.tmp", "w");
    if (file) {
        int written = fprintf(file, "%d %s\n", getpid(), root);
        int closed = fclose(file);
        if (written > 0 && !closed && !rename("/var/run/nx300m-lut-hook.tmp", "/var/run/nx300m-lut-hook")) {
            file = fopen("/var/run/nx300m-lut-strength.tmp", "w");
            if (file) {
                written = fprintf(file, "%d %s 1\n", getpid(), root);
                closed = fclose(file);
                if (written > 0 && !closed) rename("/var/run/nx300m-lut-strength.tmp", "/var/run/nx300m-lut-strength");
            }
        }
    }
}
void ecore_main_loop_begin(void) {
    /* The stock launcher forks after ELF constructors. Publish the identity
     * of the process that actually enters the UI loop, as the other bridges do. */
    static int ready_pid;
    int pid = getpid();
    if (ready_pid != pid) { publish_ready(); ready_pid = pid; }
    void (*begin)(void) = (void (*)(void))lut_dlsym(&ecore_begin_original, (void *)-1, "ecore_main_loop_begin");
    if (begin) begin();
}
