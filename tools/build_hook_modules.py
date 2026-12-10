"""Build all nine NX300M LD_PRELOAD hook modules into outputs/hook-modules/.

Seven modules delegate to their existing build scripts. lut_port and ui_mod
had no standalone build script, so they are compiled here with the same
flags as build_exposure_controls.py, falling back to the WSL Debian cross
gcc at /opt/nx300m-toolchain when clang is not on PATH.
"""
import argparse
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

from wsl_paths import wsl_path

PROJECT = Path(__file__).resolve().parents[1]
OUT = PROJECT / 'outputs/hook-modules'

ALL = [
    'lut_port.so', 'ui_mod.so', 'exposure_controls.so', 'shutter_limit.so',
    'color-style.so', 'lcd-capture.so', 'service-loader.so',
    'gallery-share.so', 'camera_firmware_mod.so',
]
DIRECT = {
    'lut_port.so': 'runtime/lut_port.c',
    'ui_mod.so': 'runtime/ui_mod.c',
}
DELEGATE = {
    'exposure_controls.so': (['tools/build_exposure_controls.py'], 'outputs/controls/exposure_controls.so'),
    'shutter_limit.so': (['tools/build_shutter_limit.py'], 'outputs/controls/shutter_limit.so'),
    'color-style.so': (['tools/build_color_style.py', '--build-only'], 'outputs/metol/color-style.so'),
    'lcd-capture.so': (['tools/build_lcd_capture.py'], 'outputs/firmware-runtime/lcd-capture.so'),
    'service-loader.so': (['tools/build_service_loader.py'], 'outputs/deployment/service-loader/service-loader.so'),
    'gallery-share.so': (['tools/build_gallery_share.py', '--hook-only'], 'outputs/quickshare/gallery/gallery-share.so'),
    'camera_firmware_mod.so': (['tools/build_camera_firmware_mod.py'], 'outputs/controls/camera_firmware_mod.so'),
}


def build_direct(name, source):
    OUT.mkdir(parents=True, exist_ok=True)
    target = OUT / name
    clang = shutil.which('clang')
    if clang:
        subprocess.run([
            clang, '--target=arm-linux-gnueabi', '-march=armv7-a', '-mfloat-abi=soft',
            '-std=gnu99', '-O2', '-Wall', '-Wextra', '-Werror', '-fPIC', '-ffreestanding',
            '-fno-builtin', '-fno-stack-protector', '-nostdlib', '-shared', '-fuse-ld=lld',
            '-Wl,-z,nocombreloc', source, '-o', str(target),
        ], cwd=PROJECT, check=True)
        return target
    wsl = shutil.which('wsl.exe') or r'C:\Windows\System32\wsl.exe'
    if not (shutil.which(wsl) or Path(wsl).is_file()):
        raise SystemExit('clang or wsl.exe is required to build ' + name)
    script = (
        'set -eu; cd ' + shlex.quote(wsl_path(PROJECT)) + '; '
        'tc=/opt/nx300m-toolchain/usr; export LD_LIBRARY_PATH="$tc/lib/x86_64-linux-gnu"; '
        '"$tc/bin/arm-linux-gnueabi-gcc" -B"$tc/lib/gcc-cross/arm-linux-gnueabi/14/" '
        '-std=gnu99 -O2 -Wall -Wextra -Werror -march=armv7-a -mfloat-abi=soft -fPIC '
        '-ffreestanding -fno-builtin -fno-stack-protector -nostdlib -shared '
        '-Wl,-z,nocombreloc ' + shlex.quote(source) + ' -o ' + shlex.quote(wsl_path(target))
    )
    subprocess.run([wsl, '-d', 'Debian', '-u', 'root', '-e', 'sh', '-c', script], check=True)
    return target


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('modules', nargs='*', help='module names as in ALL, default builds all nine')
    args = parser.parse_args()
    wanted = []
    for item in args.modules or ALL:
        name = item if item.endswith('.so') else item + '.so'
        if name not in ALL:
            parser.error('unknown module: ' + item)
        wanted.append(name)
    OUT.mkdir(parents=True, exist_ok=True)
    failed = []
    for name in wanted:
        print('=== building', name)
        try:
            if name in DIRECT:
                produced = build_direct(name, DIRECT[name])
            else:
                script_args, produced_rel = DELEGATE[name]
                subprocess.run([sys.executable, '-X', 'utf8', *script_args], cwd=PROJECT, check=True)
                produced = PROJECT / produced_rel
                if not produced.is_file():
                    raise RuntimeError('expected output missing: ' + produced_rel)
                shutil.copyfile(produced, OUT / name)
        except Exception as exc:
            failed.append((name, str(exc)))
            print('FAILED', name, exc)
        else:
            print('OK', OUT / name, (OUT / name).stat().st_size)
    if failed:
        print(f'{len(failed)} module(s) failed:')
        for name, err in failed:
            print(' -', name, ':', err[:300])
        return 1
    print(f'all {len(wanted)} module(s) built into outputs/hook-modules/')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
