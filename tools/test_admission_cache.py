#!/usr/bin/env python3
"""Host C harness tests for the cross-loader shared admission file-hash cache."""

import hashlib
import json
import os
from pathlib import Path
import shlex
import subprocess
import unittest

import host_shell
from host_shell import host_path

ROOT = Path(__file__).resolve().parents[1]

HARNESS_C = r'''
#define _GNU_SOURCE
#define _LARGEFILE64_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static int nx_test_fstat64(int ver, int fd, struct stat64 *st) {
    (void)ver;
    return fstat64(fd, st);
}
#define __fxstat64(ver, fd, st) nx_test_fstat64((ver), (fd), (st))

struct test_sha { uint32_t h[8]; unsigned char block[64]; unsigned fill; uint64_t bytes; };
static unsigned g_file_hash_calls = 0;
static unsigned long long g_file_hash_read_bytes = 0;

static uint32_t test_rotr(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }
static void test_sha_block(struct test_sha *s) {
    static const uint32_t k[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
    };
    uint32_t w[64], a=s->h[0],b=s->h[1],c=s->h[2],d=s->h[3],e=s->h[4],f=s->h[5],g=s->h[6],h=s->h[7];
    for (unsigned i = 0; i < 16; ++i)
        w[i] = ((uint32_t)s->block[4*i]<<24) | ((uint32_t)s->block[4*i+1]<<16) |
               ((uint32_t)s->block[4*i+2]<<8) | s->block[4*i+3];
    for (unsigned i = 16; i < 64; ++i) {
        uint32_t x = w[i-15], y = w[i-2];
        w[i] = w[i-16] + (test_rotr(x,7)^test_rotr(x,18)^(x>>3)) + w[i-7] + (test_rotr(y,17)^test_rotr(y,19)^(y>>10));
    }
    for (unsigned i = 0; i < 64; ++i) {
        uint32_t t = h + (test_rotr(e,6)^test_rotr(e,11)^test_rotr(e,25)) + ((e&f)^(~e&g)) + k[i] + w[i];
        uint32_t u = (test_rotr(a,2)^test_rotr(a,13)^test_rotr(a,22)) + ((a&b)^(a&c)^(b&c));
        h=g; g=f; f=e; e=d+t; d=c; c=b; b=a; a=t+u;
    }
    s->h[0]+=a; s->h[1]+=b; s->h[2]+=c; s->h[3]+=d;
    s->h[4]+=e; s->h[5]+=f; s->h[6]+=g; s->h[7]+=h;
}
static void test_sha_feed(struct test_sha *s, const void *data, unsigned n) {
    const unsigned char *p = data;
    s->bytes += n;
    while (n--) {
        s->block[s->fill++] = *p++;
        if (s->fill == 64) { test_sha_block(s); s->fill = 0; }
    }
}
static int file_hash(int fd, unsigned size, const char *expected) {
    ++g_file_hash_calls;
    struct test_sha s = {{0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19},{0},0,0};
    unsigned char buf[4096];
    unsigned total = 0;
    ssize_t n;
    if (lseek(fd, 0, SEEK_SET) < 0) return 0;
    while ((n = read(fd, buf, sizeof buf)) > 0) {
        g_file_hash_read_bytes += (unsigned)n;
        if ((unsigned)n > size - total) return 0;
        test_sha_feed(&s, buf, (unsigned)n);
        total += (unsigned)n;
    }
    if (n < 0 || total != size) return 0;
    uint64_t bits = s.bytes * 8;
    unsigned char one = 128, zero = 0;
    test_sha_feed(&s, &one, 1);
    while (s.fill != 56) test_sha_feed(&s, &zero, 1);
    for (int i = 7; i >= 0; --i) {
        unsigned char v = (unsigned char)(bits >> (8 * i));
        test_sha_feed(&s, &v, 1);
    }
    char hex[65];
    for (unsigned i = 0; i < 8; ++i) snprintf(hex + 8*i, 9, "%08x", s.h[i]);
    return !strcmp(hex, expected);
}

#ifndef NX_ADMISSION_CACHE_BUILD
#define NX_ADMISSION_CACHE_BUILD 111U
#endif
#define NX_ADMISSION_CACHE_TEST 1
#include "smartfilter_admission_cache.h"

/* Mutation helper commands so tests need zero python3 dependency inside WSL. */
static int helper_cmd(int argc, char **argv) {
    const char *op = argv[1];
    if (!strcmp(op, "--xor-byte") && argc == 4) {
        off_t off = (off_t)strtoull(argv[3], NULL, 10);
        int fd = open(argv[2], O_RDWR);
        unsigned char b = 0;
        if (fd < 0 || pread(fd, &b, 1, off) != 1) return 2;
        b ^= 0xffU;
        if (pwrite(fd, &b, 1, off) != 1) return 2;
        close(fd);
        return 0;
    }
    if (!strcmp(op, "--set-u32") && argc == 5) {
        off_t off = (off_t)strtoull(argv[3], NULL, 10);
        uint32_t val = (uint32_t)strtoul(argv[4], NULL, 0);
        int fd = open(argv[2], O_RDWR);
        if (fd < 0 || pwrite(fd, &val, 4, off) != 4) return 2;
        close(fd);
        return 0;
    }
    if (!strcmp(op, "--truncate-delta") && argc == 4) {
        long delta = strtol(argv[3], NULL, 10);
        struct stat st;
        if (stat(argv[2], &st) || st.st_size + delta < 0) return 2;
        return truncate(argv[2], st.st_size + delta) == 0 ? 0 : 2;
    }
    if (!strcmp(op, "--replace-inode") && argc == 3) {
        char tmp[512];
        snprintf(tmp, sizeof tmp, "%s.new", argv[2]);
        int in = open(argv[2], O_RDONLY);
        int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (in < 0 || out < 0) return 2;
        char buf[4096]; ssize_t n;
        while ((n = read(in, buf, sizeof buf)) > 0) {
            if (write(out, buf, (size_t)n) != n) return 2;
        }
        close(in); close(out);
        return rename(tmp, argv[2]) == 0 ? 0 : 2;
    }
    if (!strcmp(op, "--bump-mtime") && argc == 3) {
        struct stat st;
        if (stat(argv[2], &st)) return 2;
        struct timespec ts[2] = { st.st_atim, { st.st_mtim.tv_sec + 5, st.st_mtim.tv_nsec } };
        return utimensat(AT_FDCWD, argv[2], ts, 0) == 0 ? 0 : 2;
    }
    return 2;
}

/* Usage: harness <pid> <start> <fixture> <delay_ms_after_first> <save_mode> [<path> <size> <sha> ...] */
int main(int argc, char **argv) {
    if (argc >= 2 && argv[1][0] == '-') return helper_cmd(argc, argv);
    if (argc < 6 || ((argc - 6) % 3) != 0) return 2;
    unsigned pid = (unsigned)strtoul(argv[1], NULL, 10);
    unsigned long long start = strtoull(argv[2], NULL, 10);
    int fixture = atoi(argv[3]);
    unsigned delay_ms = (unsigned)strtoul(argv[4], NULL, 10);
    int do_save = atoi(argv[5]);
    admission_cache_begin(pid, start, fixture);
    int all_ok = 1;
    for (int i = 6; i < argc; i += 3) {
        const char *path = argv[i];
        unsigned size = (unsigned)strtoul(argv[i + 1], NULL, 10);
        const char *sha = argv[i + 2];
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        int ok = fd >= 0 && admission_file_hash_path(fd, size, sha, path);
        if (fd >= 0) close(fd);
        if (!ok) all_ok = 0;
        if (i == 6 && delay_ms) usleep(delay_ms * 1000U);
    }
    if (do_save && all_ok) admission_cache_save();
    printf("{\"ok\":%s,\"active\":%d,\"hits\":%u,\"misses\":%u,\"skipped_bytes\":%llu,"
           "\"hashed_bytes\":%llu,\"file_hash_calls\":%u,\"read_bytes\":%llu,"
           "\"cache_count\":%u,\"build\":%u,\"cache_path\":\"%s\",\"lock_path\":\"%s\"}\n",
           all_ok ? "true" : "false",
           admission_cache_active,
           admission_cache_hits,
           admission_cache_misses,
           admission_cache_skipped_bytes,
           admission_cache_hashed_bytes,
           g_file_hash_calls,
           g_file_hash_read_bytes,
           admission_cache.count,
           (unsigned)NX_ADMISSION_CACHE_BUILD,
           admission_cache_path,
           admission_lock_path);
    return all_ok ? 0 : 1;
}
'''


