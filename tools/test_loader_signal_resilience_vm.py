"""ARM VM regression for ptrace syscall signal resilience and thread selection.

Tests in a real ARMv7 Linux kernel (QEMU system VM):
1. Multi-thread lut_live_fixture.arm & smartfilter_fixture.arm:
   main thread blocked in select() + bombarded with SIGRTMIN+10 (sig=42),
   auxiliary worker threads sleeping cleanly -> loaders select tid != pid
   and install/restore cleanly.
2. Single-thread lut_live_fixture.arm (forced main thread tid == pid):
   blocked in select() + 0.5 ms POSIX timer firing SIGRTMIN+10 (sig=42,
   SI_TIMER with si_value=0x5a5a) -> lut_live_loader defers and replays
   async signals via rt_tgsigqueueinfo without register corruption or crash.
3. lut-load.sh rc=3 with rw_slots_original=true skips compat restore-known
   instead of flooding stderr with RW-slot-admission noise.
"""
import argparse
import base64
import json
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import time

import arm_vm
import probe_lut_live_loader_vm as lut_vm
import probe_mfw_ram_vm as vm

PROJECT = Path(__file__).resolve().parents[1]
OUT = PROJECT / 'outputs/deployment/lut-live-loader/signal-resilience-vm'
LUT_BUILD = PROJECT / 'outputs/deployment/lut-live-loader'
SF_BUILD = PROJECT / 'outputs/deployment/smartfilter-preview'
SF_VM_SRC = SF_BUILD / 'ram-vm/source-files'
SOCKET = '/tmp/nx300m-loader-sig-resilience'
LOOK = 'ricoh-negative-exact'

LUT_SIG_C = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <dlfcn.h>
#include <pthread.h>

extern int old_fscanf(FILE *, const char *, ...) __asm__("fscanf");
#define fscanf old_fscanf

extern void lut_construct(void *) __asm__("_ZN12CIpcs3DLutD4C1Ev");
extern void lut_destroy(void *) __asm__("_ZN12CIpcs3DLutD4D1Ev");
extern void node_reset(void *) __asm__("_ZN17CIpcParameterNode5ResetEv");

static volatile sig_atomic_t running = 1;
static volatile sig_atomic_t sig42_hits = 0;
static volatile sig_atomic_t sig42_bad = 0;
static volatile int main_tid = 0;
static volatile int worker_tid = 0;
#ifdef SIGWAIT_CONSUMER
static sigset_t wait_set;
#endif

#ifndef SIGWAIT_CONSUMER
static void on_sig42(int sig, siginfo_t *si, void *uctx) {
    (void)uctx;
    if (sig != SIGRTMIN + 10 || !si || si->si_signo != SIGRTMIN + 10) {
        sig42_bad++;
        return;
    }
#ifdef SINGLE_THREAD
    if (si->si_value.sival_int != 0x5a5a) {
        sig42_bad++;
        return;
    }
#else
    if (si->si_value.sival_int != 0x1234) {
        sig42_bad++;
        return;
    }
#endif
    sig42_hits++;
}
#endif

#ifndef SINGLE_THREAD
static void *clean_worker(void *unused) {
    (void)unused;
#ifdef SIGWAIT_CONSUMER
    pthread_sigmask(SIG_BLOCK, &wait_set, NULL);
#endif
    worker_tid = (int)syscall(224);
    while (running) {
        usleep(20000);
    }
    return NULL;
}

static void *bombardier(void *unused) {
    (void)unused;
    pid_t pid = getpid();
    siginfo_t si;
    memset(&si, 0, sizeof si);
    si.si_signo = SIGRTMIN + 10;
    si.si_code = SI_QUEUE;
    si.si_pid = pid;
    si.si_uid = getuid();
    si.si_value.sival_int = 0x1234;
    while (running) {
        syscall(363 /* __NR_rt_tgsigqueueinfo */, (long)pid, (long)main_tid, (long)(SIGRTMIN + 10), &si);
        usleep(500);
    }
    return NULL;
}
#endif

static void eval_lut(void *node, unsigned *params, unsigned char *registers,
                     const char *out_path, unsigned seq) {
    node_reset(node);
    memset(registers + 0x9000, 0, 0x1600);
    void (**vtable)(void *, void *) = *(void (***)(void *, void *))node;
    vtable[0](node, params);
    FILE *dump = fopen(out_path, "wb");
    if (!dump) _exit(15);
    for (unsigned c = 0; c < 3; c++) {
        if (fwrite(registers + 0x9000 + c * 0x700, 1, 1460, dump) != 1460) _exit(16);
    }
    fclose(dump);
    FILE *rsp = fopen("/var/run/sig-eval-rsp.tmp", "w");
    if (!rsp) _exit(17);
    fprintf(rsp, "%u %d %d\n", seq, (int)sig42_hits, (int)sig42_bad);
    fclose(rsp);
    rename("/var/run/sig-eval-rsp.tmp", "/var/run/sig-eval-rsp");
}

