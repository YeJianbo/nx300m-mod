#ifndef NX_LUT_TABLE_CACHE_H
#define NX_LUT_TABLE_CACHE_H
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>
/* LOOK-CACHE: a bounded session cache for the original 4380-byte LUT tables.
 *
 * Browsing A -> B -> A re-reads the same small files from the card for every
 * compose and every reference refresh. The local array exists per process;
 * the shared file below lets separate preview-hot children reuse the source
 * tables the panel already prefetched.
 *
 * Freshness is decided by file identity, never by name alone:
 *   - the slot records dev/ino/size/mtime(sec+nsec)/ctime(sec+nsec);
 *   - the entry is re-validated with stat() on every lookup, so an external
 *     App/CLI rewrite, a same-size replacement, or a rename-over invalidates
 *     it immediately;
 *   - the read path re-checks fstat() after opening, so a swap between the
 *     stat and the read cannot be served from either slot;
 *   - a missing or unreadable file drops the entry and returns the error: the
 *     cache never reports a stale table as valid;
 *   - the shared file adds a checksum and the same 10-bit/pad word byte check,
 *     and re-stats the path after copying a shared entry, so a truncated or
 *     corrupted tmpfs file cannot be served as a table.
 *
 * Only raw source tables are cached here. Drafts and saved presets live in
 * their own stores, so evicting a cache slot can neither save nor discard a
 * draft, and the composed tune output keeps its existing byte-for-byte
 * verification in nx_tune_cache(). */
#ifndef NX_TABLE_CACHE_SLOTS
#define NX_TABLE_CACHE_SLOTS 4
#endif
#define NX_TABLE_CACHE_BYTES 4380
/* Shared capacity: a 16-entry prefetch window plus the current table and its
 * optional table-stock3d variant. Entries are keyed by path identity, so a
 * duplicate cannot shadow a rewritten file. Metadata and table bytes are
 * stored in separate arrays: one lookup reads the metadata array once and only
 * the matching slot's 4380-byte body. */
#ifndef NX_TABLE_CACHE_SHARED_SLOTS
#define NX_TABLE_CACHE_SHARED_SLOTS 36
#endif
#define NX_TABLE_CACHE_SHARED_MAGIC 0x4e584c54u /* "NXLT" */
#define NX_TABLE_CACHE_SHARED_VERSION 2u
#define NX_TABLE_CACHE_SHARED_DEFAULT "/var/run/nx300m-lut-table-cache.bin"
struct nx_table_cache_slot {
    int used;
    char path[512];
    dev_t dev; ino_t ino;
    long long size;
    long long mtime_s, mtime_ns, ctime_s, ctime_ns;
    unsigned long long last_use, generation;
    unsigned char data[NX_TABLE_CACHE_BYTES];
};
struct nx_table_cache_disk_header {
    uint32_t magic, version, slots, meta_size, data_size;
    uint64_t clock;
};
struct nx_table_cache_disk_meta {
    uint32_t used, crc;
    uint64_t dev, ino;
    int64_t size, mtime_s, mtime_ns, ctime_s, ctime_ns;
    uint64_t last_use;
    char path[512];
};
static struct nx_table_cache_slot nx_table_cache[NX_TABLE_CACHE_SLOTS];
static unsigned long long nx_table_cache_clock;
static unsigned int nx_table_cache_hits, nx_table_cache_misses, nx_table_cache_reads,
    nx_table_cache_invalidations, nx_table_cache_evictions, nx_table_cache_errors;
static unsigned int nx_table_cache_shared_hits, nx_table_cache_shared_misses,
    nx_table_cache_shared_reads, nx_table_cache_shared_writes,
    nx_table_cache_shared_dedup, nx_table_cache_shared_invalidations,
    nx_table_cache_shared_errors;
/* The camera rootfs carries glibc 2.13, which exports the versioned metadata
 * calls only (every other mod source that checks a path goes through
 * __xstat64 as well). The host fixture links a current glibc, where plain
 * stat()/fstat() exist, so the wrapper picks the matching ABI. */
