"""Use OwenWhw/CUBE-to-XMP-compatible XMP serialization for camera favorites."""
from __future__ import annotations

import hashlib
import json
import shutil
import struct
import time
import zipfile
import zlib
from html import escape
from pathlib import Path

import numpy as np

from nx300m_lut_core import apply_lut, parse_lut_file

ROOT = Path(__file__).resolve().parents[1]
FAVORITES = ROOT / 'scratch/camera-favorites.json'
OUT = ROOT / 'outputs/looks/camera-favorites-official-xmp'
INSTALL = Path(r'./local/developer\AppData\Roaming\Adobe\CameraRaw\Settings\NX300M 相机收藏')
ENCODE = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-:+=^!/*?`'|()[]{}@%$#"


def sample_lut(lut, size=32):
    axis = np.linspace(0, 1, size, dtype=np.float32)
    r, g, b = np.meshgrid(axis, axis, axis, indexing='ij')
    points = np.stack((r, g, b), -1).reshape(size, size * size, 3)
    graded = apply_lut(points, lut)
    return np.clip(graded, 0, 1).reshape(size, size, size, 3)


def encode85(data: bytes) -> str:
    padded = data + b'\0\0\0'
    result = []
    remaining = len(data)
    for start in range(0, len(data), 4):
        value = struct.unpack('<I', padded[start:start + 4])[0]
        for digit in range(5):
            result.append(ENCODE[value % 85])
            value //= 85
            if digit > 0:
                remaining -= 1
                if remaining == 0:
                    break
    return ''.join(result)


def build_xmp(name, samples, group='NX300M 相机收藏'):
    size = samples.shape[0]
    block = bytearray(struct.pack('<4I', 1, 1, 3, size))
    nop = [(i * 0xFFFF + (size // 2)) // (size - 1) for i in range(size)]
    for r in range(size):
        for g in range(size):
            for b in range(size):
                values = np.rint(samples[r, g, b] * 65535).astype(int)
                block.extend(struct.pack('<HHH',
                    (int(values[0]) - nop[r]) & 0xFFFF,
                    (int(values[1]) - nop[g]) & 0xFFFF,
                    (int(values[2]) - nop[b]) & 0xFFFF))
    block.extend(struct.pack('<3I', 0, 1, 0))
    block.extend(struct.pack('<2d', 0.0, 2.0))
    digest = hashlib.md5(block).hexdigest()
    uid = hashlib.md5((digest + str(int(time.time()))).encode()).hexdigest().upper()
    payload = encode85(struct.pack('<I', len(block)) + zlib.compress(block))
    title = escape(name)
    return f'''<x:xmpmeta xmlns:x="adobe:ns:meta/" x:xmptk="Adobe XMP Core 7.0-c000 1.000000, 0000/00/00-00:00:00        ">
 <rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">
  <rdf:Description rdf:about=""
    xmlns:crs="http://ns.adobe.com/camera-raw-settings/1.0/"
   crs:PresetType="Look"
   crs:Cluster=""
   crs:UUID="{uid}"
   crs:SupportsAmount="True"
   crs:SupportsColor="True"
   crs:SupportsMonochrome="True"
   crs:SupportsHighDynamicRange="True"
   crs:SupportsNormalDynamicRange="True"
   crs:SupportsSceneReferred="True"
   crs:SupportsOutputReferred="True"
   crs:RequiresRGBTables="False"
   crs:CameraModelRestriction=""
   crs:Copyright=""
   crs:ContactInfo=""
   crs:Version="14.3"
   crs:ProcessVersion="11.0"
   crs:ConvertToGrayscale="False"
   crs:RGBTable="{digest}"
   crs:Table_{digest}="{payload}"
   crs:HasSettings="True">
   <crs:Name>
    <rdf:Alt>
     <rdf:li xml:lang="x-default">{title}</rdf:li>
    </rdf:Alt>
   </crs:Name>
   <crs:ShortName><rdf:Alt><rdf:li xml:lang="x-default"/></rdf:Alt></crs:ShortName>
   <crs:SortName><rdf:Alt><rdf:li xml:lang="x-default"/></rdf:Alt></crs:SortName>
   <crs:Group><rdf:Alt><rdf:li xml:lang="x-default">{escape(group)}</rdf:li></rdf:Alt></crs:Group>
   <crs:Description><rdf:Alt><rdf:li xml:lang="x-default"/></rdf:Alt></crs:Description>
  </rdf:Description>
 </rdf:RDF>
</x:xmpmeta>
'''


def main():
    rows = json.loads(FAVORITES.read_text(encoding='utf-8'))
    OUT.mkdir(parents=True, exist_ok=True)
    INSTALL.mkdir(parents=True, exist_ok=True)
    for old in INSTALL.glob('*.xmp'):
        old.unlink()
    for index, row in enumerate(rows, 1):
        lut = parse_lut_file(ROOT / 'looks' / row['id'] / 'source.cube').lut
        name = f'{index:02d} {row["label"]}'
        path = OUT / f'{name}.xmp'
        path.write_text(build_xmp(name, sample_lut(lut)), encoding='utf-8', newline='\n')
        shutil.copy2(path, INSTALL / path.name)
        print(index, name, flush=True)
    bundle = OUT / 'NX300M-Camera-Favorites-OfficialXMP.zip'
    with zipfile.ZipFile(bundle, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for path in OUT.glob('*.xmp'):
            archive.write(path, path.name)
    print('done', len(rows), bundle)


if __name__ == '__main__':
    main()
