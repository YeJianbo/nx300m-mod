#!/usr/bin/env python3
"""Build and fixture-test the NX300M body-status module (H01-H03).

Compiles mod/metol/remote/body_status_test.c and body_status_probe.c
with the host compiler, runs the C fixture test, then runs the probe
against fixture files and two fake prefman binaries (one answering
`value = N (0x...)`, one reporting a shared-memory failure together
with a decoy `value = 0` line). If the NX300M cross toolchain is
present it also performs an ARM compile-only check of the probe.

All build artifacts live in a temporary directory that is removed
afterwards. Prints RESULT PASS/FAIL.
"""
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

PROJECT = Path(__file__).resolve().parents[1]
REMOTE = PROJECT / 'mod' / 'metol' / 'remote'
ARM_GCC = Path('/opt/nx300m-toolchain/usr/bin/arm-linux-gnueabi-gcc')

FAKE_PREFMAN_OK = """#!/bin/sh
# fake prefman: get <group> <offset> l
if [ "$2" = "3" ]; then echo "value = 12345 (0x00003039)"; exit 0; fi
if [ "$2" = "1" ]; then echo "value = 678 (0x000002a6)"; exit 0; fi
echo "value = 0 (0x00000000)"; exit 0
"""

FAKE_PREFMAN_FAILING = """#!/bin/sh
echo "pref_get_shm(3) failed!" >&2
echo "value = 0 (0x00000000)"
exit 0
"""


def run(command, **kwargs):
    return subprocess.run(command, capture_output=True, text=True, **kwargs)


def check(name, condition, failures):
    print(('PASS ' if condition else 'FAIL ') + name)
    if not condition:
        failures.append(name)


