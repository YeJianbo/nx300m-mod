"""Build the standalone interval/B-gate shutter helper (I01-I03).

Exclusive to this feature: builds mod/metol/interval_shutter.c as
outputs/metol/interval_shutter.arm (softfp, stock X11/Xtst, same model as
the nxui stanza in build_metol.py). With --mock it also builds the host
x86-64 mock binary (-DNX_INTERVAL_MOCK) used for off-camera simulation;
the mock never runs on the camera (architecture + NX_INTERVAL_MOCK gate).
"""
import argparse
import shlex
import subprocess
from pathlib import Path

from wsl_paths import wsl_path

PROJECT = Path(__file__).resolve().parents[1]
GUEST = "/opt/nx300m-lab/stock-1.15"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mock", action="store_true",
                        help="also build the host mock binary for simulation")
    args = parser.parse_args()
    project = wsl_path(PROJECT)
    lines = [
        "set -eu",
        f"cd {shlex.quote(project)}",
        "tc=/opt/nx300m-toolchain/usr",
        'export LD_LIBRARY_PATH="$tc/lib/x86_64-linux-gnu"',
        f"rf={shlex.quote(GUEST)}",
        "mkdir -p outputs/metol",
        '"$tc/bin/arm-linux-gnueabi-gcc" -B"$tc/lib/gcc-cross/arm-linux-gnueabi/14/"',
        ' -std=gnu99 -O2 -Wall -Wextra -Werror -Wno-unused-function -D_GNU_SOURCE',
        ' -include mod/metol/remote/compat.h -I"$tc/include" -Imod/metol/remote',
        ' -U_TIME_BITS -D_TIME_BITS=32 -U_FILE_OFFSET_BITS -D_FILE_OFFSET_BITS=32',
        ' -march=armv7-a -mtune=cortex-a9 -mfpu=vfpv3-d16 -mfloat-abi=softfp',
        ' -fno-pic -no-pie -fno-stack-protector',
        ' -nostdlib -nostartfiles -Wl,-e,_start',
        ' -Wl,--dynamic-linker=/lib/ld-linux.so.3',
        ' -Wl,--allow-shlib-undefined -Wl,-rpath-link,"$rf/usr/lib"',
        ' -Wl,-rpath-link,"$rf/lib"',
        ' mod/metol/interval_shutter.c mod/metol/remote/compat.c mod/metol/crt0_arm.S',
        ' "$rf/usr/lib/libX11.so.6" "$rf/usr/lib/libXtst.so.6"',
        ' "$rf/lib/libc-2.13.so" "$rf/lib/libm-2.13.so" "$rf/lib/librt.so.1" -lgcc',
        ' -o outputs/metol/interval_shutter.arm',
        '"$tc/bin/arm-linux-gnueabi-readelf" -V outputs/metol/interval_shutter.arm > outputs/metol/interval-shutter-versions.txt',
        '"$tc/bin/arm-linux-gnueabi-readelf" -d outputs/metol/interval_shutter.arm > outputs/metol/interval-shutter-needed.txt',
    ]
    if args.mock:
        lines.append(
            "gcc -std=gnu99 -O2 -Wall -Wextra -Werror -DNX_INTERVAL_MOCK "
            "mod/metol/interval_shutter.c "
            "-o outputs/metol/interval_shutter_mock.x86_64")
    setup = lines[:6]
    gcc_lines = lines[6:20]
    rest = lines[20:]
    script = "\n".join(setup) + "\n" + " \\\n".join(gcc_lines) + "\n" + "\n".join(rest) + "\n"
    subprocess.run(["wsl.exe", "-d", "Debian", "-u", "root", "-e", "sh", "-c", script],
                   check=True)
    print("interval_shutter.arm built"
          + (" + host mock" if args.mock else ""))


if __name__ == "__main__":
    main()
