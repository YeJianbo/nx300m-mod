/* NX300M 1.15 stock Settings-menu extension: add one NXMOD action row.
 *
 * The stock Settings list is a static 23-item table.  This preload copies it
 * to a private 24-item shadow, adds NXMOD, and points every top-level menu
 * table's Settings entry at the shadow.  The stock depth-1 handler is entered
 * through a verified trampoline; only a confirm on NXMOD is consumed.  The
 * handler never starts a service: it publishes a small tmpfs request and
 * returns, so the stock menu remains responsive on every failure path.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#define _LARGEFILE64_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define STOCK_HANDLE       0x106004u
#define STOCK_GET_SVS      0xa7e3cu
#define STOCK_SOURCE       0x2bbb54u
#define STOCK_CHILD        0x3cda40u
#define STOCK_ITEMS        23u
#define NXMOD_ID           0x3b6u
#define REQUEST_DEFAULT    "/var/run/nx300m-nxmod-request"
#define LOG_DEFAULT        "/var/run/nx300m-stock-menu.log"

static const unsigned table_bases[] = {
    0x2bc134, 0x2bc1b4, 0x2bc234, 0x2bc2b4, 0x2bc334, 0x2bc3b4, 0x2bc434,
    0x2bc4b4, 0x2bc534, 0x2bc5b4, 0x2bc634, 0x2bc6b4, 0x2bc734, 0x2bcb14,
    0x2bcb94, 0x2bcc14, 0x2bcc94, 0x2bcd14, 0x2bcd94, 0x2bce14, 0x2bce94,
};

static int (*stock_get_svs)(void);
static void (*stock_handler)(void *, void *);
static unsigned char shadow[(STOCK_ITEMS + 1) * 32] __attribute__((aligned(16)));
static unsigned char dummy_child[64] __attribute__((aligned(16)));
static const char label[] = "NXMOD";
static int installed;

static const char *log_path(void) {
    const char *p = getenv("NX300M_STOCK_MENU_LOG");
    if (p && *p) return p;
    return access("/var/run", W_OK) ? "/tmp/nx300m-stock-menu.log" : LOG_DEFAULT;
}

static const char *request_path(void) {
    const char *p = getenv("NX300M_NXMOD_REQUEST");
    if (p && *p) return p;
    return access("/var/run", W_OK) ? "/tmp/nx300m-nxmod-request" : REQUEST_DEFAULT;
}

static void note(const char *text) {
    write(2, text, strlen(text));
    int fd = open(log_path(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd >= 0) { write(fd, text, strlen(text)); close(fd); }
}

static void note_request(int type, int id) {
    char buf[128];
    int n = snprintf(buf, sizeof buf, "request type=%x id=%x\n", type, id);
    int fd = open(log_path(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd >= 0) { write(fd, buf, (size_t)n); close(fd); }
}

static void emit_request(void) {
    const char *path = request_path();
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno == EEXIST) {
            note("request already pending\n");
        } else {
            char buf[96];
            int n = snprintf(buf, sizeof buf, "request open failed errno=%d\n", errno);
            int log = open(log_path(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
            if (log >= 0) { write(log, buf, (size_t)n); close(log); }
        }
        return;
    }
    char body[64];
    int n = snprintf(body, sizeof body, "start %ld\n", (long)time(0));
    if (n > 0) {
        if (write(fd, body, (size_t)n) != n) note("request write short\n");
    }
    close(fd);
    note("request emitted\n");
}

static void handler(void *self, void *event) {
    int type = -1, id = -1;
    if (event) {
        void **vt = *(void ***)event;
        if (vt) type = ((int (*)(void *))vt[0])(event);
    }
    if (type == 0x3ed && stock_get_svs) id = stock_get_svs();
    if (type == 0x3ed) note_request(type, id);
    if (type == 0x3ed && id == (int)NXMOD_ID) {
        emit_request();
        return;             /* consume only NXMOD; stock menu stays open */
    }
    stock_handler(self, event);
}

static int hook(void *entry, void *replacement, void **original) {
    unsigned char *bridge = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (bridge == MAP_FAILED) return -1;
    memcpy(bridge, entry, 8);
    ((uint32_t *)bridge)[2] = 0xe51ff004u;             /* ldr pc, [pc, #-4] */
    ((uint32_t *)bridge)[3] = (uint32_t)(uintptr_t)entry + 8;
    __builtin___clear_cache((char *)bridge, (char *)bridge + 16);
    if (mprotect(bridge, 4096, PROT_READ | PROT_EXEC)) return -1;
    *original = bridge;
    void *page = (void *)((uintptr_t)entry & ~4095u);
    if (mprotect(page, 4096, PROT_READ | PROT_WRITE | PROT_EXEC)) return -1;
    uint32_t patch[2] = {0xe51ff004u, (uint32_t)(uintptr_t)replacement};
    memcpy(entry, patch, 8);
    __builtin___clear_cache((char *)entry, (char *)entry + 8);
    mprotect(page, 4096, PROT_READ | PROT_EXEC);
    return 0;
}