def wsl_sh(script: str, check: bool = True):
    return host_shell.sh(script, check=check)


class AdmissionCacheTests(unittest.TestCase):
    @classmethod
    def make_temp_dir(cls, template: str) -> str:
        result = wsl_sh(f'mktemp -d -- {template}')
        directory = result.stdout.decode('utf-8').strip()
        cls.addClassCleanup(wsl_sh, f'rm -rf -- {shlex.quote(directory)}', check=False)
        return directory

    @classmethod
    def setUpClass(cls):
        tmpdir = os.environ.get('TMPDIR')
        template = (shlex.quote(host_path(tmpdir).rstrip('/') + '/nx-admission-cache-test-XXXXXX')
                    if tmpdir else '"${TMPDIR:-/tmp}/nx-admission-cache-test-XXXXXX"')
        cls.tmp = cls.make_temp_dir(template)
        cls.src = f'{cls.tmp}/harness.c'

        # Preserve the fixture location on noexec mounts; only relocate binaries.
        probe = shlex.quote(f'{cls.tmp}/can-exec')
        tested = wsl_sh(f"set -e\nprintf '#!/bin/sh\\nexit 0\\n' > {probe}\nchmod +x {probe}\n{probe}",
                        check=False)
        exec_dir = cls.tmp
        if tested.returncode == 126:
            template = shlex.quote(host_path(ROOT) + '/.nx-admission-exec-XXXXXX')
            exec_dir = cls.make_temp_dir(template)
        else:
            tested.check_returncode()
        cls.bin_a = f'{exec_dir}/loader_a'
        cls.bin_b = f'{exec_dir}/loader_b'
        inc = host_path(ROOT / 'runtime')
        setup = (
            "set -e\n"
            f"cat <<'EOF' > {shlex.quote(cls.src)}\n{HARNESS_C}\nEOF\n"
            f"gcc -std=gnu99 -O2 -Wall -Wextra -Werror -DNX_ADMISSION_CACHE_BUILD=11111111U "
            f"-I{shlex.quote(inc)} {shlex.quote(cls.src)} -o {shlex.quote(cls.bin_a)}\n"
            f"gcc -std=gnu99 -O2 -Wall -Wextra -Werror -DNX_ADMISSION_CACHE_BUILD=22222222U "
            f"-I{shlex.quote(inc)} {shlex.quote(cls.src)} -o {shlex.quote(cls.bin_b)}\n"
        )
        wsl_sh(setup)

    def setUp(self):
        self.boot_1 = '11111111-1111-4111-8111-111111111111\n'
        self.boot_2 = '22222222-2222-4222-8222-222222222222\n'
        self.data_a = b'IQ_FW_' * 700
        self.data_b = b'UDD_SO_' * 500
        self.size_a = len(self.data_a)
        self.size_b = len(self.data_b)
        self.sha_a = hashlib.sha256(self.data_a).hexdigest()
        self.sha_b = hashlib.sha256(self.data_b).hexdigest()

        res = wsl_sh(
            f'd=$(mktemp -d {shlex.quote(self.tmp)}/case-XXXXXX) && '
            f'mkdir -m 0700 "$d/run" && mkdir "$d/files" && printf "%s" "$d"'
        )
        self.case_dir = res.stdout.decode('utf-8').strip()
        self.cache_dir = f'{self.case_dir}/run'
        self.cache_file = f'{self.cache_dir}/nx300m-admission-files.cache'
        self.file_a = f'{self.case_dir}/files/libiq-fw-slpcam.so'
        self.file_b = f'{self.case_dir}/files/libudd.so.3.1'
        host_shell.run(['sh', '-c', f'cat > {shlex.quote(self.file_a)}'],
                       input_data=self.data_a)
        host_shell.run(['sh', '-c', f'cat > {shlex.quote(self.file_b)}'],
                       input_data=self.data_b)

    def _run(self, binary: str, pid: int, start: int, items, *, boot_id=None, fixture=0, delay_ms=0, save=1):
        boot = boot_id or self.boot_1
        args = [
            'env', f'NX_ADMISSION_CACHE_DIR={self.cache_dir}', f'NX_ADMISSION_TEST_BOOT_ID={boot}',
            binary, str(pid), str(start), str(fixture), str(delay_ms), str(save),
        ]
        for path, size, sha in items:
            args.extend([path, str(size), sha])
        res = host_shell.run(args, check=False)
        text = res.stdout
        data = json.loads(text.strip()) if text.strip() else {}
        return res.returncode, data, res.stderr

    def test_1_cross_process_hit_and_metrics(self):
        rc1, d1, _ = self._run(
            self.bin_a, 1001, 10,
            [(self.file_a, self.size_a, self.sha_a), (self.file_b, self.size_b, self.sha_b)],
        )
        self.assertEqual(rc1, 0)
        self.assertEqual((d1['hits'], d1['misses']), (0, 2))
        self.assertEqual(d1['skipped_bytes'], 0)
        self.assertEqual(d1['hashed_bytes'], self.size_a + self.size_b)
        self.assertEqual(d1['file_hash_calls'], 2)

        rc2, d2, _ = self._run(
            self.bin_b, 2002, 99999,
            [(self.file_a, self.size_a, self.sha_a), (self.file_b, self.size_b, self.sha_b)],
        )
        self.assertEqual(rc2, 0)
        self.assertEqual((d2['hits'], d2['misses']), (2, 0))
        self.assertEqual(d2['skipped_bytes'], self.size_a + self.size_b)
        self.assertEqual(d2['hashed_bytes'], 0)
        self.assertEqual(d2['file_hash_calls'], 0)

    def test_2_corrupted_cache_magic_or_bytes_rejected(self):
        self._run(self.bin_a, 1001, 10, [(self.file_a, self.size_a, self.sha_a)])
        wsl_sh(f'{shlex.quote(self.bin_a)} --xor-byte {shlex.quote(self.cache_file)} 0')
        rc, d, _ = self._run(self.bin_b, 1002, 20, [(self.file_a, self.size_a, self.sha_a)])
        self.assertEqual(rc, 0)
        self.assertEqual((d['hits'], d['misses']), (0, 1))
        self.assertEqual(d['file_hash_calls'], 1)

    def test_3_cross_boot_id_misses(self):
        self._run(self.bin_a, 1001, 10, [(self.file_a, self.size_a, self.sha_a)], boot_id=self.boot_1)
        rc, d, _ = self._run(self.bin_b, 1002, 20, [(self.file_a, self.size_a, self.sha_a)], boot_id=self.boot_2)
        self.assertEqual(rc, 0)
        self.assertEqual((d['hits'], d['misses']), (0, 1))
        self.assertEqual(d['file_hash_calls'], 1)

    def test_4_inode_replacement_misses(self):
        self._run(self.bin_a, 1001, 10, [(self.file_a, self.size_a, self.sha_a)])
        wsl_sh(f'{shlex.quote(self.bin_a)} --replace-inode {shlex.quote(self.file_a)}')
        rc, d, _ = self._run(self.bin_b, 1002, 20, [(self.file_a, self.size_a, self.sha_a)])
        self.assertEqual(rc, 0)
        self.assertEqual((d['hits'], d['misses']), (0, 1))
        self.assertEqual(d['file_hash_calls'], 1)

    def test_5_size_or_mtime_change_misses(self):
        self._run(self.bin_a, 1001, 10, [(self.file_a, self.size_a, self.sha_a)])
        wsl_sh(
            f'{shlex.quote(self.bin_a)} --xor-byte {shlex.quote(self.file_a)} 0 && '
            f'{shlex.quote(self.bin_a)} --bump-mtime {shlex.quote(self.file_a)}'
        )
        rc_mut, d_mut, _ = self._run(self.bin_b, 1002, 20, [(self.file_a, self.size_a, self.sha_a)])
        self.assertNotEqual(rc_mut, 0)
        self.assertFalse(d_mut['ok'])
        self.assertEqual(d_mut['hits'], 0)
        self.assertEqual(d_mut['file_hash_calls'], 1)

        host_shell.run(['sh', '-c', f'cat > {shlex.quote(self.file_a)}'],
                       input_data=self.data_a + b'tail')
        rc_sz, d_sz, _ = self._run(self.bin_b, 1002, 20, [(self.file_a, self.size_a, self.sha_a)])
        self.assertNotEqual(rc_sz, 0)
        self.assertEqual(d_sz['hits'], 0)
        self.assertEqual(d_sz['file_hash_calls'], 0)

    def test_6_symlink_target_and_symlink_cache_rejected(self):
        self._run(self.bin_a, 1001, 10, [(self.file_a, self.size_a, self.sha_a)])
        sym = f'{self.case_dir}/files/sym.so'
        wsl_sh(f'ln -s {shlex.quote(self.file_a)} {shlex.quote(sym)}')
        rc_sym, d_sym, _ = self._run(self.bin_b, 1002, 20, [(sym, self.size_a, self.sha_a)])
        self.assertNotEqual(rc_sym, 0)
        self.assertFalse(d_sym['ok'])

        real_copy = f'{self.cache_dir}/real.cache'
        wsl_sh(
            f'mv {shlex.quote(self.cache_file)} {shlex.quote(real_copy)} && '
            f'ln -s {shlex.quote(real_copy)} {shlex.quote(self.cache_file)}'
        )
        rc_sc, d_sc, _ = self._run(self.bin_b, 1003, 30, [(self.file_a, self.size_a, self.sha_a)], save=0)
        self.assertEqual(rc_sc, 0)
        self.assertEqual((d_sc['hits'], d_sc['misses']), (0, 1))

        non_canon = f'{self.case_dir}/files/../files/libiq-fw-slpcam.so'
        wsl_sh(f'rm -f {shlex.quote(self.cache_file)}')
        rc_nc, d_nc, _ = self._run(self.bin_a, 1004, 40, [(non_canon, self.size_a, self.sha_a)])
        self.assertEqual(rc_nc, 0)
        self.assertEqual(d_nc['cache_count'], 0)

    def test_7_truncated_cache_and_truncated_target(self):
        self._run(self.bin_a, 1001, 10, [(self.file_a, self.size_a, self.sha_a)])
        wsl_sh(f'{shlex.quote(self.bin_a)} --truncate-delta {shlex.quote(self.cache_file)} -1')
        rc_tc, d_tc, _ = self._run(self.bin_b, 1002, 20, [(self.file_a, self.size_a, self.sha_a)], save=0)
        self.assertEqual(rc_tc, 0)
        self.assertEqual((d_tc['hits'], d_tc['misses']), (0, 1))

        wsl_sh(f'{shlex.quote(self.bin_a)} --truncate-delta {shlex.quote(self.file_a)} -1')
        rc_tf, d_tf, _ = self._run(self.bin_b, 1003, 30, [(self.file_a, self.size_a, self.sha_a)], save=0)
        self.assertNotEqual(rc_tf, 0)
        self.assertFalse(d_tf['ok'])

    def test_8_wrong_schema_rejected(self):
        self._run(self.bin_a, 1001, 10, [(self.file_a, self.size_a, self.sha_a)])
        wsl_sh(f'{shlex.quote(self.bin_a)} --set-u32 {shlex.quote(self.cache_file)} 4 1')
        rc, d, _ = self._run(self.bin_b, 1002, 20, [(self.file_a, self.size_a, self.sha_a)], save=0)
        self.assertEqual(rc, 0)
        self.assertEqual((d['hits'], d['misses']), (0, 1))
        self.assertEqual(d['file_hash_calls'], 1)

    def test_9_concurrent_two_process_merge_write(self):
        cmd_a = [
            'env', f'NX_ADMISSION_CACHE_DIR={self.cache_dir}', f'NX_ADMISSION_TEST_BOOT_ID={self.boot_1}',
            self.bin_a, '3001', '100', '0', '50', '1',
            self.file_a, str(self.size_a), self.sha_a,
        ]
        cmd_b = [
            'env', f'NX_ADMISSION_CACHE_DIR={self.cache_dir}', f'NX_ADMISSION_TEST_BOOT_ID={self.boot_1}',
            self.bin_b, '3002', '200', '0', '50', '1',
            self.file_b, str(self.size_b), self.sha_b,
        ]
        p_a = host_shell.popen(cmd_a, text=True)
        p_b = host_shell.popen(cmd_b, text=True)
        out_a, err_a = p_a.communicate(timeout=20)
        out_b, err_b = p_b.communicate(timeout=20)
        self.assertEqual(p_a.returncode, 0, err_a)
        self.assertEqual(p_b.returncode, 0, err_b)

        rc_verify, d_verify, _ = self._run(
            self.bin_a, 3003, 300,
            [(self.file_a, self.size_a, self.sha_a), (self.file_b, self.size_b, self.sha_b)],
            save=0,
        )
        self.assertEqual(rc_verify, 0)
        self.assertEqual((d_verify['hits'], d_verify['misses']), (2, 0))
        self.assertEqual(d_verify['file_hash_calls'], 0)
        self.assertEqual(d_verify['skipped_bytes'], self.size_a + self.size_b)


if __name__ == '__main__':
    unittest.main(verbosity=2)
