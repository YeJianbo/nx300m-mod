"""Build the stock-menu NXMOD preload against the stock 1.15 libc.

The result is a rootfs persistent hook, not an SD runtime asset.  It must be
rebuilt with the same compiler/libc pair used by the existing stock hooks so
the ELF dependencies match the camera's loader.
"""
import hashlib
import json
import subprocess
from pathlib import Path

from wsl_paths import wsl_path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'runtime/stock_menu_nxmod.c'
OUT = ROOT / 'outputs/controls/stock-menu-nxmod/stock_menu_nxmod.so'
REPORT = ROOT / 'outputs/controls/stock-menu-nxmod/build-report.json'


def main():
    command = ['wsl', '-d', 'Debian', '-e', 'bash', '-lc',
               f"cd {wsl_path(ROOT)} && sh tools/build_stock_menu_nxmod.sh"]
    subprocess.run(command, check=True)
    if not OUT.is_file():
        raise SystemExit('compiler did not publish stock_menu_nxmod.so')
    data = OUT.read_bytes()
    if data[:4] != b'\x7fELF' or data[18:20] != b'\x28\x00':
        raise SystemExit('output is not a 32-bit ARM ELF')
    REPORT.parent.mkdir(parents=True, exist_ok=True)
    REPORT.write_text(json.dumps({
        'source': SOURCE.relative_to(ROOT).as_posix(),
        'source_sha256': hashlib.sha256(SOURCE.read_bytes()).hexdigest(),
        'output': OUT.relative_to(ROOT).as_posix(),
        'output_sha256': hashlib.sha256(data).hexdigest(),
        'bytes': len(data),
        'toolchain': '/opt/nx300m-toolchain/usr/bin/arm-linux-gnueabi-gcc',
        'guest_libc': '/opt/nx300m-lab/stock-1.15/lib/libc-2.13.so',
        'scope': 'rootfs preload hook; no installation or device execution',
    }, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    print(f'Built {OUT} ({len(data)} bytes)')


if __name__ == '__main__':
    main()
