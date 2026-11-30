"""Focused ARM VM checks for the S1 native --sync preflight/repair contract.

Reuses the private hot-swap VM/fixture and its B-chain setup, then appends
rejection and job-tamper cases.  This is evidence-only; it does not change the
27-check acceptance report.
"""
import argparse
import json
import hashlib
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))

import probe_lut_hot_swap_vm as hot  # noqa: E402
import probe_ipcs_session_vm as session  # noqa: E402
import probe_smartfilter_vm as boundary  # noqa: E402
import arm_vm  # noqa: E402

OUT = None
MARKER = 'LUT_HOT_SWAP_PRIVATE_VM_READY'

APPEND = r'''
# S1 native sync rejection/tamper probes. Expected rejects are allowed to fail
# sync_run; each case then checks the exact error and the absence of a retry.
GUARD=/tmp/nx300m-smartfilter-preview.uncertain
SEL=/var/run/nx300m-lut-selection
BACKEND=/var/run/nx300m-preview-backend
saved_selection=$(cat "$SEL")
saved_backend=$(cat "$BACKEND")
expect_reject() {
    label=$1; pattern=$2
    [ "$(cat "$label.exit")" != 0 ] || { echo "B6_UNEXPECTED_SUCCESS $label"; exit 1; }
    grep -q "$pattern" "$label.stderr" || { echo "B6_REJECT_TEXT $label"; exit 1; }
}
printf '93 /perf/looks/missing/table.d4lut 100\n' > "$SEL"
sync_run b6-missing || :
expect_reject b6-missing 'missing or linked'
printf '94 /perf/looks/../identity/table.d4lut 100\n' > "$SEL"
sync_run b6-invalid-path || :
expect_reject b6-invalid-path 'invalid look ID'
printf '95 /perf/looks/monochrome/table.d4lut 101\n' > "$SEL"
sync_run b6-invalid-strength || :
expect_reject b6-invalid-strength 'strength must be 0..100'
printf '96 /perf/looks/monochrome/table.d4lut 100\n' > "$SEL"
saved_id=${NX300M_MOD_SOURCE_ID:-}
NX300M_MOD_SOURCE_ID=0:0; export NX300M_MOD_SOURCE_ID
sync_run b6-source-id || :
NX300M_MOD_SOURCE_ID=$saved_id; export NX300M_MOD_SOURCE_ID
expect_reject b6-source-id 'source identity changed'
rm -f /perf/.state/lut-fps
ln -s /perf/looks /perf/.state/lut-fps
sync_run b6-fps-symlink || :
expect_reject b6-fps-symlink 'symbolic link'
rm -f /perf/.state/lut-fps
printf 'existing unresolved operation; retain exact evidence\n' > "$GUARD"
cp "$GUARD" b6-guard.before
sync_run b6-uncertain || :
expect_reject b6-uncertain '禁止重武装'
cp "$GUARD" b6-guard.after
cmp "$GUARD" b6-guard.before || { echo "B6_GUARD_CHANGED"; exit 1; }
rm -f "$GUARD"
mv "$BACKEND" b6-backend.saved
sync_run b6-disabled || :
expect_reject b6-disabled 'not enabled'
mv b6-backend.saved "$BACKEND"
printf '%s\n' "$saved_selection" > "$SEL"
# First failure log creation: the card-side file does not exist yet. The
# loader rejects a 4380-byte table whose first word is out of range, so the
# failure reaches sync_result and must create /perf/fn-key.log safely.
mkdir -p /perf/looks/bad
cp /perf/looks/monochrome/table.d4lut /perf/looks/bad/table.d4lut
printf '\377\377' | /rescue/busybox dd of=/perf/looks/bad/table.d4lut bs=1 count=2 conv=notrunc 2>/dev/null
printf '97 /perf/looks/bad/table.d4lut 100\n' > "$SEL"
rm -f /perf/fn-key.log
NX_FN_KEY_LOG=/perf/fn-key.log; export NX_FN_KEY_LOG
sync_run b6-first-log || :
[ "$(cat b6-first-log.exit)" != 0 ] || { echo "B6_FIRST_LOG_SUCCESS"; exit 1; }
[ -s /perf/fn-key.log ] || { echo "B6_FIRST_LOG_MISSING"; exit 1; }
grep -q 'NX_PREVIEW_FAILURE command=sync' /perf/fn-key.log || { echo "B6_FIRST_LOG_BANNER"; exit 1; }
grep -q 'NX_PREVIEW_FAILURE_END' /perf/fn-key.log || { echo "B6_FIRST_LOG_END"; exit 1; }
cp /perf/fn-key.log b6-first-log.fn-key
rm -f /perf/fn-key.log
unset NX_FN_KEY_LOG
rm -rf /perf/looks/bad
printf '%s\n' "$saved_selection" > "$SEL"
job=/tmp/nx300m-sf-job.sync
printf x >> "$job/loader.arm"
sync_run b6-job-repair || :
[ "$(cat b6-job-repair.exit)" = 0 ] || { echo "B6_JOB_REPAIR_RC"; exit 1; }
cmp -s "$job/loader.arm" "$RUNTIME/bin/smartfilter_loader.arm" || { echo "B6_JOB_REPAIR_BYTES"; exit 1; }
mkdir -p "$RUNTIME/ipcs-diagnostic/bin" "$RUNTIME/ipcs-diagnostic/lib"
cp "$RUNTIME/bin/smartfilter_loader.arm" "$RUNTIME/ipcs-diagnostic/bin/smartfilter_loader.arm"
cp "$RUNTIME/lib/smartfilter_ram.bin" "$RUNTIME/ipcs-diagnostic/lib/smartfilter_ram.bin"
printf '1\n' > "$RUNTIME/IPCS_OPEN_DIAGNOSTIC"
printf '1\n' > "$RUNTIME/IPCS_SESSION_PREVIEW"
chmod 400 "$RUNTIME/ipcs-diagnostic/bin/smartfilter_loader.arm" "$RUNTIME/ipcs-diagnostic/lib/smartfilter_ram.bin" "$RUNTIME/IPCS_OPEN_DIAGNOSTIC" "$RUNTIME/IPCS_SESSION_PREVIEW"
rm -f "$job/loader.arm" "$job/blob.bin"
sync_run b6-diag-0400 || :
[ "$(cat b6-diag-0400.exit)" = 0 ] || { echo "B6_DIAG_0400_RC"; exit 1; }
[ "$(stat -c '%a' "$job/loader.arm")" = 500 ] || { echo "B6_DIAG_0400_MODE"; exit 1; }
cmp -s "$job/loader.arm" "$RUNTIME/ipcs-diagnostic/bin/smartfilter_loader.arm" || { echo "B6_DIAG_0400_BYTES"; exit 1; }
rm -rf "$RUNTIME/ipcs-diagnostic" "$RUNTIME/IPCS_OPEN_DIAGNOSTIC" "$RUNTIME/IPCS_SESSION_PREVIEW"
printf '1\n' > b6.done
'''