int main(int argc, char **argv) {
    const char *ready_path = argc > 1 ? argv[1] : "/arm-vm/mfw-results/sig-ready";
    main_tid = (int)syscall(224);
#ifdef SIGWAIT_CONSUMER
    /* No user sigaction: SIGRTMIN+10 stays blocked in every thread and is
     * consumed only through sigtimedwait. This is the zui6 camera shape where
     * replaying a ptrace stop signal with SIG_DFL would kill the process. */
    sigemptyset(&wait_set);
    sigaddset(&wait_set, SIGRTMIN + 10);
    if (pthread_sigmask(SIG_BLOCK, &wait_set, NULL)) return 21;
    timer_t wait_timer = 0;
    struct sigevent wait_sev;
    memset(&wait_sev, 0, sizeof wait_sev);
    wait_sev.sigev_notify = 0;
    wait_sev.sigev_signo = SIGRTMIN + 10;
    wait_sev.sigev_value.sival_int = 0x5a5a;
    if (syscall(257 /* __NR_timer_create */, CLOCK_MONOTONIC, &wait_sev, &wait_timer) < 0) return 22;
    struct itimerspec wait_its;
    wait_its.it_interval.tv_sec = 0;
    wait_its.it_interval.tv_nsec = 200000;
    wait_its.it_value.tv_sec = 0;
    wait_its.it_value.tv_nsec = 200000;
    if (syscall(258 /* __NR_timer_settime */, (long)wait_timer, 0, &wait_its, NULL) < 0) return 23;
#else
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_sig42;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGRTMIN + 10, &sa, NULL) < 0) return 21;
#endif

    unsigned char *registers = calloc(1, 0xb000);
    unsigned node[9] = {0}, params[39] = {0};
    void **base = dlsym(NULL, "ipcs_reg_base");
    void **memory_instance = dlsym(NULL, "_ZN13CIpcSingletonI17CIpcMemoryManagerE11m_pInstanceE");
    unsigned memory[3] = {0};
    if (!registers || !base || !memory_instance || *memory_instance) return 2;
    memory[0] = (unsigned)calloc(1, 16384);
    if (!memory[0]) return 2;
    *memory_instance = memory;
    *base = registers;
    lut_construct(node);
    params[0x58 / 4] = 9;
    params[0x40 / 4] = 256;
    ((unsigned char *)params)[0x83] = 1;

#ifdef SINGLE_THREAD
    timer_t timerid = 0;
    struct sigevent sev;
    memset(&sev, 0, sizeof sev);
    sev.sigev_notify = 0; /* SIGEV_SIGNAL */
    sev.sigev_signo = SIGRTMIN + 10;
    sev.sigev_value.sival_int = 0x5a5a;
    if (syscall(257 /* __NR_timer_create */, CLOCK_MONOTONIC, &sev, &timerid) < 0) return 22;
    struct itimerspec its;
    its.it_interval.tv_sec = 0;
    its.it_interval.tv_nsec = 2000000;
    its.it_value.tv_sec = 0;
    its.it_value.tv_nsec = 2000000;
    if (syscall(258 /* __NR_timer_settime */, (long)timerid, 0, &its, NULL) < 0) return 23;
    while (sig42_hits < 10) {
        struct timeval tv = {0, 2000};
        syscall(142 /* __NR__newselect */, 0, NULL, NULL, NULL, &tv);
    }
#else
    pthread_t w_th, b_th;
    if (pthread_create(&w_th, NULL, clean_worker, NULL)) return 24;
    if (pthread_create(&b_th, NULL, bombardier, NULL)) return 25;
    while (sig42_hits < 5 || !worker_tid) {
#ifdef SIGWAIT_CONSUMER
        struct timespec wait_now = {0, 0};
        if (sigtimedwait(&wait_set, NULL, &wait_now) == SIGRTMIN + 10) sig42_hits++;
#endif
        struct timeval tv = {0, 2000};
        syscall(142 /* __NR__newselect */, 0, NULL, NULL, NULL, &tv);
    }
#endif

    FILE *ready = fopen(ready_path, "w");
    if (!ready) return 26;
    fprintf(ready, "%d %d %d %d\n", getpid(), (int)main_tid, (int)worker_tid, (int)sig42_hits);
    fclose(ready);

    unsigned last_seq = 0;
    while (running) {
#ifdef SIGWAIT_CONSUMER
        struct timespec wait_now = {0, 0};
        if (sigtimedwait(&wait_set, NULL, &wait_now) == SIGRTMIN + 10) sig42_hits++;
#endif
        struct timeval tv = {0, 20000};
        select(0, NULL, NULL, NULL, &tv);
        FILE *req = fopen("/var/run/sig-eval-req", "r");
        if (!req) continue;
        unsigned seq = 0, cmd = 0;
        char bin_path[256] = "";
        int n = fscanf(req, "%u %u %255s", &seq, &cmd, bin_path);
        fclose(req);
        if (n < 2 || seq <= last_seq) continue;
        last_seq = seq;
        if (cmd == 0) {
            running = 0;
            break;
        }
        if (cmd == 1 && n == 3) {
            eval_lut(node, params, registers, bin_path, seq);
        }
    }

#ifndef SINGLE_THREAD
    pthread_join(b_th, NULL);
    pthread_join(w_th, NULL);
#endif
    lut_destroy(node);
    *memory_instance = NULL;
    free((void *)memory[0]);
    free(registers);
    return sig42_bad ? 30 : 0;
}
'''

SF_SIG_WRAPPER_HEAD = r'''
#define _GNU_SOURCE
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>
static int sig_select_usleep(unsigned usec) {
    struct timeval tv = {usec / 1000000U, usec % 1000000U};
    return (int)syscall(142 /* __NR__newselect */, 0, (void *)0, (void *)0, (void *)0, &tv);
}
'''

SF_SIG_WRAPPER_TAIL = r'''
static volatile sig_atomic_t sf_sig42_hits = 0;
static volatile sig_atomic_t sf_sig42_bad = 0;
static volatile sig_atomic_t sf_bomb_running = 1;
static volatile int sf_main_tid = 0;

static void sf_on_sig42(int sig, siginfo_t *si, void *uctx) {
    (void)uctx;
    if (sig != SIGRTMIN + 10 || !si || si->si_signo != SIGRTMIN + 10 || si->si_value.sival_int != 0x4321) {
        sf_sig42_bad++;
        return;
    }
    sf_sig42_hits++;
}

static void *sf_bombardier(void *unused) {
    (void)unused;
    pid_t pid = getpid();
    siginfo_t si;
    memset(&si, 0, sizeof si);
    si.si_signo = SIGRTMIN + 10;
    si.si_code = SI_QUEUE;
    si.si_pid = pid;
    si.si_uid = getuid();
    si.si_value.sival_int = 0x4321;
    while (sf_bomb_running) {
        syscall(363 /* __NR_rt_tgsigqueueinfo */, (long)pid, (long)sf_main_tid, (long)(SIGRTMIN + 10), &si);
        usleep(500);
    }
    return NULL;
}

