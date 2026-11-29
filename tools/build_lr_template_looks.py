"""Build LR-compatible Look XMPs using a known working ColorReps file as template."""
from __future__ import annotations

import argparse
import hashlib
import html
import json
import re
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEMPLATE = Path(r'./local/developer\AppData\Roaming\Adobe\CameraRaw\Settings\通用风格左侧预设\富士 CC 经典正片 [ColorReps模拟].xmp')
CRS = '{http://ns.adobe.com/camera-raw-settings/1.0/}'
RDF = '{http://www.w3.org/1999/02/22-rdf-syntax-ns#}'


def table_parts(path: Path) -> tuple[str, str]:
    root = ET.parse(path).getroot()
    desc = next(root.iter(f'{RDF}Description'))
    table_id = desc.attrib[f'{CRS}RGBTable']
    payload = desc.attrib[f'{CRS}Table_{table_id}']
    return table_id, payload


def build(source: Path, destination: Path, name: str, group: str, description: str) -> None:
    template = TEMPLATE.read_text(encoding='utf-8')
    table_id, payload = table_parts(source)
    uuid = hashlib.md5(('template:' + source.as_posix()).encode()).hexdigest().upper()
    template = re.sub(r'crs:UUID="[A-F0-9]+"', f'crs:UUID="{uuid}"', template, count=1)
    template = re.sub(r'crs:RGBTable="[A-F0-9]+"', f'crs:RGBTable="{table_id}"', template, count=1)
    template = re.sub(r'crs:Table_[A-F0-9]+="[^"]*"',
                      f'crs:Table_{table_id}="{payload}"', template, count=1)
    for tag, value in [('Name', name), ('Group', group), ('Description', description)]:
        replacement = (f'<crs:{tag}><rdf:Alt><rdf:li xml:lang="x-default">'
                       f'{html.escape(value)}</rdf:li></rdf:Alt></crs:{tag}>')
        template, count = re.subn(rf'<crs:{tag}>.*?</crs:{tag}>', replacement,
                                  template, count=1, flags=re.S)
        if count != 1:
            raise ValueError(f'template missing {tag}')
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_text(template, encoding='utf-8', newline='\n')
    ET.parse(destination)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument('source', type=Path)
    parser.add_argument('destination', type=Path)
    parser.add_argument('--name', required=True)
    parser.add_argument('--group', required=True)
    parser.add_argument('--description', default='来自 NX300M LUT 库')
    args = parser.parse_args()
    build(args.source, args.destination, args.name, args.group, args.description)
    print(args.destination)


if __name__ == '__main__':
    main()
