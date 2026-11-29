"""Build Lightroom preset files for the camera's favorite LUT set."""
from __future__ import annotations

import hashlib
import json
import zipfile
from pathlib import Path

from build_lumix_lightroom_profiles import _encode_table, _resample, _xmp
from nx300m_lut_core import parse_lut_file

ROOT = Path(__file__).resolve().parents[1]
FAVORITES = ROOT / 'scratch/camera-favorites.json'
OUT = ROOT / 'outputs/looks/camera-favorites-lightroom'
INSTALL = Path(r'./local/developer\AppData\Roaming\Adobe\CameraRaw\Settings\NX300M 相机收藏')
GROUP = 'NX300M 相机收藏'


def main() -> None:
    rows = json.loads(FAVORITES.read_text(encoding='utf-8'))
    OUT.mkdir(parents=True, exist_ok=True)
    INSTALL.mkdir(parents=True, exist_ok=True)
    records = []
    for index, row in enumerate(rows, 1):
        look_id = row['id']
        cube = ROOT / 'looks' / look_id / 'source.cube'
        if not cube.exists():
            raise FileNotFoundError(cube)
        lut = parse_lut_file(cube).lut
        table = _resample(lut, 32)
        fingerprint, payload, raw_size = _encode_table(table)
        name = f'{index:02d} {row["label"]}'
        path = OUT / f'{name}.xmp'
        path.write_text(_xmp(name, f'机内收藏 LUT：{row["label"]}',
                             fingerprint, payload, group_name=GROUP),
                        encoding='utf-8', newline='\n')
        (INSTALL / path.name).write_bytes(path.read_bytes())
        records.append({'id': look_id, 'name': name, 'file': path.name,
                        'sha256': hashlib.sha256(path.read_bytes()).hexdigest()})
    (OUT / 'manifest.json').write_text(json.dumps(records, ensure_ascii=False, indent=2),
                                       encoding='utf-8')
    bundle = OUT / 'NX300M-Camera-Favorites-Lightroom.zip'
    with zipfile.ZipFile(bundle, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for path in OUT.glob('*.xmp'):
            archive.write(path, path.name)
        archive.write(OUT / 'manifest.json', 'manifest.json')
    print('built', len(records), bundle)


if __name__ == '__main__':
    main()