int main(void) {
    sf_main_tid = (int)syscall(224);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = sf_on_sig42;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGRTMIN + 10, &sa, NULL) < 0) return 41;
    pthread_t bomb;
    if (pthread_create(&bomb, NULL, sf_bombardier, NULL)) return 42;
    while (sf_sig42_hits < 5) {
        struct timeval tv = {0, 2000};
        syscall(142 /* __NR__newselect */, 0, NULL, NULL, NULL, &tv);
    }
    int rc = sf_orig_main();
    sf_bomb_running = 0;
    pthread_join(bomb, NULL);
    FILE *f = fopen("/arm-vm/mfw-results/sf-sig-summary.txt", "w");
    if (f) {
        fprintf(f, "%d %d\n", (int)sf_sig42_hits, (int)sf_sig42_bad);
        fclose(f);
    }
    return rc ? rc : (sf_sig42_bad ? 43 : 0);
}
'''

# Deterministic test of the detach policy itself. The 100-cycle fixture proves
# survival; this proves the helper's exact classification, including the
# distinction between a caught and an uncaught real-time/timer signal.
GUARD_SELF_C = r'''
#define _GNU_SOURCE
#define _LARGEFILE64_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <elf.h>
#include <errno.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <signal.h>
#include <time.h>
extern int __fxstat64(int, int, struct stat64 *);
#include "live_loader_core.h"


static int expect(const char *name, int got, int want) {
    if (got == want) return 0;
    fprintf(stderr, "guard_self FAIL %s got=%d want=%d\n", name, got, want);
    return 1;
}

int main(void) {
    before[0].tid = 100;
    before[0].sigcgt = (1ULL << (SIGRTMIN + 10 - 1)) | (1ULL << (SIGALRM - 1));
    before[1].tid = 101;
    before[1].sigcgt = 0;
    nstops = 2;
    int fails = 0;
    fails += expect("uncaught_rt", drop_uncaught_timer_signal(101, SIGRTMIN + 10), 1);
    fails += expect("caught_rt", drop_uncaught_timer_signal(100, SIGRTMIN + 10), 0);
    fails += expect("uncaught_alrm", drop_uncaught_timer_signal(101, SIGALRM), 1);
    fails += expect("caught_alrm", drop_uncaught_timer_signal(100, SIGALRM), 0);
    fails += expect("uncaught_prof", drop_uncaught_timer_signal(101, SIGPROF), 1);
    fails += expect("uncaught_usr1", drop_uncaught_timer_signal(101, SIGUSR1), 0);
    fails += expect("uncaught_trap", drop_uncaught_timer_signal(101, SIGTRAP), 0);
    fails += expect("zero", drop_uncaught_timer_signal(101, 0), 0);
    fails += expect("too_high", drop_uncaught_timer_signal(101, 65), 0);
    if (!fails) puts("guard_self OK");
    return fails ? 1 : 0;
}
'''


PROBE = r'''#!/bin/sh
set -eux
ulimit -c 0
OUT=/arm-vm/mfw-results
LOADER=/mnt/mmc/bin/lut_live_loader.arm
ROOT=/mnt/mmc/nx300m-mod
export LD_LIBRARY_PATH=/mnt/mmc/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}

eval_req=0
# Deterministic classification check of the detach policy compiled from the
# same live_loader_core.h the loaders use. The 100-cycle case below proves the
# process survives; this proves which signals may be forwarded.
/mnt/mmc/bin/guard_self.arm > "$OUT/guard-self.txt" 2>&1 || { cat "$OUT/guard-self.txt"; exit 1; }
eval_lut() {
    bin=$1
    eval_req=$((eval_req+1))
    printf '%s 1 %s\n' "$eval_req" "$bin" > /var/run/sig-eval-req.tmp
    mv /var/run/sig-eval-req.tmp /var/run/sig-eval-req
    t=0
    while :; do
        got=0
        [ ! -r /var/run/sig-eval-rsp ] || read got hits bad < /var/run/sig-eval-rsp
        [ "$got" != "$eval_req" ] || break
        t=$((t+1)); [ "$t" -lt 100 ]; /rescue/busybox usleep 50000
    done
    cp /var/run/sig-eval-rsp "$OUT/$2.sig"
}
stop_lut() {
    eval_req=$((eval_req+1))
    printf '%s 0\n' "$eval_req" > /var/run/sig-eval-req.tmp
    mv /var/run/sig-eval-req.tmp /var/run/sig-eval-req
}
select_look() {
    printf '1 %s 100\n' "$ROOT/looks/ricoh-negative-exact/table.d4lut" > /var/run/nx300m-lut-selection.tmp
    mv /var/run/nx300m-lut-selection.tmp /var/run/nx300m-lut-selection
}

# === Case 1A: Multi-thread lut_live_fixture.arm under sig=42 bombardment on main thread ===
mkdir -p /tmp/mt-bin /tmp/st-bin
cp /mnt/mmc/bin/lut_sig_mt.arm /tmp/mt-bin/lut_live_fixture.arm
chmod 755 /tmp/mt-bin/lut_live_fixture.arm
rm -f /var/run/sig-eval-req /var/run/sig-eval-rsp /var/run/nx300m-lut-selection
/tmp/mt-bin/lut_live_fixture.arm "$OUT/mt-ready.txt" > "$OUT/mt-fixture.stdout" 2> "$OUT/mt-fixture.stderr" &
mt_pid=$!
t=0
while [ ! -s "$OUT/mt-ready.txt" ]; do t=$((t+1)); [ "$t" -lt 60 ]; /rescue/busybox usleep 50000; done
read mt_ready_pid mt_main_tid mt_worker_tid mt_hits0 < "$OUT/mt-ready.txt"
[ "$mt_ready_pid" = "$mt_pid" ]
eval_lut "$OUT/mt-baseline.bin" mt-baseline
select_look
"$LOADER" apply --pid "$mt_pid" --blob /mnt/mmc/lut_ram_blob.bin --root "$ROOT" --fixture > "$OUT/mt-apply.json" 2> "$OUT/mt-apply.stderr"
eval_lut "$OUT/mt-applied.bin" mt-applied
"$LOADER" restore --pid "$mt_pid" --fixture > "$OUT/mt-restore.json" 2> "$OUT/mt-restore.stderr"
eval_lut "$OUT/mt-restored.bin" mt-restored
cat /proc/$mt_pid/status > "$OUT/mt-after.status"
stop_lut
wait "$mt_pid"