#if defined(__arm__) || defined(NX_TABLE_CACHE_STAT64)
extern int __xstat64(int, const char *, struct stat64 *);
extern int __fxstat64(int, int, struct stat64 *);
typedef struct stat64 nx_table_stat_t;
static inline int nx_table_stat(const char *path, nx_table_stat_t *st) { return __xstat64(3, path, st); }
static inline int nx_table_fstat(int fd, nx_table_stat_t *st) { return __fxstat64(3, fd, st); }
#else
typedef struct stat nx_table_stat_t;
static inline int nx_table_stat(const char *path, nx_table_stat_t *st) { return stat(path, st); }
static inline int nx_table_fstat(int fd, nx_table_stat_t *st) { return fstat(fd, st); }
#endif
static inline int nx_table_identity_equal(const struct nx_table_cache_slot *s, const nx_table_stat_t *st) {
    return s->dev == (dev_t)st->st_dev && s->ino == (ino_t)st->st_ino && s->size == (long long)st->st_size &&
        s->mtime_s == (long long)st->st_mtim.tv_sec && s->mtime_ns == (long long)st->st_mtim.tv_nsec &&
        s->ctime_s == (long long)st->st_ctim.tv_sec && s->ctime_ns == (long long)st->st_ctim.tv_nsec;
}
/* Compares two metadata snapshots of the same open file. Used to bind the bytes
 * actually read to one inode state: the snapshot taken when the descriptor was
 * opened, and the one taken after the last read. This is metadata equality, not
 * an atomic content snapshot; a writer that rewrites the file inside one
 * filesystem timestamp tick with the same size and inode is still invisible
 * here, which is why writers that mutate published tables in place remain a
 * separate contract (see the note above nx_table_cache_invalidate). */
static inline int nx_table_meta_equal(const nx_table_stat_t *a, const nx_table_stat_t *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
        (long long)a->st_size == (long long)b->st_size &&
        a->st_mtim.tv_sec == b->st_mtim.tv_sec && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
        a->st_ctim.tv_sec == b->st_ctim.tv_sec && a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}
/* Same 10-bit range and per-channel pad-word rule as nx_lut_table_valid(), but
 * over bytes already in hand. preview-hot validates the cached copy instead of
 * opening and reading the same file a second time. */
static inline int nx_table_cache_bytes_valid(const void *data, size_t size) {
    if (!data || size != NX_TABLE_CACHE_BYTES) return 0;
    const uint16_t *values = (const uint16_t *)data;
    for (unsigned int i = 0; i < NX_TABLE_CACHE_BYTES / 2; i++)
        if (values[i] > 1023 || (i % 730 == 729 && values[i])) return 0;
    return 1;
}
static inline unsigned int nx_table_cache_crc(const void *data, size_t size) {
    const unsigned char *p = (const unsigned char *)data;
    unsigned int hash = 2166136261u;
    for (size_t i = 0; i < size; i++) { hash ^= p[i]; hash *= 16777619u; }
    return hash;
}
static inline void nx_table_record_identity(struct nx_table_cache_slot *s, const char *path, const nx_table_stat_t *st) {
    snprintf(s->path, sizeof s->path, "%s", path);
    s->dev = (dev_t)st->st_dev; s->ino = (ino_t)st->st_ino; s->size = (long long)st->st_size;
    s->mtime_s = (long long)st->st_mtim.tv_sec; s->mtime_ns = (long long)st->st_mtim.tv_nsec;
    s->ctime_s = (long long)st->st_ctim.tv_sec; s->ctime_ns = (long long)st->st_ctim.tv_nsec;
    s->used = 1;
}
/* Store one already-validated table in the local array. The whole array is
 * scanned so a matching older slot is dropped and one path has one slot. */