def main():
    failures = []
    cc = shutil.which(os.environ.get('CC', '')) or shutil.which('gcc') \
        or shutil.which('cc') or shutil.which('clang')
    if not cc:
        print('RESULT FAIL no host C compiler (gcc/cc/clang) found')
        return 1
    flags = ['-std=gnu99', '-O2', '-Wall', '-Wextra', '-Werror',
             '-I' + str(REMOTE)]
    with tempfile.TemporaryDirectory(prefix='nx-body-status-') as tmp:
        tmp = Path(tmp)
        test_bin = tmp / 'body_status_test'
        probe_bin = tmp / 'body_status_probe'
        result = run([cc, *flags, str(REMOTE / 'body_status_test.c'),
                      '-o', str(test_bin)])
        check('compile_test', result.returncode == 0, failures)
        if result.returncode:
            print(result.stdout[-2000:] + result.stderr[-4000:])
        result = run([cc, *flags, str(REMOTE / 'body_status_probe.c'),
                      '-o', str(probe_bin)])
        check('compile_probe_host', result.returncode == 0, failures)
        if result.returncode:
            print(result.stdout[-2000:] + result.stderr[-4000:])
        if failures:
            print('RESULT FAIL')
            return 1

        result = run([str(test_bin)])
        check('c_fixture_test', result.returncode == 0 and
              'RESULT PASS' in result.stdout, failures)
        print(result.stdout.strip())

        # Fixture tree: Capacity record (level digit 4), charger on,
        # unitless power_supply capacity, one thermister record.
        fixtures = tmp / 'fixtures'
        fixtures.mkdir()
        (fixtures / 'Capacity').write_bytes(b'RG002\n41\n<DATA>\n4')
        (fixtures / 'charger1_online').write_text('1\n')
        (fixtures / 'capacity').write_text('1330\n')
        (fixtures / 'voltage_now').write_text('3700000\n')
        (fixtures / 'voltage_absurd').write_text('999999999\n')
        sensor_temp = 1940  # mean>>2 485 -> 25C by the stock formula
        records = [sensor_temp] * 10 + [1800] * 10  # DSP -> 34C
        (fixtures / 'thermister').write_bytes(struct.pack('<20I', *records))
        (fixtures / 'thermister-short').write_bytes(b'\x00' * 40)

        fake_ok = tmp / 'prefman-ok'
        fake_ok.write_text(FAKE_PREFMAN_OK)
        fake_ok.chmod(0o755)
        fake_fail = tmp / 'prefman-failing'
        fake_fail.write_text(FAKE_PREFMAN_FAILING)
        fake_fail.chmod(0o755)

        def probe_json(*extra):
            result = run([str(probe_bin), '--json',
                          '--capacity', str(fixtures / 'Capacity'),
                          '--charger', str(fixtures / 'charger1_online'),
                          '--capacity-raw', str(fixtures / 'capacity'),
                          '--voltage-now', str(fixtures / 'voltage_now'),
                          *extra])
            if result.returncode != 0:
                return None, result
            try:
                return json.loads(result.stdout), result
            except ValueError:
                return None, result

        data, result = probe_json('--prefman', str(fake_ok), '--temperature',
                                  '--thermister', str(fixtures / 'thermister'))
        check('probe_json_runs', data is not None, failures)
        if data is not None:
            check('probe_shutter_sysrw', data['shutter_count'] == 12345, failures)
            check('probe_release_count', data['capture_release_count'] == 678, failures)
            check('probe_level_digit', data['battery_level'] == 4, failures)
            check('probe_percent_always_null', data['battery_percent'] is None, failures)
            check('probe_charging', data['battery_charging'] is True, failures)
            check('probe_capacity_raw', data['battery_capacity_raw'] == 1330, failures)
            check('probe_capacity_raw_unit',
                  data['battery_capacity_raw_unit'] == 'unknown', failures)
            check('probe_temperature', data['temperature_c'] == 25, failures)
            check('probe_dsp_temperature', data['dsp_temperature_c'] == 34, failures)
            check('probe_voltage_uv_window', data['voltage_mv'] == 3700, failures)

        # A voltage_now outside the 1.0-6.0 V microvolt window is
        # unknown, never a guessed millivolt value (last path wins).
        data, _ = probe_json('--voltage-now',
                             str(fixtures / 'voltage_absurd'))
        check('probe_voltage_absurd_unknown',
              data is not None and data['voltage_mv'] is None, failures)

        # Without --temperature the thermister device is never read.
        data, _ = probe_json('--prefman', str(fake_ok))
        check('probe_temperature_opt_in',
              data is not None and data['temperature_c'] is None and
              data['dsp_temperature_c'] is None, failures)

        # A failing prefman (shm failure + decoy value 0) is unknown.
        data, _ = probe_json('--prefman', str(fake_fail), '--temperature',
                             '--thermister', str(fixtures / 'thermister-short'))
        check('probe_prefman_failure_unknown',
              data is not None and data['shutter_count'] is None and
              data['capture_release_count'] is None, failures)
        check('probe_short_thermister_unknown',
              data is not None and data['temperature_c'] is None, failures)

        # --no-prefman: counters unknown, file fields still sampled.
        data, _ = probe_json('--no-prefman')
        check('probe_no_prefman',
              data is not None and data['shutter_count'] is None and
              data['battery_level'] == 4, failures)

        # --panel is the in-camera panel contract: key=value lines, the
        # literal unknown for unread fields, temperature only on opt-in.
        def probe_panel(*extra):
            result = run([str(probe_bin), '--panel',
                          '--capacity', str(fixtures / 'Capacity'),
                          '--charger', str(fixtures / 'charger1_online'),
                          '--capacity-raw', str(fixtures / 'capacity'),
                          '--voltage-now', str(fixtures / 'voltage_now'),
                          *extra])
            fields = {}
            for line in result.stdout.splitlines():
                if '=' in line:
                    key, value = line.split('=', 1)
                    fields[key] = value
            return fields, result

        fields, result = probe_panel('--prefman', str(fake_ok), '--temperature',
                                     '--thermister', str(fixtures / 'thermister'))
        check('panel_mode_runs', result.returncode == 0 and bool(fields), failures)
        check('panel_shutter', fields.get('shutter_count') == '12345', failures)
        check('panel_release_count',
              fields.get('capture_release_count') == '678', failures)
        check('panel_battery_level_digit', fields.get('battery_level') == '4', failures)
        check('panel_charging', fields.get('battery_charging') == 'true', failures)
        check('panel_capacity_raw',
              fields.get('battery_capacity_raw') == '1330', failures)
        check('panel_temperature', fields.get('temperature_c') == '25', failures)
        check('panel_dsp_temperature',
              fields.get('dsp_temperature_c') == '34', failures)
        check('panel_voltage_mv', fields.get('voltage_mv') == '3700', failures)

        fields, _ = probe_panel('--voltage-now',
                                str(fixtures / 'voltage_absurd'))
        check('panel_voltage_absurd_unknown',
              fields.get('voltage_mv') == 'unknown', failures)

        fields, _ = probe_panel('--prefman', str(fake_ok))
        check('panel_temperature_opt_in',
              fields.get('temperature_c') == 'unknown' and
              fields.get('dsp_temperature_c') == 'unknown', failures)

        fields, _ = probe_panel('--prefman', str(fake_fail), '--temperature',
                                '--thermister', str(fixtures / 'thermister-short'))
        check('panel_failures_unknown',
              fields.get('shutter_count') == 'unknown' and
              fields.get('capture_release_count') == 'unknown' and
              fields.get('temperature_c') == 'unknown' and
              fields.get('battery_level') == '4', failures)

        # Text mode stays human-legible and marks unknowns as such.
        result = run([str(probe_bin), '--no-prefman',
                      '--capacity', str(fixtures / 'Capacity')])
        check('probe_text_mode',
              result.returncode == 0 and 'unknown' in result.stdout and
              'not percent' in result.stdout, failures)

        if ARM_GCC.exists():
            # Object compile only: final ARM linking follows the
            # remote backend's stock-libc pattern (tools/build_remote.py),
            # which the integration step owns.
            arm_obj = tmp / 'body_status_probe.arm.o'
            env = dict(os.environ)
            tool_lib = str(ARM_GCC.parents[1] / 'lib' / 'x86_64-linux-gnu')
            env['LD_LIBRARY_PATH'] = tool_lib + os.pathsep + env.get('LD_LIBRARY_PATH', '')
            result = run([str(ARM_GCC), '-std=gnu99', '-O2', '-Wall',
                          '-Wextra', '-Werror', '-mfloat-abi=soft', '-c',
                          '-I' + str(REMOTE),
                          str(REMOTE / 'body_status_probe.c'),
                          '-o', str(arm_obj)], env=env)
            check('compile_probe_arm_object', result.returncode == 0, failures)
            if result.returncode:
                print(result.stderr[-4000:])
        else:
            print('SKIP compile_probe_arm_object (toolchain not present)')

    if failures:
        print('RESULT FAIL failures=%s' % ','.join(failures))
        return 1
    print('RESULT PASS')
    return 0


if __name__ == '__main__':
    sys.exit(main())