static int blocked(void) {
    extern int __lxstat64(int, const char *, struct stat64 *);
    const char *paths[] = {
        "/mnt/mmc/nx300m-mod/DISABLED",
        "/usr/lib/nx300m-mod/DISABLED",
    };
    for (unsigned i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        struct stat64 st;
        if (!__lxstat64(3, paths[i], &st)) return 1;
    }
    return 0;
}

static int install(void) {
    note("install begin\n");
    if (blocked()) { note("DISABLED marker\n"); return -1; }

    void *symbol = dlsym(RTLD_DEFAULT, "_ZN22CAPPGUIMenuDepth1State6handleEPK9ISAFEvent");
    void *svs = dlsym(RTLD_DEFAULT, "_ZN15CAPPGUIMenuView6getSVSEv");
    if (symbol && (uintptr_t)symbol != STOCK_HANDLE) {
        note("handler address differs\n"); return -1;
    }
    if (svs && (uintptr_t)svs != STOCK_GET_SVS) {
        note("getSVS address differs\n"); return -1;
    }
    unsigned char *entry = (unsigned char *)STOCK_HANDLE;
    if (memcmp(entry, "\x10\x48\x2d\xe9\x08\xb0\x8d\xe2", 8)) {
        note("handler bytes differ\n"); return -1;
    }
    /* Two passes: verify every stock table entry before changing any. */
    for (unsigned i = 0; i < sizeof table_bases / sizeof table_bases[0]; i++) {
        unsigned char *item = (unsigned char *)(uintptr_t)(table_bases[i] + 3 * 32);
        if (*(uint32_t *)(item + 4) != 0x0023315cu ||
            *(uint32_t *)(item + 0x0c) != 0x17u ||
            *(uint32_t *)(item + 0x10) != STOCK_CHILD) {
            char buf[80];
            int n = snprintf(buf, sizeof buf, "table %x differs\n", table_bases[i]);
            int fd = open(log_path(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
            if (fd >= 0) { write(fd, buf, (size_t)n); close(fd); }
            return -1;
        }
    }
    memcpy(shadow, (const void *)(uintptr_t)STOCK_SOURCE, STOCK_ITEMS * 32);
    note("shadow copied\n");
    memset(shadow + STOCK_ITEMS * 32, 0, 32);
    *(uint32_t *)(shadow + STOCK_ITEMS * 32 + 0) = (uint32_t)(uintptr_t)label;
    *(uint32_t *)(shadow + STOCK_ITEMS * 32 + 8) = NXMOD_ID;
    /* Leaf action row: count 0, but a valid child pointer.  A null child made
     * the stock renderer fault when the Settings tab was first displayed. */
    *(uint32_t *)(shadow + STOCK_ITEMS * 32 + 0x10) = (uint32_t)(uintptr_t)dummy_child;

    stock_get_svs = (int (*)(void))(svs ? svs : (void *)(uintptr_t)STOCK_GET_SVS);
    if (hook((void *)(uintptr_t)STOCK_HANDLE, (void *)handler, (void **)&stock_handler)) {
        note("handler hook failed\n");
        return -1;
    }
    for (unsigned i = 0; i < sizeof table_bases / sizeof table_bases[0]; i++) {
        unsigned char *item = (unsigned char *)(uintptr_t)(table_bases[i] + 3 * 32);
        *(uint32_t *)(item + 0x0c) = STOCK_ITEMS + 1;
        *(uint32_t *)(item + 0x10) = (uint32_t)(uintptr_t)shadow;
    }
    installed = 1;
    note("installed\n");
    return 0;
}

void ecore_main_loop_begin(void) {
    static int once;
    void (*original)(void) = dlsym(RTLD_NEXT, "ecore_main_loop_begin");
    if (!once++ && !installed) install();
    if (original) original();
}

__attribute__((constructor)) static void loaded(void) {
    /* The stock loader may resolve ecore_main_loop_begin through another
     * preload first. Installing here removes that ordering dependency; the
     * main-loop path remains a guarded fallback. */
    if (!installed) install();
}
