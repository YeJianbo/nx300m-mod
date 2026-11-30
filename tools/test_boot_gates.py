#!/usr/bin/env python3
"""Contract tests for P0.2 boot serialization/diag gates and P0.3 optional milestone sync."""
from pathlib import Path
import shlex
import subprocess
import unittest

from wsl_paths import wsl_path

ROOT = Path(__file__).resolve().parents[1]
MFW = ROOT / 'mod/deployment/mfw'


def wsl_sh(script: str, check: bool = True):
    res = subprocess.run(
        ['wsl.exe', '-d', 'Debian', '-u', 'root', '-e', 'sh', '-s'],
        input=script.replace('\r\n', '\n').encode('utf-8'),
        capture_output=True,
        check=False,
    )
    out = res.stdout.decode('utf-8', 'replace')
    err = res.stderr.decode('utf-8', 'replace')
    if check and res.returncode != 0:
        raise RuntimeError(f'wsl sh exit {res.returncode}\nSTDOUT:\n{out}\nSTDERR:\n{err}')
    return subprocess.CompletedProcess(res.args, res.returncode, out, err)


class BootGateContractTests(unittest.TestCase):
    def test_1_shell_syntax_clean(self):
        for rel in ('lut-boot.sh', 'ram-stage.sh', 'autoexec-connected.sh'):
            p = wsl_path(MFW / rel)
            res = wsl_sh(f'sh -n {shlex.quote(p)}')
            self.assertEqual(res.returncode, 0, f'{rel}: {res.stderr}')

    def test_2_prewarm_yield_respects_serialize_switch(self):
        # Source just the helper definitions cleanly via sed/eval on header lines.
        lut_boot = wsl_path(MFW / 'lut-boot.sh')
        # Case A: NX_BOOT_SERIALIZE=1 yields while live owner holds boot-restore.active, then proceeds when cleared.
        script_a = f'''
set -eu
d=$(mktemp -d /tmp/nx-boot-gate-XXXXXX)
trap 'rm -rf "$d"' EXIT
state=$d/state
mkdir -p "$state"
boot_serialize=1
eval "$(sed -n '/^prewarm_yield_if_booting()/,/^}}/p' {shlex.quote(lut_boot)})"
(
    sleep 1
    rm -f "$state/boot-restore.active"
) &
holder=$!
printf '%s\\n' "$holder" > "$state/boot-restore.active"
t0=$(date +%s)
prewarm_yield_if_booting
t1=$(date +%s)
wait "$holder" || :
echo "elapsed=$((t1 - t0))"
'''
        res_a = wsl_sh(script_a)
        elapsed_a = int(res_a.stdout.strip().split('=')[1])
        self.assertGreaterEqual(elapsed_a, 1)

        # Case B: NX_BOOT_SERIALIZE=0 reverts immediately even while boot-restore.active exists.
        script_b = f'''
set -eu
d=$(mktemp -d /tmp/nx-boot-gate-XXXXXX)
trap 'rm -rf "$d"' EXIT
state=$d/state
mkdir -p "$state"
boot_serialize=0
eval "$(sed -n '/^prewarm_yield_if_booting()/,/^}}/p' {shlex.quote(lut_boot)})"
sleep 5 &
holder=$!
printf '%s\\n' "$holder" > "$state/boot-restore.active"
t0=$(date +%s)
prewarm_yield_if_booting
t1=$(date +%s)
kill "$holder" 2>/dev/null || :
wait "$holder" 2>/dev/null || :
echo "elapsed=$((t1 - t0))"
'''
        res_b = wsl_sh(script_b)
        elapsed_b = int(res_b.stdout.strip().split('=')[1])
        self.assertLessEqual(elapsed_b, 1)

    def test_3_autoexec_milestone_sync_off_by_default_and_preserves_exit_code(self):
        autoexec = wsl_path(MFW / 'autoexec-connected.sh')
        script = f'''
set -eu
d=$(mktemp -d /tmp/nx-autoexec-gate-XXXXXX)
trap 'rm -rf "$d"' EXIT
mkdir -p "$d/bin" "$d/lens" "$d/service" "$d/logs" "$d/mmc"
cat <<'EOF' > "$d/bin/sync"
#!/bin/sh
echo synced >> "$NX_SYNC_LOG"
exit 1
EOF
chmod 755 "$d/bin/sync"
cat <<'EOF' > "$d/lens/autoexec-wifi.sh"
#!/bin/sh
exit 0
EOF
cat <<'EOF' > "$d/service/mfw-service-entry.sh"
#!/bin/sh
exit 1
EOF

# Build testable shim replacing hardcoded paths and PATH with controlled temp dir.
sed -e "s|/mnt/mmc/nx300m-lens|$d/lens|g" \\
    -e "s|/mnt/mmc/nx300m-mod|$d/service|g" \\
    -e "s|/mnt/mmc|$d/mmc|g" \\
    -e "s|PATH=/bin:/usr/bin|PATH=$d/bin:/bin:/usr/bin|" \\
    {shlex.quote(autoexec)} > "$d/test-autoexec.sh"

export NX_FN_KEY_LOG="$d/logs/fn-key.log"
export NX_SYNC_LOG="$d/sync.log"

# Default (OFF): sync not called, failing service exit code (1) preserved.
rc=0
NX_BOOT_MILESTONE_SYNC=0 /bin/sh "$d/test-autoexec.sh" || rc=$?
[ "$rc" -eq 1 ]
[ ! -e "$NX_SYNC_LOG" ]

# Enabled via env: sync called twice (start + exit), even though fake sync exits 1 and service exits 1, exit code stays 1.
rc=0
NX_BOOT_MILESTONE_SYNC=1 /bin/sh "$d/test-autoexec.sh" || rc=$?
[ "$rc" -eq 1 ]
count=$(wc -l < "$NX_SYNC_LOG")
[ "$count" -eq 2 ]

# Enabled via marker file: sync called twice as well.
rm -f "$NX_SYNC_LOG"
: > "$d/service/BOOT_MILESTONE_SYNC"
rc=0
NX_BOOT_MILESTONE_SYNC=0 /bin/sh "$d/test-autoexec.sh" || rc=$?
[ "$rc" -eq 1 ]
count=$(wc -l < "$NX_SYNC_LOG")
[ "$count" -eq 2 ]
echo OK
'''
        res = wsl_sh(script)
        self.assertEqual(res.stdout.strip(), 'OK')


if __name__ == '__main__':
    unittest.main(verbosity=2)