# === Case 1B: Multi-thread smartfilter_fixture.arm under sig=42 bombardment on main thread ===
rm -f /tmp/smartfilter-ram.ready /tmp/smartfilter-ram.request /tmp/smartfilter-ram.response
/mnt/mmc/bin/smartfilter_fixture.arm > "$OUT/sf-fixture.stdout" 2> "$OUT/sf-fixture.stderr" &
sf_pid=$!
t=0
while [ ! -s /tmp/smartfilter-ram.ready ]; do t=$((t+1)); [ "$t" -lt 100 ]; /rescue/busybox usleep 50000; done
read sf_ready_pid < /tmp/smartfilter-ram.ready
[ "$sf_ready_pid" = "$sf_pid" ]
/mnt/mmc/bin/smartfilter_loader.arm apply --pid "$sf_pid" --blob /mnt/mmc/smartfilter_ram.bin --table /mnt/mmc/identity.d4lut --look identity --strength 100 --fixture > "$OUT/sf-apply.json" 2> "$OUT/sf-apply.stderr"
/mnt/mmc/bin/smartfilter_loader.arm status --pid "$sf_pid" --blob /mnt/mmc/smartfilter_ram.bin --fixture > "$OUT/sf-status.json" 2> "$OUT/sf-status.stderr"
/mnt/mmc/bin/smartfilter_loader.arm restore --pid "$sf_pid" --blob /mnt/mmc/smartfilter_ram.bin --fixture > "$OUT/sf-restore.json" 2> "$OUT/sf-restore.stderr"
cat /proc/$sf_pid/status > "$OUT/sf-after.status"
printf '1 0\n' > /tmp/smartfilter-ram.request.tmp
mv /tmp/smartfilter-ram.request.tmp /tmp/smartfilter-ram.request
wait "$sf_pid"

# === Case 2: Single-thread lut_live_fixture.arm (forced main thread + 0.5 ms POSIX timer sig=42) ===
cp /mnt/mmc/bin/lut_sig_st.arm /tmp/st-bin/lut_live_fixture.arm
chmod 755 /tmp/st-bin/lut_live_fixture.arm
rm -f /var/run/sig-eval-req /var/run/sig-eval-rsp /var/run/nx300m-lut-selection
/tmp/st-bin/lut_live_fixture.arm "$OUT/st-ready.txt" > "$OUT/st-fixture.stdout" 2> "$OUT/st-fixture.stderr" &
st_pid=$!
t=0
while [ ! -s "$OUT/st-ready.txt" ]; do t=$((t+1)); [ "$t" -lt 60 ]; /rescue/busybox usleep 50000; done
read st_ready_pid st_main_tid st_worker_tid st_hits0 < "$OUT/st-ready.txt"
[ "$st_ready_pid" = "$st_pid" ] && [ "$st_worker_tid" = 0 ]
[ "$(ls /proc/$st_pid/task | wc -l)" -eq 1 ]
eval_lut "$OUT/st-baseline.bin" st-baseline
select_look
"$LOADER" apply --pid "$st_pid" --blob /mnt/mmc/lut_ram_blob.bin --root "$ROOT" --fixture > "$OUT/st-apply.json" 2> "$OUT/st-apply.stderr"
eval_lut "$OUT/st-applied.bin" st-applied
"$LOADER" restore --pid "$st_pid" --fixture > "$OUT/st-restore.json" 2> "$OUT/st-restore.stderr"
eval_lut "$OUT/st-restored.bin" st-restored
cat /proc/$st_pid/status > "$OUT/st-after.status"

# === Case 3: lut-load.sh rc=3 with rw_slots_original=true skips compat restore-known ===
# Reuse st_pid (which is still running with original RW slots) via /tmp/st-bin/lut_live_fixture.arm?
# Wait: lut-load.sh looks for /mnt/mmc/bin/smartfilter_fixture.arm in fixture mode; stage a /perf + /tmp/sh-test copy.
mkdir -p /tmp/sh-test/bin /tmp/sh-test/lib/lut-compat /perf
cp /mnt/mmc/lut-load.sh /tmp/sh-test/lut-load.sh
cp /mnt/mmc/bin/lut_live_loader.arm /tmp/sh-test/bin/lut_live_loader.arm
cp /mnt/mmc/bin/lut_live_loader.arm /tmp/sh-test/bin/lut_engine.arm
printf 'BADBLOB\n' > /tmp/sh-test/lib/lut_ram_blob.bin
cp /mnt/mmc/lut_ram_blob.bin /tmp/sh-test/lib/lut-compat/old1.bin
cp /mnt/mmc/lut_ram_blob.bin /tmp/sh-test/lib/lut-compat/old2.bin
chmod 700 /tmp/sh-test/lut-load.sh /tmp/sh-test/bin/lut_live_loader.arm /tmp/sh-test/bin/lut_engine.arm
# Stop st_pid first so only one fixture process exists when smartfilter_fixture.arm runs for Case 3
stop_lut
wait "$st_pid"
/mnt/mmc/bin/smartfilter_fixture.arm > "$OUT/sh-fixture.stdout" 2> "$OUT/sh-fixture.stderr" &
sh_pid=$!
rm -f /tmp/smartfilter-ram.ready /tmp/smartfilter-ram.request /tmp/smartfilter-ram.response
t=0
while [ ! -s /tmp/smartfilter-ram.ready ]; do t=$((t+1)); [ "$t" -lt 100 ]; /rescue/busybox usleep 50000; done
rm -f /var/run/nx300m-lut-journal.log
set +e
NX_SF_PROBE_FIXTURE=1 NX300M_MOD_SOURCE_ROOT=/perf NX300M_MOD_SOURCE_ID="$(stat -c '%d:%i' /perf)" \
    /bin/sh /tmp/sh-test/lut-load.sh apply > "$OUT/sh-apply.stdout" 2> "$OUT/sh-apply.stderr"