def configure_probe():
    probe = hot.PROBE.replace(
        'sync_run b5-skip\ncat /proc/$pid/maps',
        'sync_run b5-skip\n' + APPEND + 'cat /proc/$pid/maps')
    if probe == hot.PROBE:
        raise RuntimeError('B5 insertion point not found')
    session.OUT = boundary.OUT = OUT
    boundary.SOCKET = '/tmp/nx300m-lut-sync-reject-private'
    boundary.MARKER = MARKER
    boundary.PROBE = probe
    boundary.call = session.call
    boundary.configure()
    return probe


def main():
    global OUT
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output-dir', type=Path, required=True)
    OUT = parser.parse_args().output_dir.resolve()
    if OUT.exists():
        raise RuntimeError('Preserve evidence: output directory already exists')
    OUT.mkdir(parents=True)
    probe = configure_probe()
    (OUT / 'guest-probe.sh').write_text(probe, encoding='utf-8')
    report = dict(passed=False, physical_camera_verified=False,
                  scope='private ARM VM; native --sync preflight rejects and job asset repair; '
                        'no camera, no card')
    try:
        session.prepare()
        for name in ('smartfilter_probe_launcher.arm', 'smartfilter_loader.arm',
                     'smartfilter_ram.bin'):
            path = ROOT / 'outputs/deployment/smartfilter-session' / name
            report[name + '_sha256'] = hashlib.sha256(path.read_bytes()).hexdigest()
        script = ROOT / 'mod/deployment/mfw/smartfilter-live-preview.sh'
        report['smartfilter-live-preview.sh_sha256'] = \
            hashlib.sha256(script.read_bytes()).hexdigest()
        boundary.call('start')
        serial = OUT / 'serial.log'
        deadline = __import__('time').monotonic() + 240
        while __import__('time').monotonic() < deadline:
            if serial.exists() and MARKER in serial.read_text(errors='replace'):
                break
            __import__('time').sleep(.5)
        else:
            raise TimeoutError('private VM boot timeout')
        execution = boundary.call('exec', '/bin/sh /arm-vm/mfw-probe.sh', vm_timeout=600)
        arm_vm.write_json(OUT / 'execution.json', execution)
        guest = boundary.collect()
        report['execution_exit'] = execution['exit_code']
        report['execution_done'] = 'LUT_HOT_SWAP_PROBE_DONE' in execution['output']
        gates = {
            'missing_table': ('b6-missing.exit', 'b6-missing.stderr', 'missing or linked'),
            'invalid_path': ('b6-invalid-path.exit', 'b6-invalid-path.stderr', 'invalid look ID'),
            'invalid_strength': ('b6-invalid-strength.exit', 'b6-invalid-strength.stderr',
                                 'strength must be 0..100'),
            'source_id': ('b6-source-id.exit', 'b6-source-id.stderr', 'source identity changed'),
            'fps_symlink': ('b6-fps-symlink.exit', 'b6-fps-symlink.stderr', 'symbolic link'),
            'uncertain_guard': ('b6-uncertain.exit', 'b6-uncertain.stderr', '禁止重武装'),
            'backend_disabled': ('b6-disabled.exit', 'b6-disabled.stderr', 'not enabled'),
        }
        checks = {}
        for name, (exit_name, err_name, text) in gates.items():
            checks[name] = (guest / exit_name).read_text().strip() != '0' and \
                           text in (guest / err_name).read_text(errors='replace')
        checks['guard_bytes_unchanged'] = (guest / 'b6-guard.before').read_bytes() == \
                                          (guest / 'b6-guard.after').read_bytes()
        checks['job_loader_repaired'] = (guest / 'b6-job-repair.exit').read_text().strip() == '0'
        checks['diag_0400_synced'] = (guest / 'b6-diag-0400.exit').read_text().strip() == '0'
        first_log = (guest / 'b6-first-log.fn-key').read_text(errors='replace')
        checks['first_failure_log_created'] = (
            (guest / 'b6-first-log.exit').read_text().strip() != '0' and
            'NX_PREVIEW_FAILURE command=sync' in first_log and
            'NX_PREVIEW_FAILURE_END' in first_log)
        checks['probe_done'] = (guest / 'b6.done').read_text().strip() == '1'
        report['checks'] = checks
        report['passed'] = (execution['exit_code'] == 0 and
                            report['execution_done'] and all(checks.values()))
    finally:
        try:
            arm_vm.write_json(OUT / 'shutdown.json', boundary.call('stop'))
            report['private_vm_stopped'] = True
        except Exception as exc:
            report['private_vm_stopped'] = False
            report['shutdown_error'] = str(exc)
        arm_vm.write_json(OUT / 'report.json', report)
    print(json.dumps(report, ensure_ascii=False, indent=2))


if __name__ == '__main__':
    main()
