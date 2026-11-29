"""Install the supplemental-pack Lightroom XMP looks into Camera Raw Settings."""
from __future__ import annotations

import shutil
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'outputs/looks/supplement-lightroom/NX300M 补充包可调版'
TARGET = Path(r'./local/developer\AppData\Roaming\Adobe\CameraRaw\Settings\NX300M 补充包可调版')


def main() -> None:
    TARGET.mkdir(parents=True, exist_ok=True)
    files = sorted(SOURCE.glob('*.xmp'))
    for source in files:
        shutil.copy2(source, TARGET / source.name)
    archive_path = ROOT / 'outputs/looks/supplement-lightroom/Lightroom-Import-NX300M-Supplement.zip'
    with zipfile.ZipFile(archive_path, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for source in files:
            archive.write(source, source.name)
    print('installed', len(files), TARGET)
    print('import_zip', archive_path)


if __name__ == '__main__':
    main()
