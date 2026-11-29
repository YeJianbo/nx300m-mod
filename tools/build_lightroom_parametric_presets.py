"""Generate Lightroom Classic Normal presets from the full LUT library.

Each 3D LUT is approximated with Lightroom-native controls: a tonal curve,
WB balance, HSL shifts, saturation and color grading. This keeps the presets
stable in Lightroom 15.0 while remaining adjustable.
"""
from __future__ import annotations

import colorsys
import hashlib
import json
import shutil
import zipfile
from pathlib import Path

import numpy as np

from nx300m_lut_core import apply_lut, parse_lut_file

ROOT = Path(__file__).resolve().parents[1]
OUTPUT = ROOT / 'outputs/looks/lightroom-parametric'
INSTALL = Path(r'./local/developer\AppData\Roaming\Adobe\Lightroom\Develop Presets\NX300M 全量可调版')


def signed(value: float) -> str:
    return f'{value:+.2f}'


def characterize(lut) -> dict:
    axis = np.linspace(0, 1, 17, dtype=np.float32)
    r, g, b = np.meshgrid(axis, axis, axis, indexing='ij')
    points_image = np.stack((r, g, b), -1).reshape(17 * 17, 17, 3)
    points = points_image.reshape(-1, 3)
    out = np.clip(apply_lut(points_image, lut).reshape(-1, 3), 0, 1)
    inp = points
    base = np.clip(0.2126 * inp[:, 0] + 0.7152 * inp[:, 1] + 0.0722 * inp[:, 2], 0, 1)
    target = np.clip(0.2126 * out[:, 0] + 0.7152 * out[:, 1] + 0.0722 * out[:, 2], 0, 1)
    bins = np.linspace(0, 1, 9)
    curve = []
    for left, right in zip(bins[:-1], bins[1:]):
        mask = (base >= left) & (base <= right)
        curve.append(float(np.median(target[mask])) if mask.any() else float((left + right) / 2))
    rng = np.random.default_rng(7)
    sample = rng.random((50000, 3), dtype=np.float32)
    transformed = np.clip(apply_lut(sample.reshape(100, 500, 3), lut).reshape(-1, 3), 0, 1)
    mean = transformed.mean(axis=0)
    mean_gray = float(mean.mean())
    wb = (mean - mean_gray) * 100
    sat_in = np.mean(0.299 * sample[:, 0] + 0.587 * sample[:, 1] + 0.114 * sample[:, 2])
    sat_out = np.mean(0.299 * transformed[:, 0] + 0.587 * transformed[:, 1] + 0.114 * transformed[:, 2])
    sat_ratio = sat_out / max(sat_in, 0.05)
    hsl = np.zeros((8, 3), dtype=np.float32)
    for rgb, rgb_out in zip(sample[:20000], transformed[:20000]):
        hue, _, _ = colorsys.rgb_to_hsv(*map(float, rgb))
        hue_out, _, _ = colorsys.rgb_to_hsv(*map(float, rgb_out))
        delta = ((hue_out - hue + 0.5) % 1.0) - 0.5
        index = int(hue * 8) % 8
        hsl[index, 0] += delta * 180 / np.pi
        hsl[index, 1] += (rgb_out.max() - rgb.max()) * 100
    hsl /= np.maximum(np.bincount((sample[:20000, 0] * 8).astype(int), minlength=8), 1)[:, None]
    shadow = transformed[sample.max(axis=1) < 0.35].mean(axis=0)
    highlight = transformed[sample.min(axis=1) > 0.65].mean(axis=0)
    return {
        'curve': curve,
        'wb': wb,
        'saturation': (sat_ratio - 1) * 30,
        'hsl': hsl,
        'shadow': (shadow - mean) * 80,
        'highlight': (highlight - mean) * 80,
    }