static void nx_table_cache_store_local(const char *path, const nx_table_stat_t *st, const void *data) {
    int stale = -1, empty = -1, lru = -1;
    unsigned long long oldest = ~0ULL;
    for (int i = 0; i < NX_TABLE_CACHE_SLOTS; i++) {
        struct nx_table_cache_slot *s = &nx_table_cache[i];
        if (!s->used) { if (empty < 0) empty = i; continue; }
        if (!strcmp(s->path, path)) {
            s->used = 0; nx_table_cache_invalidations++;
            if (stale < 0) stale = i;
            continue;
        }
        if (s->last_use < oldest) { oldest = s->last_use; lru = i; }
    }
    int victim = stale >= 0 ? stale : (empty >= 0 ? empty : lru);
    if (victim < 0) { nx_table_cache_errors++; return; }
    struct nx_table_cache_slot *s = &nx_table_cache[victim];
    if (s->used) nx_table_cache_evictions++;
    memcpy(s->data, data, NX_TABLE_CACHE_BYTES);
    nx_table_record_identity(s, path, st);
    s->generation = ++nx_table_cache_clock;
    s->last_use = s->generation;
}
static void nx_table_shared_debug(const char *stage, int error) {
    const char *enabled = getenv("NX_TABLE_CACHE_DEBUG");
    if (enabled && *enabled && *enabled != '0')
        fprintf(stderr, "LUT_TABLE_CACHE shared stage=%s errno=%d\n", stage, error);
}
static off_t nx_table_shared_file_size(void) {
    return (off_t)sizeof(struct nx_table_cache_disk_header) +
        (off_t)NX_TABLE_CACHE_SHARED_SLOTS * (off_t)sizeof(struct nx_table_cache_disk_meta) +
        (off_t)NX_TABLE_CACHE_SHARED_SLOTS * (off_t)NX_TABLE_CACHE_BYTES;
}
static off_t nx_table_shared_data_offset(unsigned int slot) {
    return (off_t)sizeof(struct nx_table_cache_disk_header) +
        (off_t)NX_TABLE_CACHE_SHARED_SLOTS * (off_t)sizeof(struct nx_table_cache_disk_meta) +
        (off_t)slot * (off_t)NX_TABLE_CACHE_BYTES;
}
static int nx_table_cache_fd = -2;
static inline void nx_table_cache_after_fork(void) {
    /* flock() is attached to the open file description inherited by fork. */
    if (nx_table_cache_fd >= 0) close(nx_table_cache_fd);
    nx_table_cache_fd = -2;
    memset(nx_table_cache, 0, sizeof nx_table_cache);
}
static int nx_table_shared_fd(void) {
    int fd = nx_table_cache_fd;
    if (fd != -2) return fd;
    const char *file = getenv("NX_TABLE_CACHE_FILE");
    const char *enabled = getenv("NX_TABLE_CACHE_SHARED");
    if ((file && !*file) || (enabled && enabled[0] == '0' && !enabled[1])) return nx_table_cache_fd = -1;
    const char *path = file && *file ? file : NX_TABLE_CACHE_SHARED_DEFAULT;
    const char *slash = strrchr(path, '/');
    char directory[512];
    struct statfs filesystem;
    if (!slash || snprintf(directory, sizeof directory, "%.*s/", (int)(slash - path), path) >= (int)sizeof directory ||
        statfs(directory, &filesystem) || ((unsigned long)filesystem.f_type != 0x01021994UL &&
                                           (unsigned long)filesystem.f_type != 0x858458f6UL)) return nx_table_cache_fd = -1;
    int candidate = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (candidate < 0) { nx_table_shared_debug("open", errno); nx_table_cache_shared_errors++; return nx_table_cache_fd = -1; }
    nx_table_stat_t st;
    off_t need = nx_table_shared_file_size();
    struct nx_table_cache_disk_header header;
    int valid = 0;
    /* glibc 2.13 exports the versioned fd-stat entry only; use the same
     * wrapper as the table read path. */
    if (flock(candidate, LOCK_EX | LOCK_NB)) {
        nx_table_shared_debug("flock", errno);
        close(candidate); nx_table_cache_shared_errors++; return nx_table_cache_fd = -1;
    }
    if (nx_table_fstat(candidate, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid()) {
        nx_table_shared_debug("fstat", errno);
        flock(candidate, LOCK_UN); close(candidate);
        nx_table_cache_shared_errors++; return nx_table_cache_fd = -1;
    }
    if (st.st_size == need && pread(candidate, &header, sizeof header, 0) == (ssize_t)sizeof header &&
        header.magic == NX_TABLE_CACHE_SHARED_MAGIC &&
        header.version == NX_TABLE_CACHE_SHARED_VERSION &&
        header.slots == NX_TABLE_CACHE_SHARED_SLOTS &&
        header.meta_size == sizeof(struct nx_table_cache_disk_meta) &&
        header.data_size == NX_TABLE_CACHE_BYTES) valid = 1;
    if (!valid) {
        memset(&header, 0, sizeof header);
        header.magic = NX_TABLE_CACHE_SHARED_MAGIC;
        header.version = NX_TABLE_CACHE_SHARED_VERSION;
        header.slots = NX_TABLE_CACHE_SHARED_SLOTS;
        header.meta_size = sizeof(struct nx_table_cache_disk_meta);
        header.data_size = NX_TABLE_CACHE_BYTES;
        /* Truncate to zero first so an old, larger body cannot leave valid
         * looking metadata in the extended area. */
        if (ftruncate(candidate, 0)) {
            nx_table_shared_debug("truncate0", errno);
            flock(candidate, LOCK_UN); close(candidate);
            nx_table_cache_shared_errors++; return nx_table_cache_fd = -1;
        }
        if (ftruncate(candidate, need)) {
            nx_table_shared_debug("truncate-need", errno);
            flock(candidate, LOCK_UN); close(candidate);
            nx_table_cache_shared_errors++; return nx_table_cache_fd = -1;
        }
        if (pwrite(candidate, &header, sizeof header, 0) != (ssize_t)sizeof header) {
            nx_table_shared_debug("header-write", errno);
            flock(candidate, LOCK_UN); close(candidate);
            nx_table_cache_shared_errors++; return nx_table_cache_fd = -1;
        }
        nx_table_cache_shared_invalidations++;
    }
    flock(candidate, LOCK_UN);
    return nx_table_cache_fd = candidate;
}
static inline int nx_table_disk_identity_equal(const struct nx_table_cache_disk_meta *e,
    const nx_table_stat_t *st) {
    return e->dev == (uint64_t)st->st_dev && e->ino == (uint64_t)st->st_ino &&
        e->size == (int64_t)st->st_size &&
        e->mtime_s == (int64_t)st->st_mtim.tv_sec && e->mtime_ns == (int64_t)st->st_mtim.tv_nsec &&
        e->ctime_s == (int64_t)st->st_ctim.tv_sec && e->ctime_ns == (int64_t)st->st_ctim.tv_nsec;
}
static inline void nx_table_disk_clear(int fd, unsigned int slot) {
    uint32_t zero = 0;
    off_t offset = (off_t)sizeof(struct nx_table_cache_disk_header) +
        (off_t)slot * (off_t)sizeof(struct nx_table_cache_disk_meta);
    if (pwrite(fd, &zero, sizeof zero, offset) != (ssize_t)sizeof zero) nx_table_cache_shared_errors++;
}
/* The caller re-stats the source after unlocking, so SD metadata I/O never
 * holds the shared RAM cache lock. */
static int nx_table_shared_lookup(int fd, const char *path, const nx_table_stat_t *st, void *out) {
    if (flock(fd, LOCK_EX | LOCK_NB)) { nx_table_cache_shared_errors++; return -EAGAIN; }
    struct nx_table_cache_disk_header header;
    if (pread(fd, &header, sizeof header, 0) != (ssize_t)sizeof header ||
        header.magic != NX_TABLE_CACHE_SHARED_MAGIC ||
        header.version != NX_TABLE_CACHE_SHARED_VERSION ||
        header.slots != NX_TABLE_CACHE_SHARED_SLOTS ||
        header.meta_size != sizeof(struct nx_table_cache_disk_meta) ||
        header.data_size != NX_TABLE_CACHE_BYTES) {
        flock(fd, LOCK_UN); nx_table_cache_shared_errors++;
        return 0;
    }
    struct nx_table_cache_disk_meta meta[NX_TABLE_CACHE_SHARED_SLOTS];
    if (pread(fd, meta, sizeof meta, (off_t)sizeof header) != (ssize_t)sizeof meta) {
        flock(fd, LOCK_UN); nx_table_cache_shared_errors++; return 0;
    }
    uint64_t clock = header.clock;
    for (unsigned int i = 0; i < NX_TABLE_CACHE_SHARED_SLOTS; i++) {
        struct nx_table_cache_disk_meta *entry = &meta[i];
        if (!entry->used || entry->used != 1) continue;
        if (entry->path[sizeof entry->path - 1] != 0 || strcmp(entry->path, path)) continue;
        if (!nx_table_disk_identity_equal(entry, st)) {
            nx_table_disk_clear(fd, i);
            nx_table_cache_shared_invalidations++;
            continue;
        }
        if (out) {
            uint16_t body[NX_TABLE_CACHE_BYTES / 2];
            if (pread(fd, body, sizeof body, nx_table_shared_data_offset(i)) != (ssize_t)sizeof body ||
                entry->crc != nx_table_cache_crc(body, sizeof body) ||
                !nx_table_cache_bytes_valid(body, sizeof body)) {
                nx_table_disk_clear(fd, i);
                nx_table_cache_shared_invalidations++;
                nx_table_cache_shared_errors++;
                continue;
            }
            memcpy(out, body, sizeof body);
            nx_table_cache_shared_reads++;
        }
        entry->last_use = ++clock;
        off_t entry_offset = (off_t)sizeof header +
            (off_t)i * (off_t)sizeof(struct nx_table_cache_disk_meta);
        if (pwrite(fd, &entry->last_use, sizeof entry->last_use,
                   entry_offset + (off_t)offsetof(struct nx_table_cache_disk_meta, last_use)) !=
            (ssize_t)sizeof entry->last_use) nx_table_cache_shared_errors++;
        if (pwrite(fd, &clock, sizeof clock,
                   (off_t)offsetof(struct nx_table_cache_disk_header, clock)) != (ssize_t)sizeof clock)
            nx_table_cache_shared_errors++;
        flock(fd, LOCK_UN);
        return 1;
    }
    flock(fd, LOCK_UN);
    return 0;
}
/* Publish one verified table. A duplicate read (two processes missing the same
 * file at once) only updates the hit age; it does not rewrite the 4380 bytes. */
static void nx_table_shared_store(int fd, const char *path, const nx_table_stat_t *st, const void *data) {
    struct nx_table_cache_disk_meta entry;
    memset(&entry, 0, sizeof entry);
    entry.used = 1; entry.crc = nx_table_cache_crc(data, NX_TABLE_CACHE_BYTES);
    entry.dev = (uint64_t)st->st_dev; entry.ino = (uint64_t)st->st_ino;
    entry.size = (int64_t)st->st_size;
    entry.mtime_s = (int64_t)st->st_mtim.tv_sec; entry.mtime_ns = (int64_t)st->st_mtim.tv_nsec;
    entry.ctime_s = (int64_t)st->st_ctim.tv_sec; entry.ctime_ns = (int64_t)st->st_ctim.tv_nsec;
    if (snprintf(entry.path, sizeof entry.path, "%s", path) >= (int)sizeof entry.path) {
        nx_table_cache_shared_errors++; return;
    }
    if (flock(fd, LOCK_EX | LOCK_NB)) { nx_table_cache_shared_errors++; return; }
    struct nx_table_cache_disk_header header;
    if (pread(fd, &header, sizeof header, 0) != (ssize_t)sizeof header ||
        header.magic != NX_TABLE_CACHE_SHARED_MAGIC ||
        header.version != NX_TABLE_CACHE_SHARED_VERSION ||
        header.slots != NX_TABLE_CACHE_SHARED_SLOTS ||
        header.meta_size != sizeof(struct nx_table_cache_disk_meta) ||
        header.data_size != NX_TABLE_CACHE_BYTES) {
        flock(fd, LOCK_UN); nx_table_cache_shared_errors++; return;
    }
    struct nx_table_cache_disk_meta meta[NX_TABLE_CACHE_SHARED_SLOTS];
    if (pread(fd, meta, sizeof meta, (off_t)sizeof header) != (ssize_t)sizeof meta) {
        flock(fd, LOCK_UN); nx_table_cache_shared_errors++; return;
    }
    int same = -1, empty = -1, lru = -1;
    uint64_t oldest = ~0ULL;
    for (unsigned int i = 0; i < NX_TABLE_CACHE_SHARED_SLOTS; i++) {
        if (!meta[i].used) { if (empty < 0) empty = (int)i; continue; }
        if (meta[i].path[sizeof meta[i].path - 1] != 0) continue;
        if (!strcmp(meta[i].path, path)) { same = (int)i; break; }
        if (meta[i].last_use < oldest) { oldest = meta[i].last_use; lru = (int)i; }
    }
    if (same < 0) same = empty >= 0 ? empty : lru;
    if (same < 0) { flock(fd, LOCK_UN); nx_table_cache_shared_errors++; return; }
    off_t meta_offset = (off_t)sizeof header +
        (off_t)same * (off_t)sizeof(struct nx_table_cache_disk_meta);
    off_t data_offset = nx_table_shared_data_offset((unsigned int)same);
    struct nx_table_cache_disk_meta *existing = &meta[same];
    if (existing->used == 1 && existing->crc == entry.crc &&
        nx_table_disk_identity_equal(existing, st)) {
        unsigned char body[NX_TABLE_CACHE_BYTES];
        if (pread(fd, body, sizeof body, data_offset) == (ssize_t)sizeof body &&
            !memcmp(body, data, sizeof body)) {
            entry.last_use = ++header.clock;
            if (pwrite(fd, &entry.last_use, sizeof entry.last_use,
                       meta_offset + (off_t)offsetof(struct nx_table_cache_disk_meta, last_use)) !=
                (ssize_t)sizeof entry.last_use) nx_table_cache_shared_errors++;
            if (pwrite(fd, &header.clock, sizeof header.clock,
                       (off_t)offsetof(struct nx_table_cache_disk_header, clock)) != (ssize_t)sizeof header.clock)
                nx_table_cache_shared_errors++;
            nx_table_cache_shared_dedup++;
            flock(fd, LOCK_UN);
            return;
        }
    }
    entry.last_use = ++header.clock;
    int ok = pwrite(fd, &entry, sizeof entry, meta_offset) == (ssize_t)sizeof entry &&
        pwrite(fd, data, NX_TABLE_CACHE_BYTES, data_offset) == (ssize_t)NX_TABLE_CACHE_BYTES &&
        pwrite(fd, &header.clock, sizeof header.clock,
               (off_t)offsetof(struct nx_table_cache_disk_header, clock)) == (ssize_t)sizeof header.clock;
    if (ok) nx_table_cache_shared_writes++;
    else {
        nx_table_disk_clear(fd, (unsigned int)same);
        nx_table_cache_shared_errors++;
    }
    flock(fd, LOCK_UN);
}
/* Explicit drop, for a writer that mutates a published table in place. Nothing
 * in this tree calls it today: the in-tree composer publishes composed tables
 * into a content-addressed directory (looks/nx-tune-<hash>/) via mkdir+rename,
 * so those paths are immutable once visible and identity checking is enough.
 * A writer that overwrites looks/<id>/table.d4lut in place, inside one
 * filesystem timestamp tick and with an unchanged size and inode, is invisible
 * to the identity check and must call this after writing. Until such a writer
 * does, the cache contract covers: external rename/replace, size change, any
 * mtime/ctime change, and a change observed between open and the last read. */
static inline void nx_table_cache_invalidate(const char *path) {
    if (!path) return;
    for (int i = 0; i < NX_TABLE_CACHE_SLOTS; i++)
        if (nx_table_cache[i].used && !strcmp(nx_table_cache[i].path, path)) {
            nx_table_cache[i].used = 0;
            nx_table_cache_invalidations++;
        }
    int fd = nx_table_shared_fd();
    if (fd < 0) return;
    if (flock(fd, LOCK_EX | LOCK_NB)) { nx_table_cache_shared_errors++; return; }
    struct nx_table_cache_disk_header header;
    if (pread(fd, &header, sizeof header, 0) != (ssize_t)sizeof header) {
        flock(fd, LOCK_UN); nx_table_cache_shared_errors++; return;
    }
    for (unsigned int i = 0; i < NX_TABLE_CACHE_SHARED_SLOTS; i++) {
        off_t offset = (off_t)sizeof header +
            (off_t)i * (off_t)sizeof(struct nx_table_cache_disk_meta);
        struct nx_table_cache_disk_meta entry;
        if (pread(fd, &entry, sizeof entry, offset) != (ssize_t)sizeof entry) break;
        if (entry.used && entry.path[sizeof entry.path - 1] == 0 && !strcmp(entry.path, path)) {
            nx_table_disk_clear(fd, i);
            nx_table_cache_shared_invalidations++;
            break;
        }
    }
    flock(fd, LOCK_UN);
}
/* A NULL output warms the shared cache for a later reader. A warm entry only
 * needs a matching identity and an LRU touch. The reader still checks the
 * checksum, table contents, and source identity before using the bytes. */
static int nx_table_cache_fetch(const char *path, void *out, size_t size) {
    if (!path || size != NX_TABLE_CACHE_BYTES) return -EINVAL;
    nx_table_stat_t st;
    if (nx_table_stat(path, &st) || !S_ISREG(st.st_mode) || (long long)st.st_size != (long long)size) {
        for (int i = 0; i < NX_TABLE_CACHE_SLOTS; i++)
            if (nx_table_cache[i].used && !strcmp(nx_table_cache[i].path, path))
                nx_table_cache[i].used = 0, nx_table_cache_invalidations++;
        nx_table_cache_errors++;
        return -ENOENT;
    }
    /* The whole slot array is scanned before a victim is chosen. Stopping at the
     * first empty slot would miss a matching entry stored later in the array,
     * re-read the file, and then store a second slot for the same path. */
    for (int i = 0; out && i < NX_TABLE_CACHE_SLOTS; i++) {
        struct nx_table_cache_slot *s = &nx_table_cache[i];
        if (!s->used) continue;
        if (!strcmp(s->path, path)) {
            if (nx_table_identity_equal(s, &st)) {
                memcpy(out, s->data, size);
                s->last_use = ++nx_table_cache_clock;
                nx_table_cache_hits++;
                return 0;
            }
            /* Same path, different file: the cached bytes are no longer this
             * path's content, so drop them instead of shadowing the new file. */
            s->used = 0;
            nx_table_cache_invalidations++;
        }
    }
    int shared = nx_table_shared_fd();
    if (shared < 0 && !out) return -EAGAIN;
    int cached = shared >= 0 ? nx_table_shared_lookup(shared, path, &st, out) : 0;
    if (!out && cached > 0) {
        nx_table_cache_shared_hits++;
        return 0;
    }
    if (!out && cached < 0) return cached;
    if (cached > 0) {
        nx_table_stat_t after;
        if (!nx_table_stat(path, &after) && nx_table_meta_equal(&st, &after)) {
            nx_table_cache_store_local(path, &after, out);
            nx_table_cache_shared_hits++;
            return 0;
        }
        nx_table_cache_shared_invalidations++;
    }
    if (shared >= 0) nx_table_cache_shared_misses++;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) { nx_table_cache_errors++; return -ENOENT; }
    /* Bound the read to one inode state: the descriptor must still be the file
     * the path named, and the file must not have changed while it was read. */
    nx_table_stat_t opened_at, closed_at;
    if (nx_table_fstat(fd, &opened_at) || !nx_table_meta_equal(&opened_at, &st)) {
        close(fd);
        nx_table_cache_invalidations++;
        nx_table_cache_errors++;
        return -EIO;
    }
    uint16_t buffer[NX_TABLE_CACHE_BYTES / 2];
    size_t got = 0;
    while (got < size) {
        ssize_t n = read(fd, (unsigned char *)buffer + got, size - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
    }
    int extra = 0;
    if (got == size) { unsigned char probe; ssize_t n = read(fd, &probe, 1); extra = n != 0; }
    /* Re-checked before close, after the bytes are in hand. A file replaced,
     * truncated or rewritten during the read is rejected: the buffer is dropped
     * before it can reach the caller or a slot. */
    int changed = nx_table_fstat(fd, &closed_at) || !nx_table_meta_equal(&closed_at, &opened_at);
    close(fd);
    nx_table_cache_reads++;
    if (changed) {
        nx_table_cache_invalidations++;
    }
    if (got != size || extra || changed) {
        nx_table_cache_errors++;
        return -EIO;
    }
    if (!out && !nx_table_cache_bytes_valid(buffer, sizeof buffer)) return -EIO;
    if (out) nx_table_cache_store_local(path, &closed_at, buffer);
    if (shared >= 0) nx_table_shared_store(shared, path, &closed_at, buffer);
    if (out) memcpy(out, buffer, size);
    nx_table_cache_misses++;
    return 0;
}
static inline int nx_table_cache_load(const char *path, void *out, size_t size) {
    return out ? nx_table_cache_fetch(path, out, size) : -EINVAL;
}
static inline void nx_table_cache_prefetch(const char *path) {
    (void)nx_table_cache_fetch(path, NULL, NX_TABLE_CACHE_BYTES);
}
static inline void nx_table_cache_summary(const char *where) {
    fprintf(stderr, "LUT_TABLE_CACHE %s slots=%d hits=%u misses=%u reads=%u invalidations=%u evictions=%u errors=%u"
            " shared_hits=%u shared_misses=%u shared_reads=%u shared_writes=%u shared_dedup=%u"
            " shared_invalidations=%u shared_errors=%u\n",
            where, NX_TABLE_CACHE_SLOTS, nx_table_cache_hits, nx_table_cache_misses,
            nx_table_cache_reads, nx_table_cache_invalidations, nx_table_cache_evictions,
            nx_table_cache_errors, nx_table_cache_shared_hits, nx_table_cache_shared_misses,
            nx_table_cache_shared_reads, nx_table_cache_shared_writes, nx_table_cache_shared_dedup,
            nx_table_cache_shared_invalidations, nx_table_cache_shared_errors);
}
#endif
