"""Build Lightroom presets with a Normal wrapper containing an embedded RGB Look."""
from __future__ import annotations

import hashlib
import html
import json
import re
import shutil
import xml.etree.ElementTree as ET
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'outputs/looks/supplement-lightroom/NX300M 补充包可调版'
FULL = ROOT / 'outputs/looks/lightroom-full-library'
OUTPUT = ROOT / 'outputs/looks/lightroom-nested'
INSTALL = Path(r'./local/developer\AppData\Roaming\Adobe\CameraRaw\Settings\NX300M 全量可调版')
RDF = '{http://www.w3.org/1999/02/22-rdf-syntax-ns#}'
CRS = '{http://ns.adobe.com/camera-raw-settings/1.0/}'


def read_payload(path: Path) -> tuple[str, str]:
    root = ET.parse(path).getroot()
    desc = next(root.iter(f'{RDF}Description'))
    table_id = desc.attrib[f'{CRS}RGBTable']
    payload = desc.attrib[f'{CRS}Table_{table_id}']
    return table_id, payload


def build(name: str, group: str, description: str, payload_id: str, payload: str) -> str:
    outer_uuid = hashlib.md5(('outer:' + name).encode()).hexdigest().upper()
    look_uuid = hashlib.md5(('look:' + name + payload_id).encode()).hexdigest().upper()
    return f'''<x:xmpmeta xmlns:x="adobe:ns:meta/">
 <rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">
 <rdf:Description rdf:about="" xmlns:crs="http://ns.adobe.com/camera-raw-settings/1.0/"
 crs:PresetType="Normal" crs:UUID="{outer_uuid}" crs:ShowInPresets="True"
 crs:SupportsAmount="False" crs:SupportsColor="True" crs:SupportsMonochrome="True"
 crs:SupportsNormalDynamicRange="True" crs:SupportsHighDynamicRange="False"
 crs:SupportsSceneReferred="True" crs:SupportsOutputReferred="True"
 crs:CameraModelRestriction="" crs:Version="18.0" crs:HasSettings="True">
 <crs:Name><rdf:Alt><rdf:li xml:lang="x-default">{html.escape(name)}</rdf:li></rdf:Alt></crs:Name>
 <crs:Group><rdf:Alt><rdf:li xml:lang="x-default">{html.escape(group)}</rdf:li></rdf:Alt></crs:Group>
 <crs:Description><rdf:Alt><rdf:li xml:lang="x-default">{html.escape(description)}</rdf:li></rdf:Alt></crs:Description>
 <crs:Look><rdf:Description crs:Name="{html.escape(name)}" crs:UUID="{look_uuid}"
 crs:Amount="1" crs:SupportsAmount="true" crs:SupportsMonochrome="false"
 crs:SupportsOutputReferred="true" crs:Stubbed="true"
 crs:RGBTable="{payload_id}" crs:Table_{payload_id}="{payload}">
 <crs:Group><rdf:Alt><rdf:li xml:lang="x-default">{html.escape(group)}</rdf:li></rdf:Alt></crs:Group>
 </rdf:Description></crs:Look>
 </rdf:Description></rdf:RDF></x:xmpmeta>
'''


def main() -> None:
    OUTPUT.mkdir(parents=True, exist_ok=True)
    INSTALL.mkdir(parents=True, exist_ok=True)
    catalog = json.loads((ROOT / 'lut-library/catalog.json').read_text(encoding='utf-8'))
    records = []
    for index, entry in enumerate(catalog['entries'], 1):
        look_id = entry['id']
        candidate = FULL / f'{index:03d} {entry["label"]}.xmp'
        if not candidate.exists():
            candidates = list(FULL.glob(f'{index:03d} *.xmp'))
            if not candidates:
                continue
            candidate = candidates[0]
        payload_id, payload = read_payload(candidate)
        label = candidate.stem.split(' ', 1)[1] if ' ' in candidate.stem else candidate.stem
        group = 'NX300M 全量可调版 / ' + (entry.get('group') or '其他')
        name = f'{index:03d} {label}'
        xml = build(name, group, entry.get('description') or look_id, payload_id, payload)
        path = OUTPUT / f'{name}.xmp'
        path.write_text(xml, encoding='utf-8', newline='\n')
        ET.parse(path)
        shutil.copy2(path, INSTALL / path.name)
        records.append({'id': look_id, 'name': name, 'group': group})
        if index % 20 == 0:
            print('built', index, flush=True)
    bundle = OUTPUT / 'NX300M-Full-Nested-Lightroom.zip'
    with zipfile.ZipFile(bundle, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for path in OUTPUT.glob('*.xmp'):
            archive.write(path, path.name)
    (OUTPUT / 'manifest.json').write_text(json.dumps(records, ensure_ascii=False, indent=2), encoding='utf-8')
    print('done', len(records), bundle)


if __name__ == '__main__':
    main()
