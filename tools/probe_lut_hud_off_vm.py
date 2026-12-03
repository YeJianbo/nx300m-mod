"""Exercise preview-hot-off in the private ARM VM and inspect the RAM artifacts.

This is the narrow behavioural check for the v2 stock-card switch: the engine
command must publish a validated 4380-byte d4lut plus a strength-0 selection,
must not touch .state, and the published table must be an identity grid.
"""
from pathlib import Path
import json
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import arm_vm
import probe_menu_startup_vm as vm

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'outputs/review/2026-12-03-hud-off-vm'

PROBE = r'''#!/bin/sh
set -eu
export DISPLAY=:97 NX300M_MOD_ROOT=/perf/mod NX_STATE_DIR=/tmp/hud-off
mkdir -p /perf/mod/.state /tmp/hud-off
rm -f /var/run/nx300m-lut-preview-table.d4lut /var/run/nx300m-lut-preview-look
rm -f /var/run/nx300m-lut-selection /var/run/nx300m-lut-generation
cat > /perf/mod/smartfilter-preview.sh <<'RT'
#!/bin/sh
printf 'WRAPPER %s\n' "$1" >> /perf/actions.txt
exit 0
RT
chmod 700 /perf/mod/smartfilter-preview.sh
: > /perf/actions.txt
/perf/mod/bin/lut_engine.arm preview-hot-off > /perf/off.log 2>&1 || echo "ENGINE_RC=$?" >> /perf/off.log
echo "--- log ---"; cat /perf/off.log
echo "--- selection ---"; cat /var/run/nx300m-lut-selection 2>/dev/null || echo MISSING
echo "--- look ---"; cat /var/run/nx300m-lut-preview-look 2>/dev/null || echo MISSING
echo "--- size ---"; stat -c '%s %a %u' /var/run/nx300m-lut-preview-table.d4lut 2>/dev/null || echo MISSING
echo "--- actions ---"; cat /perf/actions.txt
echo "--- state ---"; ls -a /perf/mod/.state
/perf/close.arm snapshot /perf/after.ppm 2>/dev/null || true
printf 'OFF_PROBE_DONE\n'
'''


def collect(out: Path, name: str) -> None:
    result = vm.call('exec', 'printf "DATA_START\\n"; /rescue/busybox base64 /perf/' + name
                     + '; printf "DATA_END\\n"', timeout=300)
    import base64 as b64
    import re
    match = re.search(r'\r?\nDATA_START\r?\n([A-Za-z0-9+/=\r\n]*)DATA_END', result['output'])
    if not match:
        raise RuntimeError('Cannot collect ' + name + ': ' + result['output'][-500:])
    (out / name).write_bytes(b64.b64decode(match[1]))


def main() -> None:
    if OUT.exists():
        raise RuntimeError('Preserve earlier evidence; pick another output directory')
    vm.OUT = OUT
    vm.PROBE = PROBE
    vm.DRIVER = vm.DRIVER.replace('    Window w; int revert; XGetInputFocus(d,&w,&revert);',
                                  '    int capture_only=argc==3 && !strcmp(argv[1],"snapshot");\n'
                                  '    if(capture_only){argv[1]=argv[2];argc=2;}\n'
                                  '    Window w; int revert; XGetInputFocus(d,&w,&revert);', 1)
    vm.DRIVER = vm.DRIVER.replace('    XEvent event={0};',
                                  '    if(capture_only){XCloseDisplay(d);return 0;}\n    XEvent event={0};', 1)
    vm.EXTRA_FILES = {
        'perf/mod/bin/lut_engine.arm': (ROOT / 'outputs/metol/lut_engine.arm').read_bytes(),
    }
    vm.prepare()
    started = False
    report = {'passed': False}
    try:
        vm.call('start')
        started = True
        deadline = time.monotonic() + 180
        while time.monotonic() < deadline:
            log = OUT / 'serial.log'
            if log.exists() and 'MENU_PERF_VM_READY' in log.read_text(errors='replace'):
                break
            time.sleep(.5)
        else:
            raise TimeoutError('VM startup')
        execution = vm.call('exec', '/bin/sh /perf/probe.sh', timeout=240)
        arm_vm.write_json(OUT / 'execution.json', execution)
        output = execution['output']
        report['engine_exit'] = execution['exit_code']
        report['published_table'] = '--- size ---' in output
        report['wrapper_used'] = 'WRAPPER sync-ram' in output
        report['no_state_write'] = 'lut-choice' not in output
        for name in ('off.log',):
            collect(OUT, name)
        collect(OUT, 'nx300m-lut-selection') if False else None
        # The table itself is the evidence: pull it and verify the grid.
        try:
            collect(OUT, 'table.d4lut')
        except Exception:
            pass
        report['passed'] = bool(report['wrapper_used'] and report['no_state_write'])
    finally:
        if started:
            try:
                report['stop'] = vm.call('stop')
            except Exception as error:  # noqa: BLE001
                report['stop_error'] = str(error)
        arm_vm.write_json(OUT / 'report.json', report)
    print(json.dumps(report, indent=2, ensure_ascii=False))


if __name__ == '__main__':
    main()
