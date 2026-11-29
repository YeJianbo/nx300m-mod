"""Build stable Normal presets for the camera's 27 favorites."""
from __future__ import annotations

import hashlib
import html
import json
import shutil
from pathlib import Path

import numpy as np

from nx300m_lut_core import apply_lut, parse_lut_file

ROOT = Path(__file__).resolve().parents[1]
FAVORITES = ROOT / 'scratch/camera-favorites.json'
OUT = ROOT / 'outputs/looks/camera-favorites-param'
INSTALL = Path(r'./local/developer\AppData\Roaming\Adobe\CameraRaw\Settings\NX300M 相机收藏')
GROUP = 'NX300M 相机收藏'


def fit(lut):
    points = np.stack(np.meshgrid(
        np.linspace(0, 1, 9, dtype=np.float32),
        np.linspace(0, 1, 9, dtype=np.float32),
        np.linspace(0, 1, 9, dtype=np.float32), indexing='ij'), -1)
    out = np.clip(apply_lut(points.reshape(81, 9, 3), lut).reshape(9, 9, 9, 3), 0, 1)
    base = (0.2126 * points[..., 0] + 0.7152 * points[..., 1] + 0.0722 * points[..., 2]).reshape(-1)
    value = (0.2126 * out[..., 0] + 0.7152 * out[..., 1] + 0.0722 * out[..., 2]).reshape(-1)
    curve = []
    for left, right in zip(np.linspace(0, 1, 9)[:-1], np.linspace(0, 1, 9)[1:]):
        mask = (base >= left) & (base <= right)
        curve.append(float(np.median(value[mask])))
    mean = out.reshape(-1, 3).mean(axis=0)
    gray = float(mean.mean())
    vibrance = float((np.std(out.reshape(-1, 3)) / max(np.std(points.reshape(-1, 3)), 1e-6) - 1) * 20)
    return curve, mean - gray, vibrance


def build(name, curve, wb, vibrance):
    uid = hashlib.md5(('camera-favorite:' + name).encode()).hexdigest().upper()
    points = ''.join(f'<rdf:li>{i*255//8}, {int(round(max(0,min(1,y))*255))}</rdf:li>' for i, y in enumerate(curve))
    r, g, b = [float(x) * 35 for x in wb]
    return f'''<x:xmpmeta xmlns:x="adobe:ns:meta/">
 <rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">
  <rdf:Description rdf:about="" xmlns:crs="http://ns.adobe.com/camera-raw-settings/1.0/"
   crs:PresetType="Normal" crs:UUID="{uid}" crs:ShowInPresets="True"
   crs:SupportsAmount2="True" crs:SupportsAmount="True" crs:SupportsColor="True"
   crs:SupportsMonochrome="False" crs:SupportsHighDynamicRange="True"
   crs:SupportsNormalDynamicRange="True" crs:SupportsSceneReferred="True"
   crs:SupportsOutputReferred="True" crs:RequiresRGBTables="False"
   crs:CameraModelRestriction="" crs:Version="18.0" crs:ProcessVersion="15.4"
   crs:IncrementalTemperature="{r:+.1f}" crs:IncrementalTint="{(g-b):+.1f}"
   crs:Vibrance="{vibrance:+.1f}" crs:HasSettings="True">
   <crs:Name><rdf:Alt><rdf:li xml:lang="x-default">{html.escape(name)}</rdf:li></rdf:Alt></crs:Name>
   <crs:Group><rdf:Alt><rdf:li xml:lang="x-default">{GROUP}</rdf:li></rdf:Alt></crs:Group>
   <crs:ToneCurvePV2012><rdf:Seq>{points}</rdf:Seq></crs:ToneCurvePV2012>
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
        curve, wb, vib = fit(lut)
        name = f'{index:02d} {row["label"]}'
        path = OUT / f'{name}.xmp'
        path.write_text(build(name, curve, wb, vib), encoding='utf-8', newline='\n')
        shutil.copy2(path, INSTALL / path.name)
    print('built', len(rows))


if __name__ == '__main__':
    main()
