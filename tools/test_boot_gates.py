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

    def test_1b_lut_boot_lf_and_no_bashisms(self):
        # The camera runs stock BusyBox ash; CRLF and bash-only syntax must not
        # creep into the boot gate.
        data = (MFW / 'lut-boot.sh').read_bytes()
        self.assertNotIn(b'\r', data)
        text = data.decode('utf-8')
        for token in ('[[', 'local ', 'function '):
            self.assertNotIn(token, text)

    def test_1c_boot_stall_gates_present(self):
        text = (MFW / 'lut-boot.sh').read_text(encoding='utf-8')
        # Idle observation runs before the heavy boot restore.
        pre = text.index('boot_diag_sample pre-boot')
        idle = text.index('boot_idle_wait "${camera##*/}"')
        prewarm = text.index('boot_prewarm_admission "${camera##*/}"')
        engine = text.index('"$HERE/bin/lut_engine.arm" boot')
        self.assertLess(pre, idle)
        self.assertLess(idle, prewarm)
        self.assertLess(prewarm, engine)
        # Both new gates are revertible and bounded.
        self.assertIn('NX_BOOT_IDLE_WAIT:-1', text)
        self.assertIn('NX_BOOT_PREWARM:-1', text)
        self.assertIn('NX_BOOT_IDLE_WAIT_MS:-4000', text)
        self.assertIn('[ "$idle_limit" -le 8000 ]', text)
        # preview=1 must also run a smartfilter warm-up instead of skipping it.
        self.assertIn('boot_wait_smartfilter_prewarm', text)

    def test_1d_idle_wait_waits_for_running_main_thread(self):
        lut_boot = wsl_path(MFW / 'lut-boot.sh')
        # A fake /proc entry cannot be redirected, so exercise the helper with
        # a real short-lived process: a busy shell must consume the budget,
        # an idle sleeper must confirm immediately.
        script = f'''
set -eu
d=$(mktemp -d /tmp/nx-idle-gate-XXXXXX)
trap 'kill "$busy" 2>/dev/null || :; rm -rf "$d"' EXIT
fixture=0
boot_note() {{ :; }}
eval "$(sed -n '/^boot_idle_wait()/,/^}}/p' {shlex.quote(lut_boot)})"
# Busy: the helper must not spin forever on a thread that never idles.
NX_BOOT_IDLE_WAIT_MS=300 NX_BOOT_IDLE_CONFIRM=1
sh -c 'while :; do :; done' &
busy=$!
t0=$(date +%s%N)
boot_idle_wait "$busy"
t1=$(date +%s%N)
elapsed_ms=$(( (t1 - t0) / 1000000 ))
[ "$elapsed_ms" -ge 250 ]
[ "$elapsed_ms" -le 2000 ]
# Idle: a sleeping process is accepted immediately.
sleep 5 &
idle=$!
t0=$(date +%s%N)
boot_idle_wait "$idle"
t1=$(date +%s%N)
fast_ms=$(( (t1 - t0) / 1000000 ))
[ "$fast_ms" -le 1200 ]
kill "$idle" 2>/dev/null || :
wait "$idle" 2>/dev/null || :
# Revert switch must return before observing anything.
NX_BOOT_IDLE_WAIT=0
t0=$(date +%s%N)
boot_idle_wait "$busy"
t1=$(date +%s%N)
off_ms=$(( (t1 - t0) / 1000000 ))
[ "$off_ms" -le 200 ]
echo "busy_ms=$elapsed_ms idle_ms=$fast_ms off_ms=$off_ms"
'''
        res = wsl_sh(script)
        self.assertIn('busy_ms=', res.stdout)

    def test_1e_prewarm_gate_reuses_marker_and_lock(self):
        lut_boot = wsl_path(MFW / 'lut-boot.sh')
        script = f'''
set -eu
d=$(mktemp -d /tmp/nx-prewarm-gate-XXXXXX)
trap 'rm -rf "$d"' EXIT
state=$d/state
mkdir -p "$state" "$d/bin"
cat <<'EOF' > "$d/bin/lut_live_loader.arm"
#!/bin/sh
printf 'prewarm %s\\n' "$*" >> "$NX_PREWARM_LOG"
exit 0
EOF
chmod 755 "$d/bin/lut_live_loader.arm"
export NX_PREWARM_LOG="$d/calls.log"
: > "$NX_PREWARM_LOG"
fixture=0
HERE=$d
boot_note() {{ :; }}
eval "$(sed -n '/^boot_prewarm_admission()/,/^}}/p' {shlex.quote(lut_boot)})"
# First call hashes once and publishes the marker.
boot_prewarm_admission 1234
[ "$(grep -c prewarm "$NX_PREWARM_LOG")" -eq 1 ]
[ -e "$state/lut-admission-prewarmed" ]
# Second call sees the marker and must not hash again.
boot_prewarm_admission 1234
[ "$(grep -c prewarm "$NX_PREWARM_LOG")" -eq 1 ]
# Revert switch never invokes the loader.
rm -f "$state/lut-admission-prewarmed"
NX_BOOT_PREWARM=0 boot_prewarm_admission 1234
[ "$(grep -c prewarm "$NX_PREWARM_LOG")" -eq 1 ]
# A held lock must not block past the bounded wait, and must not hash.
rm -f "$state/lut-admission-prewarmed"
exec 7>"$state/admission-prewarm.lock"
flock 7
t0=$(date +%s)
boot_prewarm_admission 1234
t1=$(date +%s)
[ $((t1 - t0)) -le 6 ]
[ "$(grep -c prewarm "$NX_PREWARM_LOG")" -eq 1 ]
echo OK
'''
        res = wsl_sh(script)
        self.assertEqual(res.stdout.strip(), 'OK')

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
