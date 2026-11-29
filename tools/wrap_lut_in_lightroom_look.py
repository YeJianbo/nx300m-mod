"""Wrap converted CUBE LUT tables in a Lightroom-recognized Look preset shell."""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import uuid
import zipfile
import zlib
from html import escape
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
FAVORITES = ROOT / "scratch/camera-favorites.json"
OFFICIAL = ROOT / "outputs/looks/camera-favorites-official-xmp"
OUT = ROOT / "outputs/looks/camera-favorites-lightroom-v2"
INSTALL = Path(r"./local/developer\AppData\Roaming\Adobe\CameraRaw\Settings\NX300M 相机收藏")
TEMPLATE = Path(
    r"./local/developer\AppData\Roaming\Adobe\CameraRaw\Settings"
    r"\通用相机与胶片风格\富士 CC 经典正片 [ColorReps模拟].xmp"
)
ALPHABET = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-:+=^!/*?`'|()[]{}@%$#"
GROUP = "NX300M 相机收藏"


def decode85(payload: str) -> bytes:
    values = {char: index for index, char in enumerate(ALPHABET)}
    output = bytearray()
    for offset in range(0, len(payload), 5):
        chunk = payload[offset : offset + 5]
        value = 0
        for position, char in enumerate(chunk):
            value += values[char] * (85**position)
        output.extend(value.to_bytes(4, "little"))
    if not output:
        raise ValueError("empty RGB table")
    length = struct.unpack_from("<I", output)[0]
    return zlib.decompress(bytes(output[4:])), length


def read_table(xmp: str) -> tuple[str, str, bytes]:
    digest_match = re.search(r'crs:RGBTable="([^"]+)"', xmp)
    if not digest_match:
        raise ValueError("missing crs:RGBTable")
    digest = digest_match.group(1)
    payload_match = re.search(
        rf'crs:Table_{re.escape(digest)}="([^"]*)"', xmp, re.DOTALL
    )
    if not payload_match:
        raise ValueError(f"missing table payload for {digest}")
    payload = payload_match.group(1)
    block, declared_length = decode85(payload)
    if len(block) != declared_length:
        raise ValueError(f"decoded {len(block)} bytes, expected {declared_length}")
    if hashlib.md5(block).hexdigest().lower() != digest.lower():
        raise ValueError("RGB table digest does not match payload")
    return digest, payload, block


def require_one(pattern: str, text: str, what: str) -> re.Match[str]:
    matches = list(re.finditer(pattern, text, re.DOTALL))
    if len(matches) != 1:
        raise ValueError(f"expected one {what}, found {len(matches)}")
    return matches[0]


def wrap(template: str, source: str, name: str) -> str:
    old_digest, old_payload, _ = read_table(template)
    digest, payload, block = read_table(source)
    if len(block) < 24 or struct.unpack_from("<4I", block)[3] != 32:
        raise ValueError("RGB table is not a 32^3 LUT")

    result = template
    result = result.replace(f'crs:RGBTable="{old_digest}"', f'crs:RGBTable="{digest}"')
    result = result.replace(
        f'crs:Table_{old_digest}="{old_payload}"',
        f'crs:Table_{digest}="{payload}"',
    )
    result = re.sub(
        r'crs:UUID="[0-9A-Fa-f]+"',
        f'crs:UUID="{uuid.uuid4().hex.upper()}"',
        result,
        count=1,
    )
    result = re.sub(
        r'<crs:Name><rdf:Alt><rdf:li xml:lang="x-default">.*?</rdf:li></rdf:Alt></crs:Name>',
        '<crs:Name><rdf:Alt><rdf:li xml:lang="x-default">'
        + escape(name)
        + '</rdf:li></rdf:Alt></crs:Name>',
        result,
        count=1,
        flags=re.DOTALL,
    )
    result = re.sub(
        r'<crs:Group><rdf:Alt><rdf:li xml:lang="x-default">.*?</rdf:li></rdf:Alt></crs:Group>',
        '<crs:Group><rdf:Alt><rdf:li xml:lang="x-default">'
        + escape(GROUP)
        + '</rdf:li></rdf:Alt></crs:Group>',
        result,
        count=1,
        flags=re.DOTALL,
    )
    result = re.sub(
        r'<crs:Description><rdf:Alt><rdf:li xml:lang="x-default">.*?</rdf:li></rdf:Alt></crs:Description>',
        '<crs:Description><rdf:Alt><rdf:li xml:lang="x-default">'
        + "NX300M 相机收藏 LUT；32³ RGB 表，强度可调。"
        + '</rdf:li></rdf:Alt></crs:Description>',
        result,
        count=1,
        flags=re.DOTALL,
    )

    require_one(rf'crs:RGBTable="{re.escape(digest)}"', result, "new RGB digest")
    require_one(rf'crs:Table_{re.escape(digest)}="[^"]*"', result, "new RGB payload")
    require_one(rf'<crs:Name>.*?{re.escape(escape(name))}.*?</crs:Name>', result, "new name")
    read_table(result)
    return result


def build_wrapper(name: str, look_uuid: str) -> str:
    outer_uuid = uuid.uuid5(uuid.NAMESPACE_URL, "nx300m-camera-favorite:" + name).hex.upper()
    escaped_name = escape(name)
    escaped_group = escape(GROUP)
    return f'''<x:xmpmeta xmlns:x="adobe:ns:meta/">
 <rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">
 <rdf:Description rdf:about="" xmlns:crs="http://ns.adobe.com/camera-raw-settings/1.0/"
 crs:PresetType="Normal" crs:UUID="{outer_uuid}" crs:ShowInPresets="True"
 crs:SupportsAmount="True" crs:SupportsColor="True" crs:SupportsMonochrome="False"
 crs:SupportsNormalDynamicRange="True" crs:SupportsHighDynamicRange="False"
 crs:SupportsSceneReferred="True" crs:SupportsOutputReferred="True"
 crs:CameraModelRestriction="" crs:Version="18.0" crs:HasSettings="True">
 <crs:Name><rdf:Alt><rdf:li xml:lang="x-default">{escaped_name}</rdf:li></rdf:Alt></crs:Name>
 <crs:Group><rdf:Alt><rdf:li xml:lang="x-default">{escaped_group}</rdf:li></rdf:Alt></crs:Group>
 <crs:Description><rdf:Alt><rdf:li xml:lang="x-default">NX300M 相机收藏 LUT；32³ RGB 表，强度可调。</rdf:li></rdf:Alt></crs:Description>
 <crs:Look><rdf:Description crs:Name="{escaped_name}" crs:UUID="{look_uuid}"
 crs:Amount="1" crs:SupportsAmount="true" crs:SupportsMonochrome="false"
 crs:SupportsOutputReferred="true" crs:Stubbed="true">
 <crs:Group><rdf:Alt><rdf:li xml:lang="x-default">{escaped_group}</rdf:li></rdf:Alt></crs:Group>
 </rdf:Description></crs:Look>
 </rdf:Description></rdf:RDF></x:xmpmeta>
'''


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--single", action="store_true", help="install only the 00 TEST preset")
    args = parser.parse_args()

    rows = json.loads(FAVORITES.read_text(encoding="utf-8"))
    template = TEMPLATE.read_text(encoding="utf-8")
    OUT.mkdir(parents=True, exist_ok=True)
    INSTALL.mkdir(parents=True, exist_ok=True)

    for old in INSTALL.glob("*.xmp"):
        old.unlink()

    outputs: list[Path] = []
    selected = rows[:1] if args.single else rows
    for index, row in enumerate(selected, 1):
        name = ("00 TEST " if args.single else f"{index:02d} ") + row["label"]
        source_path = OFFICIAL / f"{index:02d} {row['label']}.xmp"
        source = source_path.read_text(encoding="utf-8")
        output = wrap(template, source, name)
        path = OUT / f"{name}.xmp"
        path.write_text(output, encoding="utf-8", newline="\n")
        outputs.append(path)

    if args.single:
        import shutil

        shutil.copy2(outputs[0], INSTALL / outputs[0].name)
    else:
        import shutil

        for path in outputs:
            shutil.copy2(path, INSTALL / path.name)
        bundle = OUT / "NX300M-Camera-Favorites-Lightroom-v2.zip"
        with zipfile.ZipFile(bundle, "w", compression=zipfile.ZIP_DEFLATED) as archive:
            for path in outputs:
                archive.write(path, path.name)

    for path in outputs:
        read_table(path.read_text(encoding="utf-8"))
        print(path, path.stat().st_size)
    print(f"outputs={len(outputs)} installed={len(list(INSTALL.glob('*.xmp')))} mode={'test' if args.single else 'all'}")


if __name__ == "__main__":
    main()