def build_xmp(name: str, group: str, description: str, params: dict, uid: str) -> str:
    curve = params['curve']
    tonal = ''.join(f'<rdf:li>{int(round(x * 255))}, {int(round(y * 255))}</rdf:li>\n' for x, y in zip(np.linspace(0, 1, 9), curve))
    hsl = params['hsl']
    hue = ' '.join(f'crs:HueAdjustment{color}="{signed(float(hsl[i,0]))}"' for i, color in enumerate(['Red','Orange','Yellow','Green','Aqua','Blue','Purple','Magenta']))
    vib = ' '.join(f'crs:VibranceAdjustment{color}="{signed(float(hsl[i,1]))}"' for i, color in enumerate(['Red','Orange','Yellow','Green','Aqua','Blue','Purple','Magenta']))
    red, green, blue = params['wb']
    sr, sg, sb = params['shadow']
    hr, hg, hb = params['highlight']
    return f'''<x:xmpmeta xmlns:x="adobe:ns:meta/">
 <rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">
  <rdf:Description rdf:about="" xmlns:crs="http://ns.adobe.com/camera-raw-settings/1.0/"
   crs:PresetType="Normal" crs:UUID="{uid}"
   crs:SupportsAmount2="True" crs:SupportsAmount="True"
   crs:SupportsColor="True" crs:SupportsMonochrome="False"
   crs:SupportsHighDynamicRange="True" crs:SupportsNormalDynamicRange="True"
   crs:SupportsSceneReferred="True" crs:SupportsOutputReferred="True"
   crs:ShowInPresets="True" crs:Version="18.0" crs:ProcessVersion="15.4"
   crs:Saturation="{signed(float(params['saturation']))}"
   crs:IncrementalTemperature="{signed(float(red * 20))}"
   crs:IncrementalTint="{signed(float((green - blue) * 20))}"
   crs:ColorGradeShadowHue="{int((float(red - green) + 1) * 180) % 360}"
   crs:ColorGradeShadowSat="{max(0, int(np.linalg.norm(params['shadow']) * 15))}"
   crs:ColorGradeHighlightHue="{int((float(hr - hb) + 1) * 180) % 360}"
   crs:ColorGradeHighlightSat="{max(0, int(np.linalg.norm(params['highlight']) * 15))}"
   {hue} {vib}
   crs:ToneCurveName2012="Custom" crs:HasSettings="True">
   <crs:Name><rdf:Alt><rdf:li xml:lang="x-default">{name}</rdf:li></rdf:Alt></crs:Name>
   <crs:Group><rdf:Alt><rdf:li xml:lang="x-default">{group}</rdf:li></rdf:Alt></crs:Group>
   <crs:Description><rdf:Alt><rdf:li xml:lang="x-default">{description}</rdf:li></rdf:Alt></crs:Description>
   <crs:ToneCurvePV2012><rdf:Seq>{tonal}</rdf:Seq></crs:ToneCurvePV2012>
  </rdf:Description>
 </rdf:RDF>
</x:xmpmeta>
'''


def main() -> None:
    catalog = json.loads((ROOT / 'lut-library/catalog.json').read_text(encoding='utf-8'))
    OUTPUT.mkdir(parents=True, exist_ok=True)
    INSTALL.mkdir(parents=True, exist_ok=True)
    records = []
    for index, entry in enumerate(catalog['entries'], 1):
        cube = ROOT / 'looks' / entry['id'] / 'source.cube'
        meta_path = ROOT / 'looks' / entry['id'] / 'look.json'
        if not cube.exists() or not meta_path.exists():
            continue
        meta = json.loads(meta_path.read_text(encoding='utf-8'))
        label = entry.get('label') or meta.get('label') or entry['id']
        group = 'NX300M 全量可调版 / ' + (entry.get('group') or '其他')
        params = characterize(parse_lut_file(cube).lut)
        uid = hashlib.md5(entry['id'].encode()).hexdigest().upper()
        name = f'{index:03d} {label}'
        xml = build_xmp(name, group, meta.get('description') or entry['id'], params, uid)
        path = OUTPUT / f'{name}.xmp'
        path.write_text(xml, encoding='utf-8', newline='\n')
        shutil.copy2(path, INSTALL / path.name)
        records.append({'id': entry['id'], 'name': name, 'group': group})
        if index % 20 == 0:
            print('generated', index, flush=True)
    (OUTPUT / 'manifest.json').write_text(json.dumps(records, ensure_ascii=False, indent=2), encoding='utf-8')
    bundle = OUTPUT / 'NX300M-Full-Parametric-Lightroom.zip'
    with zipfile.ZipFile(bundle, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for path in OUTPUT.glob('*.xmp'):
            archive.write(path, path.name)
    print('done', len(records), bundle)


if __name__ == '__main__':
    main()
