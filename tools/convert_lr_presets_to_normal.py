"""Generate Normal Lightroom Classic presets from Look XMP files.

Lightroom Classic displays PresetType="Normal" profiles under the left-side
Presets panel. LUT payloads are retained verbatim so the RGB mapping is unchanged.
"""
from __future__ import annotations

import argparse
import hashlib
import re
import shutil
import xml.etree.ElementTree as ET
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CAMERA_RAW = Path(r'./local/developer\AppData\Roaming\Adobe\CameraRaw\Settings')
TARGET = Path(r'./local/developer\AppData\Roaming\Adobe\Lightroom\Develop Presets')
CRS = '{http://ns.adobe.com/camera-raw-settings/1.0/}'
RDF = '{http://www.w3.org/1999/02/22-rdf-syntax-ns#}'


def text_of(root: ET.Element, name: str) -> str:
    found = root.find(f'.//{CRS}{name}//{RDF}li')
    return found.text or '' if found is not None else ''


def convert(source: Path, destination: Path) -> bool:
    raw = source.read_text(encoding='utf-8')
    if 'crs:PresetType="Normal"' in raw:
        shutil.copy2(source, destination)
        return False
    root = ET.fromstring(raw)
    description = next(root.iter(f'{RDF}Description'))
    name = text_of(root, 'Name')
    group = text_of(root, 'Group')
    desc = text_of(root, 'Description')
    table_id = description.attrib.get(f'{CRS}RGBTable')
    if not table_id:
        return False
    payload = description.attrib.get(f'{CRS}Table_{table_id}')
    if not payload:
        return False
    uuid = hashlib.md5(('normal:' + table_id).encode('ascii')).hexdigest().upper()
    xml = f'''<x:xmpmeta xmlns:x="adobe:ns:meta/">
 <rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">
  <rdf:Description rdf:about="" xmlns:crs="http://ns.adobe.com/camera-raw-settings/1.0/"
   crs:PresetType="Normal" crs:UUID="{uuid}"
   crs:SupportsAmount2="True" crs:SupportsAmount="True"
   crs:SupportsColor="True" crs:SupportsMonochrome="False"
   crs:SupportsHighDynamicRange="True" crs:SupportsNormalDynamicRange="True"
   crs:SupportsSceneReferred="True" crs:SupportsOutputReferred="True"
   crs:RequiresRGBTables="False" crs:ShowInPresets="True"
   crs:CameraModelRestriction="" crs:Version="18.0" crs:ProcessVersion="15.4"
   crs:RGBTable="{table_id}" crs:Table_{table_id}="{payload}" crs:HasSettings="True">
   <crs:Name><rdf:Alt><rdf:li xml:lang="x-default">{name}</rdf:li></rdf:Alt></crs:Name>
   <crs:Group><rdf:Alt><rdf:li xml:lang="x-default">{group}</rdf:li></rdf:Alt></crs:Group>
   <crs:Description><rdf:Alt><rdf:li xml:lang="x-default">{desc}</rdf:li></rdf:Alt></crs:Description>
  </rdf:Description>
 </rdf:RDF>
</x:xmpmeta>
'''
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_text(xml, encoding='utf-8', newline='\n')
    return True


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument('--source', type=Path, default=CAMERA_RAW / 'NX300M 补充包可调版')
    parser.add_argument('--output', type=Path, default=TARGET / 'NX300M 全量预设')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    files = sorted(args.source.glob('*.xmp'))
    converted = 0
    for source in files:
        converted += convert(source, args.output / source.name)
    zip_path = ROOT / 'outputs/looks/lightroom-normal-presets.zip'
    zip_path.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(zip_path, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for item in sorted(args.output.glob('*.xmp')):
            archive.write(item, item.name)
    print('sources', len(files), 'converted', converted, 'installed', args.output)
    print('zip', zip_path)


if __name__ == '__main__':
    main()
