"""Host tests for the in-camera one-shot A/B blend (night task 2026-11-19 P1-4).

Runs the real C implementation (mod/metol/lut_blend_cache.h) in an x86 harness
compiled inside WSL Debian, and compares it against a Python reference that
mirrors the C evaluation order. All writes stay inside
outputs/night-2026-11-19/test-fixture — repository looks/ and any SD card are
never touched.

Verified on the host:
  - endpoints 0%/100% byte-equal to the source tables;
  - endpoint without a source composed variant matches the Python compose;
  - 50% direct table byte-equal to the integer blend formula;
  - composed table byte-equal to the Python trilinear compose;
  - swap blend(A,B,p) == blend(B,A,100-p), byte equal;
  - table validity: 4380 words, max <= 1023, plane pads zero;
  - cache: same args hit the same directory without rewriting it, changed
    percent produces a new directory, corrupted/missing content is rejected
    with rc 5, invalid ids rc 2, missing looks rc 5, percent 101 rc 2;
  - FNV-1a cache directory name matches an independent Python computation;
  - offline cross-check: 33^3 linear-sRGB blend (nx300m_lut_core) compiled
    against the factory baseline is compared with the camera B-9³ output and
    the error distribution is recorded (informational, no hard threshold).

Not verified here (documented boundary): the ARM binary behavior and the
stage/hook chain — no camera is attached; the ARM build is compile-checked
separately by tools/build_metol.py.
"""
import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

PROJECT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(PROJECT / 'tools'))

from wsl_paths import wsl_path

NIGHT = PROJECT / 'outputs/night-2026-11-19'
TEST_LOGS = NIGHT / 'test-logs'
FIXTURE = NIGHT / 'test-fixture'
FIXTURE_POSIX = WSL_ROOT = wsl_path(PROJECT)
TEST_LOGS_POSIX = wsl_path(TEST_LOGS)

FNV_BASIS = 1469598103934665603
FNV_PRIME = 1099511628211
MASK = (1 << 64) - 1
ALGORITHM = 'camera-direct-blend-v1'
SOURCE_A = 'blend-metol-portra400-cxo50'
SOURCE_B = 'blend-cxo-teal-orange-cxo60'
SOURCE_NO_STOCK = 'nostock3d-a'

results = []


def record(name, passed, detail=''):
    results.append({'name': name, 'passed': bool(passed), 'detail': detail})
    print(('PASS ' if passed else 'FAIL ') + name + ((' — ' + detail) if detail else ''))


def to_win(posix_path):
    return Path(str(posix_path).replace('/mnt/d/', 'D:/', 1))


def to_posix(win_path):
    text = str(win_path).replace(os.sep, '/')
    return text.replace('D:/', '/mnt/d/', 1)


def fnv(data, basis=FNV_BASIS):
    h = basis
    for byte in data:
        h = ((h ^ byte) * FNV_PRIME) & MASK
    return h


def factory_lut_words():
    from stock_lut import factory_3d_lut
    words = list(factory_3d_lut())
    assert len(words) == 2190 and max(words) <= 1023
    assert words[729] == words[1459] == words[2189] == 0
    return words


def read_table(path):
    return struct.unpack('<2190H', Path(path).read_bytes())


def table_valid(words):
    if len(words) != 2190:
        return False
    if any(w > 1023 for w in words):
        return False
    return words[729] == words[1459] == words[2189] == 0