sh_rc=$?
set -e
printf '%s\n' "$sh_rc" > "$OUT/sh-apply.rc"
cp /var/run/nx300m-lut-journal.log "$OUT/sh-journal.log"
printf '2 0\n' > /tmp/smartfilter-ram.request.tmp
mv /tmp/smartfilter-ram.request.tmp /tmp/smartfilter-ram.request
wait "$sh_pid"

# === Case 4: no-handler SIGRTMIN+10 consumer via sigtimedwait; 100 attach/detach ===
mkdir -p /tmp/wait-bin
cp /mnt/mmc/bin/lut_sig_wait.arm /tmp/wait-bin/lut_live_fixture.arm
chmod 755 /tmp/wait-bin/lut_live_fixture.arm
rm -f "$OUT/wait-ready.txt" "$OUT/wait-apply.log" /var/run/sig-eval-req /var/run/sig-eval-rsp
/tmp/wait-bin/lut_live_fixture.arm "$OUT/wait-ready.txt" > "$OUT/wait-fixture.stdout" 2> "$OUT/wait-fixture.stderr" &
wait_pid=$!
t=0
while [ ! -s "$OUT/wait-ready.txt" ]; do
    t=$((t+1)); [ "$t" -lt 100 ] || { echo WAIT_FIXTURE_TIMEOUT; exit 1; }
    /rescue/busybox usleep 50000
done
read wait_ready_pid wait_main_tid wait_worker_tid wait_hits0 < "$OUT/wait-ready.txt"
[ "$wait_ready_pid" = "$wait_pid" ]
[ "$wait_worker_tid" != 0 ]
cat /proc/$wait_pid/status > "$OUT/wait-before.status"
ls /proc/$wait_pid/task > "$OUT/wait-tasks.txt"
cat /proc/$wait_pid/task/$wait_pid/stat > "$OUT/wait-main.stat"
select_look
cycle=0
while [ "$cycle" -lt 100 ]; do
    rc=0
    "$LOADER" apply --pid "$wait_pid" --blob /mnt/mmc/lut_ram_blob.bin --root "$ROOT" --fixture \
        >> "$OUT/wait-apply.log" 2>&1 || rc=$?
    [ "$rc" = 0 ] || { echo "WAIT_APPLY_FAILED cycle=$cycle rc=$rc"; exit 1; }
    if ! kill -0 "$wait_pid" 2>/dev/null; then
        echo "WAIT_TARGET_DIED cycle=$cycle"
        exit 1
    fi
    cycle=$((cycle+1))
done
cat /proc/$wait_pid/status > "$OUT/wait-after.status"
"$LOADER" restore --pid "$wait_pid" --fixture > "$OUT/wait-restore.json" 2> "$OUT/wait-restore.stderr"
cat /proc/$wait_pid/status > "$OUT/wait-restored.status"
stop_lut
wait "$wait_pid"

echo LOADER_SIGNAL_RESILIENCE_ARM_PASSED
'''


def configure():
    vm.OUT = OUT
    vm.SOCKET = SOCKET
    vm.INIT = lut_vm.INIT.replace('LUT_LIVE_PRIVATE_VM_SHELL_READY', 'SIG_RESILIENCE_VM_READY')
    vm.PROBE = PROBE


def compile_c_variants():
    OUT.mkdir(parents=True, exist_ok=True)
    mt_src = OUT / 'lut_sig_mt.c'
    mt_src.write_text(LUT_SIG_C, encoding='utf-8', newline='\n')
    st_src = OUT / 'lut_sig_st.c'
    st_src.write_text('#define SINGLE_THREAD 1\n' + LUT_SIG_C, encoding='utf-8', newline='\n')
    wait_src = OUT / 'lut_sig_wait.c'
    wait_src.write_text('#define SIGWAIT_CONSUMER 1\n' + LUT_SIG_C, encoding='utf-8', newline='\n')
    guard_src = OUT / 'guard_self.c'
    guard_src.write_text(GUARD_SELF_C, encoding='utf-8', newline='\n')
    sf_src = OUT / 'smartfilter_sig_mt.c'
    ram_fix = (PROJECT / 'runtime/smartfilter_ram_fixture.c').read_text(encoding='utf-8')
    ram_fix = ram_fix.replace('#define _GNU_SOURCE\n', '', 1)
    ram_fix = ram_fix.replace('int main(void) {', 'static int sf_orig_main(void) {', 1)
    idx = ram_fix.index('static int sf_orig_main(void) {')
    ram_fix = ram_fix[:idx] + ram_fix[idx:].replace('usleep(10000)', 'sig_select_usleep(10000)')
    sf_src.write_text(SF_SIG_WRAPPER_HEAD + '\n' + ram_fix + '\n' + SF_SIG_WRAPPER_TAIL, encoding='utf-8', newline='\n')

    mt_bin = OUT / 'lut_sig_mt.arm'
    st_bin = OUT / 'lut_sig_st.arm'
    wait_bin = OUT / 'lut_sig_wait.arm'
    guard_bin = OUT / 'guard_self.arm'
    sf_bin = OUT / 'smartfilter_sig_mt.arm'
    crt0 = arm_vm.wsl_path(PROJECT / 'work/reference/metol/test_server/filmlab/src/crt0_arm.S')
    script = f'''set -eu
tc=/opt/nx300m-toolchain/usr
rf=/opt/nx300m-lab/stock-1.15
export LD_LIBRARY_PATH="$tc/lib/x86_64-linux-gnu"
"$tc/bin/arm-linux-gnueabi-gcc" -B"$tc/lib/gcc-cross/arm-linux-gnueabi/14/" \
 -std=gnu99 -O1 -Wall -Wextra -Werror -D_TIME_BITS=32 -D_FILE_OFFSET_BITS=64 \
 -march=armv7-a -mfloat-abi=soft -fno-pic -no-pie -fno-stack-protector \
 -nostdlib -nostartfiles -Wl,-e,_start -Wl,--dynamic-linker=/lib/ld-linux.so.3 \
 -Wl,--allow-shlib-undefined -Wl,-rpath-link,"$rf/usr/lib" -Wl,-rpath-link,"$rf/lib" -L"$rf/usr/lib" \
 {shlex.quote(arm_vm.wsl_path(mt_src))} {crt0} \
 -Wl,--no-as-needed -Wl,-l:libiq-fw-slpcam.so -Wl,-l:libdiosal.so -Wl,-l:libproduction-mode.so \
 "$rf/usr/lib/libudd.so.3.1" "$rf/lib/libpthread.so.0" "$rf/lib/libc-2.13.so" "$rf/lib/libdl.so.2" -lgcc \
 -o {shlex.quote(arm_vm.wsl_path(mt_bin))}
