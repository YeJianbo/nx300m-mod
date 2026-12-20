import os, sys
from pathlib import Path
ROOT = Path(__file__).resolve().parents[1]
LIMITS = [
    ('project total', ROOT, 12 * 1024 ** 3),
    ('outputs', ROOT / 'outputs', 6 * 1024 ** 3),
    ('outputs/review', ROOT / 'outputs/review', 2 * 1024 ** 3),
    ('outputs/releases', ROOT / 'outputs/releases', 3 * 1024 ** 3),
    ('scratch', ROOT / 'scratch', 1 * 1024 ** 3),
    ('work', ROOT / 'work', 3 * 1024 ** 3),
]
SKIP = {'.git', '__pycache__'}
def measure(p):
    total = 0
    for dp, dns, fns in os.walk(p):
        dns[:] = [d for d in dns if d not in SKIP]
        for f in fns:
            try: total += os.path.getsize(os.path.join(dp, f))
            except OSError: pass
    return total
failed = 0
for label, path, cap in LIMITS:
    size = measure(path) if path.exists() else 0
    over = size > cap
    if over: failed += 1
    print('%s %-18s MB=%.1f cap_MB=%.0f' % ('OVER' if over else 'OK  ', label, size / 1048576, cap / 1048576))
initramfs = list((ROOT / 'outputs').rglob('initramfs.cpio.gz')) if (ROOT / 'outputs').exists() else []
if len(initramfs) > 2:
    failed += 1
    print('OVER initramfs copies=%d (limit 2)' % len(initramfs))
else:
    print('OK   initramfs copies=%d' % len(initramfs))
leftovers = []
rel = ROOT / 'outputs/releases'
if rel.exists():
    for d in rel.rglob('*'):
        if d.is_dir() and (d.name in ('windows-build', 'windows-dist', 'windows-package') or d.name.startswith('full-before-')):
            leftovers.append(d)
if leftovers:
    failed += 1
    print('OVER packaging leftovers=%d' % len(leftovers))
    for d in leftovers[:10]:
        print('  ' + str(d.relative_to(ROOT)))
else:
    print('OK   packaging leftovers=0')
print('RESULT=FAIL' if failed else 'RESULT=PASS')
sys.exit(1 if failed else 0)