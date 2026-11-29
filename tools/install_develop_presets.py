"""Copy generated Lightroom XMP looks into Lightroom Classic's Develop Presets tree."""
from __future__ import annotations

import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CAMERA_RAW = Path(r'./local/developer\AppData\Roaming\Adobe\CameraRaw\Settings')
DEVELOP = Path(r'./local/developer\AppData\Roaming\Adobe\Lightroom\Develop Presets')
GROUPS = [
    'NX300M Lumix Lab 可调版',
    'NX300M 补充包可调版',
]


def main() -> None:
    DEVELOP.mkdir(parents=True, exist_ok=True)
    copied = 0
    for group in GROUPS:
        source = CAMERA_RAW / group
        target = DEVELOP / group
        target.mkdir(parents=True, exist_ok=True)
        for item in source.glob('*.xmp'):
            shutil.copy2(item, target / item.name)
            copied += 1
    print('copied', copied)
    print('target', DEVELOP)


if __name__ == '__main__':
    main()