def blend_direct(a, b, percent):
    return [(a[i] * (100 - percent) + b[i] * percent + 50) // 100 for i in range(2190)]


def compose(m, factory):
    """Byte-exact mirror of nx_blend_compose evaluation order."""
    out = [0] * 2190
    for i in range(729):
        rgb = (factory[i] / 1023.0, factory[730 + i] / 1023.0, factory[1460 + i] / 1023.0)
        idx, frac = [], []
        for axis in range(3):
            coord = rgb[axis] * 8.0
            coord = 0 if coord < 0 else (8 if coord > 8 else coord)
            cell = int(coord)
            if cell > 7:
                cell = 7
            idx.append(cell)
            frac.append(coord - cell)
        for ch in range(3):
            acc = 0.0
            for db in (0, 1):
                for dg in (0, 1):
                    for dr in (0, 1):
                        index = ((idx[0] + dr) * 9 + (idx[1] + dg)) * 9 + (idx[2] + db)
                        weight = ((frac[0] if dr else 1 - frac[0]) *
                                  (frac[1] if dg else 1 - frac[1]) *
                                  (frac[2] if db else 1 - frac[2]))
                        acc += m[ch * 730 + index] * weight
            out[ch * 730 + i] = 0 if acc < 0 else (1023 if acc > 1023 else int(acc + 0.5))
    return out


def cache_dir_name(id_a, id_b, percent, a_bytes, b_bytes, factory_bytes, composed_a, composed_b,
                   a_stock_bytes=None, b_stock_bytes=None):
    h = fnv(ALGORITHM.encode())
    h = fnv(id_a.encode(), h)
    h = fnv(b'|', h)
    h = fnv(id_b.encode(), h)
    h = fnv(b'|', h)
    h = fnv(str(percent).encode(), h)
    h = fnv(a_bytes, h)
    h = fnv(b_bytes, h)
    if a_stock_bytes:
        h = fnv(a_stock_bytes, h)
    if b_stock_bytes:
        h = fnv(b_stock_bytes, h)
    h = fnv(factory_bytes, h)
    h = fnv(b'|', h)
    h = fnv(b'1' if composed_a else b'0', h)
    h = fnv(b'1' if composed_b else b'0', h)
    h = ((h ^ 1) * FNV_PRIME) & MASK
    return 'nx-blend-%016x' % h


HARNESS_C = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "mod/metol/lut_engine_shared.h"
#include "mod/metol/lut_blend_cache.h"

/* Host fixture driver for nx_blend_cache. The identity env mirrors what RAM
 * staging exports on the camera; nx_lut_data_root validates it the same way. */
int main(int argc,char **argv) {
    if (argc < 2) { fprintf(stderr,"usage: blend_selftest <root> [idA idB percent]\n"); return 64; }
    const char *root=argv[1];
    struct stat st;
    if (stat(root,&st) || !S_ISDIR(st.st_mode)) { fprintf(stderr,"bad root\n"); return 64; }
    char identity[64];
    snprintf(identity,sizeof identity,"%llu:%llu",
        (unsigned long long)st.st_dev,(unsigned long long)st.st_ino);
    setenv("NX300M_MOD_SOURCE_ROOT",root,1);
    setenv("NX300M_MOD_SOURCE_ID",identity,1);
    if (argc == 5) {
        for (const char *p=argv[4];*p;p++) if (*p<'0'||*p>'9') { fprintf(stderr,"bad percent\n"); return 64; }
        unsigned percent=(unsigned)strtoul(argv[4],0,10);
        char path[256];
        int rc=nx_blend_cache(argv[2],argv[3],percent,path);
        printf("RC=%d PATH=%s\n",rc,rc?"-":path);
        return rc;
    }
    fprintf(stderr,"usage: blend_selftest <root> [idA idB percent]\n");
    return 64;
}
'''


def prepare_fixture():
    if FIXTURE.exists():
        shutil.rmtree(FIXTURE)
    (FIXTURE / 'looks').mkdir(parents=True)
    for look in (SOURCE_A, SOURCE_B):
        shutil.copytree(PROJECT / 'looks' / look, FIXTURE / 'looks' / look)
    (FIXTURE / 'looks' / SOURCE_NO_STOCK).mkdir()
    shutil.copyfile(PROJECT / 'looks' / SOURCE_A / 'table.d4lut',
                    FIXTURE / 'looks' / SOURCE_NO_STOCK / 'table.d4lut')


def build_harness():
    harness_c = TEST_LOGS / 'blend_selftest.c'
    harness_bin = TEST_LOGS / 'blend_selftest'
    harness_c.write_text(HARNESS_C, encoding='ascii', newline='\n')
    script = ('set -e; cd %s; gcc -std=gnu99 -O1 -Wall -Wextra -Werror -D_GNU_SOURCE -I. '
              '-o %s %s/blend_selftest.c' % (WSL_ROOT, TEST_LOGS_POSIX + '/blend_selftest',
                                             TEST_LOGS_POSIX))
    proc = subprocess.run(['wsl.exe', '-d', 'Debian', '-u', 'root', '-e', 'sh', '-c', script],
                          capture_output=True, text=True)
    if proc.returncode:
        raise SystemExit('harness build failed: ' + proc.stderr)
    return harness_bin


def run_blend(id_a, id_b, percent):
    script = '%s %s %s %s %d' % (TEST_LOGS_POSIX + '/blend_selftest',
                                 FIXTURE_POSIX + '/outputs/night-2026-11-19/test-fixture',
                                 id_a, id_b, percent)
    proc = subprocess.run(['wsl.exe', '-d', 'Debian', '-u', 'root', '-e', 'sh', '-c', script],
                          capture_output=True, text=True)
    rc = proc.returncode
    path = None
    for line in proc.stdout.splitlines():
        if line.startswith('RC='):
            fields = dict(pair.split('=', 1) for pair in line.strip().split(' '))
            rc = int(fields['RC'])
            path = None if fields['PATH'] == '-' else fields['PATH']
    return rc, path, proc.stderr


def dir_stat(path):
    info = os.stat(path)
    return (info.st_ino, info.st_mtime_ns)


def offline_reference(a_words, b_words, factory, amount_b=0.5):
    import numpy as np
    from nx300m_lut_core import Lut3D, resample_lut, blend_luts
    from cube_to_d4 import compile_cube

    def to_lut(words):
        table = np.empty((9, 9, 9, 3), dtype=np.float32)
        for ch in range(3):
            for r in range(9):
                for g in range(9):
                    for b in range(9):
                        table[r, g, b, ch] = words[ch * 730 + (r * 9 + g) * 9 + b] / 1023.0
        return Lut3D(9, table, 'fixture', None, 'd4')

    blended = blend_luts(resample_lut(to_lut(a_words), 33), resample_lut(to_lut(b_words), 33), amount_b)
    values = [(0.0, 0.0, 0.0)] * (33 ** 3)
    for r in range(33):
        for g in range(33):
            for b in range(33):
                values[(b * 33 + g) * 33 + r] = tuple(float(v) for v in blended.table[r, g, b])
    cube = (33, (0.0, 0.0, 0.0), (1.0, 1.0, 1.0), values)
    return struct.unpack('<2190H', compile_cube(cube, stock_baseline=factory, method='legacy'))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.parse_args()
    TEST_LOGS.mkdir(parents=True, exist_ok=True)

    from stock_lut import factory_3d_lut  # noqa: F401  (validates rootfs access first)
    factory = factory_lut_words()
    factory_bytes = struct.pack('<2190H', *factory)

    prepare_fixture()
    build_harness()
    record('harness-build', True, 'x86 harness compiled from the real C sources in WSL Debian')

    a_bytes = (PROJECT / 'looks' / SOURCE_A / 'table.d4lut').read_bytes()
    b_bytes = (PROJECT / 'looks' / SOURCE_B / 'table.d4lut').read_bytes()
    a = list(struct.unpack('<2190H', a_bytes))
    b = list(struct.unpack('<2190H', b_bytes))
    a_stock = list(read_table(PROJECT / 'looks' / SOURCE_A / 'table-stock3d.d4lut'))
    b_stock = list(read_table(PROJECT / 'looks' / SOURCE_B / 'table-stock3d.d4lut'))

    # ---- endpoints: byte-equal copies
    rc, path0, err = run_blend(SOURCE_A, SOURCE_B, 0)
    if rc != 0 or not path0:
        record('endpoint-0-table', False, f'rc={rc} err={err}')
        record('endpoint-0-stock3d', False, 'not reached')
        finish()
        return
    dir0 = to_win(path0).parent
    m0 = read_table(dir0 / 'table.d4lut')
    c0 = read_table(dir0 / 'table-stock3d.d4lut')
    record('endpoint-0-table', m0 == tuple(a), '0% table.d4lut byte-equal to A')
    record('endpoint-0-stock3d', c0 == tuple(a_stock), '0% table-stock3d byte-equal to A composed')

    rc, path100, err = run_blend(SOURCE_A, SOURCE_B, 100)
    if rc == 0 and path100:
        dir100 = to_win(path100).parent
        m100 = read_table(dir100 / 'table.d4lut')
        c100 = read_table(dir100 / 'table-stock3d.d4lut')
        record('endpoint-100-table', m100 == tuple(b), '100% table.d4lut byte-equal to B')
        record('endpoint-100-stock3d', c100 == tuple(b_stock), '100% table-stock3d byte-equal to B composed')
    else:
        record('endpoint-100-table', False, f'rc={rc} err={err}')
        record('endpoint-100-stock3d', False, 'not reached')

    # ---- 50%: byte-exact against the Python mirror of the C implementation
    rc, path50, err = run_blend(SOURCE_A, SOURCE_B, 50)
    if rc != 0 or not path50:
        record('blend-50-direct', False, f'rc={rc} err={err}')
        record('blend-50-composed', False, 'not reached')
        record('cache-dir-name', False, 'not reached')
        record('table-validity', False, 'not reached')
        record('cache-hit', False, 'not reached')
        record('offline-crosscheck-recorded', False, 'not reached')
        finish()
        return
    dir50 = to_win(path50).parent
    m50 = list(read_table(dir50 / 'table.d4lut'))
    c50 = list(read_table(dir50 / 'table-stock3d.d4lut'))
    expected_m = blend_direct(a, b, 50)
    expected_c = compose(expected_m, factory)
    record('blend-50-direct', m50 == expected_m, 'M(x) integer blend matches the Python reference byte for byte')
    record('blend-50-composed', c50 == expected_c, 'C(x)=M(factory(x)) matches the Python trilinear compose byte for byte')

    expected_dir = cache_dir_name(SOURCE_A, SOURCE_B, 50, a_bytes, b_bytes, factory_bytes, True, True,
                                  a_stock_bytes=(FIXTURE / 'looks' / SOURCE_A / 'table-stock3d.d4lut').read_bytes(),
                                  b_stock_bytes=(FIXTURE / 'looks' / SOURCE_B / 'table-stock3d.d4lut').read_bytes())
    record('cache-dir-name', dir50.name == expected_dir,
           f'C FNV directory {dir50.name} vs Python {expected_dir}')

    validity = all(table_valid(t) for t in (m0, c0, m50, c50))
    record('table-validity', validity, '4380 words, max<=1023, plane pads zero')

    # ---- swap: blend(A,B,p) == blend(B,A,100-p), byte equal
    rc_s1, path_s1, _ = run_blend(SOURCE_A, SOURCE_B, 30)
    rc_s2, path_s2, _ = run_blend(SOURCE_B, SOURCE_A, 70)
    if rc_s1 == 0 and rc_s2 == 0:
        d1 = to_win(path_s1).parent
        d2 = to_win(path_s2).parent
        record('swap-direct', (d1 / 'table.d4lut').read_bytes() == (d2 / 'table.d4lut').read_bytes(),
               'blend(A,B,30) vs blend(B,A,70) direct tables identical')
        record('swap-composed', (d1 / 'table-stock3d.d4lut').read_bytes() == (d2 / 'table-stock3d.d4lut').read_bytes(),
               'swap composed tables identical')
    else:
        record('swap-direct', False, f'rc {rc_s1}/{rc_s2}')
        record('swap-composed', False, 'not reached')

    # ---- cache behaviour
    stat_before = dir_stat(dir50)
    rc2, path2, _ = run_blend(SOURCE_A, SOURCE_B, 50)
    stat_after = dir_stat(dir50)
    record('cache-hit', rc2 == 0 and path2 == to_posix(dir50 / 'table.d4lut') and stat_before == stat_after,
           'same args hit the same directory without rewriting it')
    rc3, path3, _ = run_blend(SOURCE_A, SOURCE_B, 40)
    record('cache-percent-miss', rc3 == 0 and to_win(path3).parent.name != dir50.name,
           'changed percent produces a different directory')

    # corrupted table in an existing cache dir must be rejected
    target = dir50 / 'table.d4lut'
    original = target.read_bytes()
    corrupted = bytearray(original)
    corrupted[100] = (corrupted[100] + 1) % 256
    target.write_bytes(bytes(corrupted))
    rc4, _, _ = run_blend(SOURCE_A, SOURCE_B, 50)
    record('cache-corrupt-rejected', rc4 == 5, f'corrupted cache dir rejected with rc={rc4}')
    target.write_bytes(original)
    rc4b, _, _ = run_blend(SOURCE_A, SOURCE_B, 50)
    record('cache-restored-ok', rc4b == 0, 'restored bytes hit the cache again')

    (dir50 / 'table-stock3d.d4lut').unlink()
    rc5, _, _ = run_blend(SOURCE_A, SOURCE_B, 50)
    record('cache-missing-stock3d-rejected', rc5 == 5, f'missing composed table rejected with rc={rc5}')
    rc5b, _, _ = run_blend(SOURCE_A, SOURCE_B, 51)
    record('cache-regen-after-missing', rc5b == 0, 'fresh percent regenerates cleanly after a rejected dir')

    rc6, _, _ = run_blend('Bad_ID', SOURCE_B, 50)
    record('invalid-id-rejected', rc6 == 2, f'invalid id rejected with rc={rc6}')
    rc7, _, _ = run_blend('no-such-look', SOURCE_B, 50)
    record('missing-look-rejected', rc7 == 5, f'missing look rejected with rc={rc7}')
    rc8, _, _ = run_blend(SOURCE_A, SOURCE_B, 101)
    record('percent-range-rejected', rc8 == 2, f'percent 101 rejected with rc={rc8}')

    # ---- nested blend / tune sources refused at the entry (rc 2, before validation)
    rc_n, _, _ = run_blend('nx-blend-0000000000000000', SOURCE_B, 50)
    record('nested-blend-rejected', rc_n == 2, f'nested blend source rejected with rc={rc_n}')
    rc_t1, _, _ = run_blend('nx-tune-0000000000000000', SOURCE_B, 50)
    rc_t2, _, _ = run_blend(SOURCE_A, 'nx-tune-0000000000000000', 50)
    record('nested-tune-rejected', rc_t1 == 2 and rc_t2 == 2,
           f'tune sources rejected with rc={rc_t1}/{rc_t2}')

    # ---- endpoint without a source composed variant
    rc9, path9, err9 = run_blend(SOURCE_NO_STOCK, SOURCE_NO_STOCK, 0)
    if rc9 == 0 and path9:
        dir9 = to_win(path9).parent
        m9 = list(read_table(dir9 / 'table.d4lut'))
        c9 = list(read_table(dir9 / 'table-stock3d.d4lut'))
        record('no-stock-endpoint-table', m9 == a, 'copy endpoint table byte-equal')
        record('no-stock-endpoint-composed', c9 == compose(a, factory),
               'missing source stock3d generated from the embedded factory matches the reference')
    else:
        record('no-stock-endpoint-table', False, f'rc={rc9} err={err9}')
        record('no-stock-endpoint-composed', False, 'not reached')

    # ---- source composed-table regeneration yields a fresh directory
    # (a stale endpoint copy must never wedge the cache with a permanent rc 5)
    rc_g1, path_g1, _ = run_blend(SOURCE_A, SOURCE_B, 0)
    old_name = to_win(path_g1).parent.name if rc_g1 == 0 and path_g1 else None
    (FIXTURE / 'looks' / SOURCE_A / 'table-stock3d.d4lut').write_bytes(
        (PROJECT / 'looks' / SOURCE_B / 'table-stock3d.d4lut').read_bytes())
    rc_g2, path_g2, _ = run_blend(SOURCE_A, SOURCE_B, 0)
    new_name = to_win(path_g2).parent.name if rc_g2 == 0 and path_g2 else None
    record('source-stock3d-change-new-dir', rc_g2 == 0 and path_g2 and new_name != old_name,
           f'changed source stock3d -> fresh cache dir (old {old_name}, new {new_name})')

    # ---- offline 33^3 cross-check at 50% (recorded, no hard threshold)
    ref = offline_reference(a, b, factory, 0.5)
    deltas = sorted(abs(c50[i] - ref[i]) for i in range(2190))
    summary = {
        'max': deltas[-1], 'mean': sum(deltas) / len(deltas),
        'p95': deltas[int(len(deltas) * 0.95)], 'p99': deltas[int(len(deltas) * 0.99)],
        'over_4': sum(1 for d in deltas if d > 4), 'over_8': sum(1 for d in deltas if d > 8),
    }
    record('offline-crosscheck-recorded', True, json.dumps(summary))

    finish()


def finish():
    passed = sum(1 for r in results if r['passed'])
    total = len(results)
    report = {'passed': passed, 'total': total, 'all_passed': passed == total, 'results': results}
    (TEST_LOGS / 'probe_lut_blend.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f'probe_lut_blend: {passed}/{total} passed')
    sys.exit(0 if passed == total else 1)


if __name__ == '__main__':
    main()
