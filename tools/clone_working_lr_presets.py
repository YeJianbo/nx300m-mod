"""Clone presets already recognized by Lightroom, changing only display metadata."""
from __future__ import annotations

import hashlib
import json
import re
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SETTINGS = Path(r'./local/developer\AppData\Roaming\Adobe\CameraRaw\Settings')
TARGET = SETTINGS / 'NX300M 相机收藏'
GROUP = 'NX300M 相机收藏'

MAP = {
    '青橙': '电影 青橙 [ColorReps模拟].xmp',
    '柯达 Ektachrome 100': '清透明快 [ColorReps模拟].xmp',
    '柯达 Portra 400': '柯达 Portra [ColorReps模拟].xmp',
    '秋色 Autumn': '宾得 九秋 Kyushu [模拟].xmp',
    '富士 400H': '富士负片.xmp',
    '柯达 5219': '柯达电影 [ColorReps模拟].xmp',
    '柯达 Ultramax 400': '柯达 Gold [ColorReps模拟].xmp',
    '红叶幻想': '宾得 九秋 Kyushu [模拟].xmp',
    '蓝调时刻': '蓝调时刻 [ColorReps模拟].xmp',
    '奥林巴斯 Chrome': '奥林巴斯 Chrome [ColorReps模拟].xmp',
    '奥林巴斯 柔和': '奥林巴斯 Muted [ColorReps模拟].xmp',
    '宾得 风雅': '宾得 风雅 Miyabi [模拟].xmp',
    '尼康 梦幻': '尼康 Warm [ColorReps模拟].xmp',
    '尼康 忧郁': '尼康 Warm [ColorReps模拟].xmp',
    '富士 Astia': '富士 ASTIA 柔和 [ColorReps模拟].xmp',
    '富士 CC': '富士 CC 经典正片 [ColorReps模拟].xmp',
    '富士 NC': '富士 NC／CN 经典负片 [ColorReps模拟].xmp',
    '富士 Eterna': '富士 ETERNA [ColorReps模拟].xmp',
    '富士 NN': '富士负片.xmp',
    '松下 City Film': '松下 L Classic Neo [ColorReps模拟].xmp',
    '松下 Clear-S': '松下 Cinelike D [ColorReps模拟].xmp',
    '松下 Color Harmony': '松下 L Classic Neo [ColorReps模拟].xmp',
    '松下 Smoky Color-S': '电影 哑光 [ColorReps模拟].xmp',
    '理光 GR 负片': '理光 GR II 鲜艳 [模拟].xmp',
    '理光 GR 正片': '理光 GR II 鲜艳 [模拟].xmp',
    '适马 粉蓝': '奥林巴斯 Chrome [ColorReps模拟].xmp',
    '索尼 FL3': '索尼 Clean [ColorReps模拟].xmp',
}


def find_exact(name: str) -> Path:
    matches = [p for p in SETTINGS.rglob('*.xmp') if p.name.casefold() == name.casefold()]
    if matches:
        return matches[0]
    contains = [p for p in SETTINGS.rglob('*.xmp') if name.stem.casefold() in p.stem.casefold()]
    if not contains:
        raise FileNotFoundError(name)
    return contains[0]


def metadata_replacement(text: str, name: str) -> str:
    uid = hashlib.md5(('camera-favorite-clone:' + name).encode()).hexdigest().upper()
    text = re.sub(r'crs:UUID="[^"]*"', f'crs:UUID="{uid}"', text, count=1)
    escaped_name = name.replace('&', '&amp;').replace('<', '&lt;').replace('>', '&gt;')
    escaped_group = GROUP.replace('&', '&amp;')
    text, n1 = re.subn(r'(<crs:Name\b[^>]*>.*?<rdf:li[^>]*>).*?(</rdf:li>)',
                      rf'\g<1>{escaped_name}\g<2>', text, count=1, flags=re.S)
    text, n2 = re.subn(r'(<crs:Group\b[^>]*>.*?<rdf:li[^>]*>).*?(</rdf:li>)',
                      rf'\g<1>{escaped_group}\g<2>', text, count=1, flags=re.S)
    if n1 != 1 or n2 != 1:
        raise ValueError('Name or Group node missing')
    return text


def main() -> None:
    rows = json.loads((ROOT / 'scratch/camera-favorites.json').read_text(encoding='utf-8'))
    TARGET.mkdir(parents=True, exist_ok=True)
    for path in TARGET.glob('*.xmp'):
        path.unlink()
    records = []
    for index, row in enumerate(rows, 1):
        source = find_exact(MAP[row['label']])
        display = f'{index:02d} {row["label"]}'
        output = TARGET / f'{display}.xmp'
        output.write_text(metadata_replacement(source.read_text(encoding='utf-8'), display),
                          encoding='utf-8', newline='\n')
        records.append({'source': str(source), 'output': str(output)})
    (ROOT / 'scratch/camera-favorite-clones.json').write_text(
        json.dumps(records, ensure_ascii=False, indent=2), encoding='utf-8')
    print('cloned', len(records), TARGET)


if __name__ == '__main__':
    main()