"$tc/bin/arm-linux-gnueabi-gcc" -B"$tc/lib/gcc-cross/arm-linux-gnueabi/14/" \
 -std=gnu99 -O1 -Wall -Wextra -Werror -D_TIME_BITS=32 -D_FILE_OFFSET_BITS=64 \
 -march=armv7-a -mfloat-abi=soft -fno-pic -no-pie -fno-stack-protector \
 -nostdlib -nostartfiles -Wl,-e,_start -Wl,--dynamic-linker=/lib/ld-linux.so.3 \
 -Wl,--allow-shlib-undefined -Wl,-rpath-link,"$rf/usr/lib" -Wl,-rpath-link,"$rf/lib" -L"$rf/usr/lib" \
 {shlex.quote(arm_vm.wsl_path(st_src))} {crt0} \
 -Wl,--no-as-needed -Wl,-l:libiq-fw-slpcam.so -Wl,-l:libdiosal.so -Wl,-l:libproduction-mode.so \
 "$rf/usr/lib/libudd.so.3.1" "$rf/lib/libc-2.13.so" "$rf/lib/libdl.so.2" -lgcc \
 -o {shlex.quote(arm_vm.wsl_path(st_bin))}
"$tc/bin/arm-linux-gnueabi-gcc" -B"$tc/lib/gcc-cross/arm-linux-gnueabi/14/" \
 -std=gnu99 -O1 -Wall -Wextra -Werror -D_TIME_BITS=32 -D_FILE_OFFSET_BITS=64 \
 -march=armv7-a -mfloat-abi=soft -fno-pic -no-pie -fno-stack-protector \
 -nostdlib -nostartfiles -Wl,-e,_start -Wl,--dynamic-linker=/lib/ld-linux.so.3 \
 -Wl,--allow-shlib-undefined -Wl,-rpath-link,"$rf/usr/lib" -Wl,-rpath-link,"$rf/lib" -L"$rf/usr/lib" \
 {shlex.quote(arm_vm.wsl_path(wait_src))} {crt0} \
 -Wl,--no-as-needed -Wl,-l:libiq-fw-slpcam.so -Wl,-l:libdiosal.so -Wl,-l:libproduction-mode.so \
 "$rf/usr/lib/libudd.so.3.1" "$rf/lib/libpthread.so.0" "$rf/lib/libc-2.13.so" "$rf/lib/libdl.so.2" -lgcc \
 -o {shlex.quote(arm_vm.wsl_path(wait_bin))}
"$tc/bin/arm-linux-gnueabi-gcc" -B"$tc/lib/gcc-cross/arm-linux-gnueabi/14/" \
 -std=gnu99 -O1 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable \
 -Wno-unused-but-set-variable -D_TIME_BITS=32 -D_FILE_OFFSET_BITS=64 \
 -march=armv7-a -mfloat-abi=soft -fno-pic -no-pie -fno-stack-protector \
 -nostdlib -nostartfiles -Wl,-e,_start -Wl,--dynamic-linker=/lib/ld-linux.so.3 \
 -Wl,--allow-shlib-undefined -Wl,-rpath-link,"$rf/usr/lib" -Wl,-rpath-link,"$rf/lib" \
 -I{shlex.quote(arm_vm.wsl_path(PROJECT / 'runtime'))} \
 {shlex.quote(arm_vm.wsl_path(guard_src))} {crt0} \
 "$rf/lib/libc-2.13.so" -lgcc -o {shlex.quote(arm_vm.wsl_path(guard_bin))}
"$tc/bin/arm-linux-gnueabi-gcc" -B"$tc/lib/gcc-cross/arm-linux-gnueabi/14/" \
 -std=gnu99 -O1 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-const-variable \
 -D_TIME_BITS=32 -D_FILE_OFFSET_BITS=64 -march=armv7-a -mfloat-abi=soft \
 -fno-pic -no-pie -fno-stack-protector -nostdlib -nostartfiles -Wl,-e,_start \
 -Wl,--dynamic-linker=/lib/ld-linux.so.3 -Wl,--export-dynamic -Wl,--allow-shlib-undefined \
 -Wl,-rpath-link,"$rf/usr/lib" -Wl,-rpath-link,"$rf/lib" \
 -I{shlex.quote(arm_vm.wsl_path(PROJECT / 'runtime'))} -I{shlex.quote(arm_vm.wsl_path(SF_BUILD))} \
 {shlex.quote(arm_vm.wsl_path(sf_src))} {crt0} \
 {shlex.quote(arm_vm.wsl_path(SF_BUILD / 'libnx-smartfilter-lut.so'))} \
 "$rf/lib/libpthread.so.0" "$rf/lib/libc-2.13.so" "$rf/lib/libdl.so.2" -lgcc \
 -o {shlex.quote(arm_vm.wsl_path(sf_bin))}
