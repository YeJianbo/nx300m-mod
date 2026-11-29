"""Build Lightroom Classic Normal presets for every source LUT in looks/."""
from __future__ import annotations

import hashlib
import json
import shutil
import zipfile
from pathlib import Path

import numpy as np

from build_lumix_lightroom_profiles import _encode_table, _resample
from nx300m_lut_core import parse_lut_file

ROOT = Path(__file__).resolve().parents[1]
OUTPUT = ROOT / 'outputs/looks/lightroom-full-library'
INSTALL = Path(r'./local/developer\AppData\Roaming\Adobe\Lightroom\Develop Presets')
CRS = 'http://ns.adobe.com/camera-raw-settings/1.0/'


def xmp(name: str, group: str, description: str, payload_id: str, payload: str, uuid: str) -> str:
    return f'''<x:xmpmeta xmlns:x="adobe:ns:meta/">
 <rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">
  <rdf:Description rdf:about="" xmlns:crs="{CRS}"
   crs:PresetType="Normal" crs:UUID="{uuid}"
   crs:SupportsAmount2="True" crs:SupportsAmount="True"
   crs:SupportsColor="True" crs:SupportsMonochrome="False"
   crs:SupportsHighDynamicRange="True" crs:SupportsNormalDynamicRange="True"
   crs:SupportsSceneReferred="True" crs:SupportsOutputReferred="True"
   crs:RequiresRGBTables="False" crs:ShowInPresets="True"
   crs:CameraModelRestriction="" crs:Version="18.0" crs:ProcessVersion="15.4"
   crs:RGBTable="{payload_id}" crs:Table_{payload_id}="{payload}" crs:HasSettings="True">
   <crs:Name><rdf:Alt><rdf:li xml:lang="x-default">{name}</rdf:li></rdf:Alt></crs:Name>
   <crs:Group><rdf:Alt><rdf:li xml:lang="x-default">{group}</rdf:li></rdf:Alt></crs:Group>
   <crs:Description><rdf:Alt><rdf:li xml:lang="x-default">{description}</rdf:li></rdf:Alt></crs:Description>
  </rdf:Description>
 </rdf:RDF>
</x:xmpmeta>
'''


def main() -> None:
    catalog = json.loads((ROOT / 'lut-library/catalog.json').read_text(encoding='utf-8'))
    entries = catalog['entries']
    OUTPUT.mkdir(parents=True, exist_ok=True)
    generated = 0
    skipped = []
    manifest = []
    for index, entry in enumerate(entries, 1):
        look_dir = ROOT / 'looks' / entry['id']
        cube = look_dir / 'source.cube'
        meta_path = look_dir / 'look.json'
        if not cube.exists() or not meta_path.exists():
            skipped.append({'id': entry['id'], 'reason': 'missing source'})
            continue
        meta = json.loads(meta_path.read_text(encoding='utf-8'))
        label = entry.get('label') or meta.get('label') or entry['id']
        group = 'NX300M 全量库 / ' + (entry.get('group') or '其他')
        table = _resample(parse_lut_file(cube).lut, 32)
        payload_id, payload, _ = _encode_table(table)
        uuid = hashlib.md5(('full:' + entry['id']).encode('utf-8')).hexdigest().upper()
        name = f"{index:03d} {label}"
        filename = f'{name}.xmp'
        path = OUTPUT / filename
        description = meta.get('description') or f"机内 LUT：{label}"
        path.write_text(xmp(name, group, description, payload_id, payload, uuid),
                        encoding='utf-8', newline='\n')
        manifest.append({'id': entry['id'], 'name': name, 'group': group,
                         'file': filename, 'source': str(cube.relative_to(ROOT)),
                         'sha256': hashlib.sha256(path.read_bytes()).hexdigest()})
        generated += 1
    (OUTPUT / 'manifest.json').write_text(json.dumps({
        'schema': 1, 'count': generated, 'preset_type': 'Normal',
        'grid': 32, 'entries': manifest, 'skipped': skipped,
    }, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
    bundle = OUTPUT / 'NX300M-Full-Lightroom-Presets.zip'
    with zipfile.ZipFile(bundle, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for item in OUTPUT.glob('*.xmp'):
            archive.write(item, item.name)
        archive.write(OUTPUT / 'manifest.json', 'manifest.json')
    print('generated', generated, 'skipped', len(skipped), 'bundle', bundle)


if __name__ == '__main__':
    main()
