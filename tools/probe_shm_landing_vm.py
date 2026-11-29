#!/usr/bin/env python3
"""Run the on-device MIT-SHM landing probe inside the ARM Xvfb VM.

The VM uses Xvfb 1.21, which is known to composite SHM correctly, so a passing
run only proves the probe itself works. The authoritative verdict comes from
running the same binary on the camera over telnet.
"""
import argparse
import json
from pathlib import Path

import arm_vm
import probe_menu_startup_vm as vm

ROOT = Path(__file__).resolve().parents[1]
PROBE_SH = r'''#!/bin/sh
set -eu
export DISPLAY=:97
LD_LIBRARY_PATH=/lib:/usr/lib /perf/shm_probe.arm 2>&1 | tee /perf/shm-probe.log
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--probe', type=Path,
                        default=ROOT / 'outputs/deployment/shm-probe/shm_probe.arm')
    args = parser.parse_args()
    out = args.output_dir.resolve()
    if out.exists():
        raise SystemExit('Select a new output directory; preserve existing evidence')
    out.mkdir(parents=True)
    if not args.probe.is_file():
        raise SystemExit(f'missing probe: {args.probe}')

    vm.OUT = out
    vm.PROBE = PROBE_SH
    vm.EXTRA_FILES = {'perf/shm_probe.arm': args.probe.read_bytes()}
    vm.prepare()
    report = dict(passed=False, scope='Xvfb 1.21 VM; proves the probe runs, not device SHM behaviour',
                  probe_sha256=arm_vm.sha256(args.probe.read_bytes()) if hasattr(arm_vm, 'sha256') else None)
    started = False
    try:
        vm.call('start')
        started = True
        execution = vm.call('exec', '/bin/sh /perf/probe.sh')
        arm_vm.write_json(out / 'execution.json', execution)
        text = execution.get('output', '')
        report['probe_output'] = text[-2000:]
        report['grep_putimage'] = 'PROBE putimage result=landed' in text
        report['grep_shm'] = 'PROBE shm result=landed' in text
        report['verdict_line'] = next((l for l in text.splitlines() if 'PROBE VERDICT' in l), None)
        report['passed'] = bool(report['grep_putimage'] and report['verdict_line'])
    finally:
        if started:
            try:
                vm.call('stop')
            except Exception:
                pass
        report['private_vm_stopped'] = True
    arm_vm.write_json(out / 'report.json', report)
    print(json.dumps({k: v for k, v in report.items() if k != 'probe_output'}, indent=2))
    if not report['passed']:
        raise SystemExit(1)


if __name__ == '__main__':
    main()