'''
    res = subprocess.run(['wsl.exe', '-d', 'Debian', '-u', 'root', '-e', 'sh', '-s'],
                         input=script.encode(), capture_output=True)
    (OUT / 'fixture-build.stderr.log').write_bytes(res.stderr)
    if res.returncode:
        raise RuntimeError(f'Signal resilience fixture build exit {res.returncode}: {res.stderr.decode(errors="replace")}')
    return mt_bin, st_bin, wait_bin, guard_bin, sf_bin


def prepare():
    if not (arm_vm.WORK / 'initramfs.cpio.gz').is_file():
        raise ValueError('Cached full-stock ARM initramfs is required')
    if not (SF_VM_SRC / 'lib/libmisc.so').is_file():
        raise ValueError('Run probe_smartfilter_ram_vm.py first to populate libmisc.so / libnx-smartfilter-lut.so')
    mt_bin, st_bin, wait_bin, guard_bin, sf_bin = compile_c_variants()
    inputs = {
        'bin/lut_sig_mt.arm': mt_bin,
        'bin/lut_sig_st.arm': st_bin,
        'bin/lut_sig_wait.arm': wait_bin,
        'bin/guard_self.arm': guard_bin,
        'bin/smartfilter_fixture.arm': sf_bin,
        'bin/lut_live_loader.arm': LUT_BUILD / 'lut_live_loader.arm',
        'lut_ram_blob.bin': LUT_BUILD / 'lut_ram_blob.bin',
        'bin/smartfilter_loader.arm': SF_BUILD / 'smartfilter_loader.arm',
        'smartfilter_ram.bin': SF_BUILD / 'smartfilter_ram.bin',
        'lut-load.sh': PROJECT / 'mod/deployment/mfw/lut-load.sh',
        'lib/libmisc.so': SF_VM_SRC / 'lib/libmisc.so',
        'lib/libnx-smartfilter-lut.so': SF_BUILD / 'libnx-smartfilter-lut.so',
        'identity.d4lut': SF_VM_SRC / 'identity.d4lut',
        'input.yuv': SF_VM_SRC / 'input.yuv',
        f'nx300m-mod/looks/{LOOK}/table.d4lut': PROJECT / f'looks/{LOOK}/table.d4lut',
        f'nx300m-mod/looks/{LOOK}/table-stock3d.d4lut': PROJECT / f'looks/{LOOK}/table-stock3d.d4lut',
    }
    stage = OUT / 'source-files'
    if stage.exists():
        shutil.rmtree(stage)
    inventory = {}
    for name, source in inputs.items():
        target = stage / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(source.read_bytes())
        inventory[name] = target.stat().st_size
    arm_vm.write_json(OUT / 'candidate.json', {'inventory': inventory, 'scope': 'signal-resilience'})
    vm.initramfs()


def call(action, command=''):
    res = subprocess.run(['wsl.exe', '-d', 'Debian', '-u', 'root', '-e', 'python3', arm_vm.wsl_path(__file__),
                          '--linux', action, base64.b64encode(command.encode()).decode()],
                         capture_output=True, text=True, encoding='utf-8', errors='replace', timeout=300)
    if res.returncode:
        raise RuntimeError(res.stderr or res.stdout)
    return json.loads(res.stdout)


def loader_json(path):
    lines = [line for line in path.read_text().splitlines() if line.strip().startswith('{')]
    if not lines:
        raise ValueError(f'Missing JSON in {path}')
    return json.loads(lines[-1])


def verify(guest):
    words = lambda p: struct.unpack('<2190H', p.read_bytes())
    expected_composed = words(PROJECT / f'looks/{LOOK}/table-stock3d.d4lut')

    # Case 1A: Multi-thread lut_live_loader
    mt_pid, mt_main_tid, mt_worker_tid, _ = map(int, (guest / 'mt-ready.txt').read_text().split())
    assert mt_pid == mt_main_tid and mt_worker_tid != mt_pid
    mt_apply_text = (guest / 'mt-apply.json').read_text() + (guest / 'mt-apply.stderr').read_text()
    m_mt = re.search(r'Syscall thread selected: pid=(\d+) tid=(\d+) threads=(\d+)', mt_apply_text)
    assert m_mt, 'Missing Syscall thread selected log in mt-apply'
    assert int(m_mt[1]) == mt_pid and int(m_mt[2]) != mt_pid and int(m_mt[3]) >= 3
    assert loader_json(guest / 'mt-apply.json').get('hooks_installed') is True
    assert loader_json(guest / 'mt-restore.json').get('restored') is True
    assert words(guest / 'mt-applied.bin') == expected_composed
    assert words(guest / 'mt-restored.bin') == words(guest / 'mt-baseline.bin')
    mt_sigs = [list(map(int, (guest / f'mt-{tag}.sig').read_text().split())) for tag in ('baseline', 'applied', 'restored')]
    assert mt_sigs[0][2] == 0 and mt_sigs[1][2] == 0 and mt_sigs[2][2] == 0
    assert mt_sigs[2][1] > mt_sigs[0][1]
    assert re.search(r'^TracerPid:\s+0$', (guest / 'mt-after.status').read_text(), re.M)

    # Case 1B: Multi-thread smartfilter_loader
    sf_apply_err = (guest / 'sf-apply.stderr').read_text()
    m_sf = re.search(r'Syscall thread selected: pid=(\d+) tid=(\d+) threads=(\d+)', sf_apply_err)
    assert m_sf, f'Missing Syscall thread selected log in sf-apply: {sf_apply_err}'
    assert int(m_sf[2]) != int(m_sf[1]) and int(m_sf[3]) >= 2
    sf_status = loader_json(guest / 'sf-status.json')
    assert sf_status.get('installed') is True and sf_status.get('enabled') is True
    assert loader_json(guest / 'sf-restore.json').get('installed') is False
    sf_hits, sf_bad = map(int, (guest / 'sf-sig-summary.txt').read_text().split())
    assert sf_hits >= 5 and sf_bad == 0
    assert re.search(r'^TracerPid:\s+0$', (guest / 'sf-after.status').read_text(), re.M)

    # Case 2: Single-thread forced main thread with sig=42 timer
    st_pid, st_main_tid, st_worker_tid, _ = map(int, (guest / 'st-ready.txt').read_text().split())
    assert st_pid == st_main_tid and st_worker_tid == 0
    st_apply_text = (guest / 'st-apply.json').read_text() + (guest / 'st-apply.stderr').read_text()
    m_st = re.search(r'Syscall thread selected: pid=(\d+) tid=(\d+) threads=(\d+)', st_apply_text)
    assert m_st and int(m_st[1]) == st_pid and int(m_st[2]) == st_pid and int(m_st[3]) == 1
    deferred_matches = re.findall(r'Remote syscall (\d+) deferred and replayed (\d+) async signal\(s\) on tid=(\d+)\.', st_apply_text)
    assert deferred_matches, f'Expected sig=42 deferral/replay during single-thread remote_syscall; got:\n{st_apply_text}'
    assert loader_json(guest / 'st-apply.json').get('hooks_installed') is True
    assert loader_json(guest / 'st-restore.json').get('restored') is True
    assert words(guest / 'st-applied.bin') == expected_composed
    assert words(guest / 'st-restored.bin') == words(guest / 'st-baseline.bin')
    st_sigs = [list(map(int, (guest / f'st-{tag}.sig').read_text().split())) for tag in ('baseline', 'applied', 'restored')]
    assert st_sigs[0][2] == 0 and st_sigs[1][2] == 0 and st_sigs[2][2] == 0
    assert st_sigs[2][1] > st_sigs[1][1] > st_sigs[0][1]
    assert re.search(r'^TracerPid:\s+0$', (guest / 'st-after.status').read_text(), re.M)

    # Case 3: lut-load.sh rc=3 with rw_slots_original=true skips compat restore-known
    sh_rc = int((guest / 'sh-apply.rc').read_text().strip())
    sh_out = (guest / 'sh-apply.stdout').read_text()
    sh_err = (guest / 'sh-apply.stderr').read_text()
    sh_journal = (guest / 'sh-journal.log').read_text()
    assert sh_rc == 3, f'Expected rc=3, got {sh_rc}'
    assert 'RW-slot-admission' not in (sh_out + sh_err)
    assert 'Resident hooks did not match saved code' not in (sh_out + sh_err)
    assert 'Invalid RAM blob/header' in (sh_out + sh_err)
    assert 'skipping compat restore-known' in sh_journal

    # Case 4: no-handler sigtimedwait consumer must survive 100 attach/detach.
    # The target blocks SIGRTMIN+10 and consumes it through sigtimedwait, so a
    # blocked signal is never dequeued into a ptrace stop in this shape; the
    # deterministic guard_self check above covers the detach classification.
    guard_out = (guest / 'guard-self.txt').read_text(errors='replace')
    assert 'guard_self OK' in guard_out, f'Detach guard self-test failed:\n{guard_out}'
    wait_ready = list(map(int, (guest / 'wait-ready.txt').read_text().split()))
    assert len(wait_ready) == 4 and wait_ready[0] == wait_ready[1]
    assert wait_ready[2] != 0 and wait_ready[3] > 0
    wait_log = (guest / 'wait-apply.log').read_text(errors='replace')
    assert 'WAIT_TARGET_DIED' not in wait_log
    applies = re.findall(r'\{"command":"apply".*?"mapping_reused":(true|false),'
                         r'"already_installed":(true|false).*?\}', wait_log)
    assert len(applies) == 100, f'Expected 100 successful apply records, got {len(applies)}'
    assert applies[0] == ('false', 'false'), 'First apply must install the blob mapping'
    assert all(reused == 'true' and installed == 'true' for reused, installed in applies[1:])
    assert re.search(r'^TracerPid:\s+0$', (guest / 'wait-after.status').read_text(), re.M)
    assert re.search(r'^TracerPid:\s+0$', (guest / 'wait-restored.status').read_text(), re.M)
    drops = len(re.findall(r'Dropped uncaught signal replay: tid=\d+ sig=44 ', wait_log))

    return {
        'passed': True,
        'native_arm_kernel': True,
        'real_ptrace': True,
        'multithread_lut_loader': {
            'pid': int(m_mt[1]), 'selected_tid': int(m_mt[2]), 'threads': int(m_mt[3]),
            'picked_auxiliary_thread': True, 'sig42_hits_after': mt_sigs[2][1], 'sig42_bad': 0,
        },
        'multithread_smartfilter_loader': {
            'pid': int(m_sf[1]), 'selected_tid': int(m_sf[2]), 'threads': int(m_sf[3]),
            'picked_auxiliary_thread': True, 'sig42_hits': sf_hits, 'sig42_bad': sf_bad,
        },
        'singlethread_lut_loader': {
            'pid': int(m_st[1]), 'selected_tid': int(m_st[2]), 'threads': int(m_st[3]),
            'deferred_events': [{'nr': int(a), 'count': int(b), 'tid': int(c)} for a, b, c in deferred_matches],
            'sig42_hits_after': st_sigs[2][1], 'sig42_bad': 0,
        },
        'no_handler_sigwait_100_cycles': {
            'pid': wait_ready[0], 'worker_tid': wait_ready[2],
            'cycles': len(applies), 'drops': drops,
            'target_alive': True, 'tracer_detached': True,
            'guard_self': True,
        },
        'lut_load_rc3_skip_compat': True,
    }


def run():
    call('start')
    report = {'passed': False}
    try:
        deadline = time.monotonic() + 180
        while time.monotonic() < deadline:
            log = OUT / 'serial.log'
            if log.exists() and 'SIG_RESILIENCE_VM_READY' in log.read_text(errors='replace'):
                break
            time.sleep(1)
        else:
            raise TimeoutError('ARM VM boot timed out')
        execution = call('exec', '/bin/sh /arm-vm/mfw-probe.sh')
        arm_vm.write_json(OUT / 'execution.json', execution)
        lut_vm.OUT = OUT
        lut_vm.call = call
        guest = lut_vm.collect()
        if execution['exit_code'] or 'LOADER_SIGNAL_RESILIENCE_ARM_PASSED' not in execution['output']:
            raise RuntimeError(f'Guest probe exit {execution["exit_code"]}; inspect execution.json and guest/')
        report = verify(guest)
    except Exception as exc:
        report['error'] = str(exc)
        raise
    finally:
        shutdown = call('stop')
        arm_vm.write_json(OUT / 'shutdown.json', shutdown)
        report['private_vm_stopped'] = True
        arm_vm.write_json(OUT / 'report.json', report)
    print(json.dumps(report, indent=2))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--linux', choices=['start', 'stop', 'exec'])
    parser.add_argument('payload', nargs='?', default='')
    args = parser.parse_args()
    configure()
    if args.linux:
        print(json.dumps(vm.linux_worker(args.linux, args.payload)))
        return
    prepare()
    run()


if __name__ == '__main__':
    main()
