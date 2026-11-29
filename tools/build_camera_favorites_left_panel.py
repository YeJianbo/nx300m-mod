"""Build visible Lightroom preset wrappers for the 27 NX300M favorites.

Lightroom discovers the complete RGBTable files as Looks but does not list their
Look-only files under the Presets panel. Each output pair therefore contains a
full 32^3 RGBTable Look and a small Normal preset that links to its UUID.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import shutil
import xml.etree.ElementTree as ET
import zipfile
from html import escape
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "outputs/looks/camera-favorites-lightroom-v2"
OUTPUT = ROOT / "outputs/looks/camera-favorites-lightroom-visible"
INSTALL = Path(
    r"./local/developer\AppData\Roaming\Adobe\CameraRaw\Settings"
    r"\NX300M 相机收藏"
)
GROUP = "NX300M 相机收藏"
CRS = "{http://ns.adobe.com/camera-raw-settings/1.0/}"
RDF = "{http://www.w3.org/1999/02/22-rdf-syntax-ns#}"


def root_description(path: Path) -> ET.Element:
    root = ET.parse(path).getroot()
    return next(root.iter(f"{RDF}Description"))


def wrapper_xml(name: str, look_uuid: str) -> str:
    outer_uuid = hashlib.md5(("nx300m-visible:" + name).encode()).hexdigest().upper()
    name_xml = escape(name)
    group_xml = escape(GROUP)
    return f'''<x:xmpmeta xmlns:x="adobe:ns:meta/">
 <rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">
 <rdf:Description rdf:about="" xmlns:crs="http://ns.adobe.com/camera-raw-settings/1.0/"
 crs:PresetType="Normal" crs:UUID="{outer_uuid}" crs:ShowInPresets="True"
 crs:SupportsAmount="False" crs:SupportsColor="True" crs:SupportsMonochrome="True"
 crs:SupportsNormalDynamicRange="True" crs:SupportsHighDynamicRange="False"
 crs:SupportsSceneReferred="True" crs:SupportsOutputReferred="True"
 crs:CameraModelRestriction="" crs:Version="18.0" crs:HasSettings="True">
 <crs:Name><rdf:Alt><rdf:li xml:lang="x-default">{name_xml}</rdf:li></rdf:Alt></crs:Name>
 <crs:Group><rdf:Alt><rdf:li xml:lang="x-default">{group_xml}</rdf:li></rdf:Alt></crs:Group>
 <crs:Description><rdf:Alt><rdf:li xml:lang="x-default">NX300M 相机收藏 LUT；32³ RGB 表，数量可调。</rdf:li></rdf:Alt></crs:Description>
 <crs:Look><rdf:Description crs:Name="{name_xml}" crs:UUID="{look_uuid}"
 crs:Amount="1" crs:SupportsAmount="true" crs:SupportsMonochrome="false"
 crs:SupportsOutputReferred="true" crs:Stubbed="true">
 <crs:Group><rdf:Alt><rdf:li xml:lang="x-default">{group_xml}</rdf:li></rdf:Alt></crs:Group>
 </rdf:Description></crs:Look>
 </rdf:Description></rdf:RDF></x:xmpmeta>
'''


def build_pair(source: Path, output_dir: Path, test: bool = False) -> tuple[Path, Path]:
    source_name = source.stem
    name = "00 TEST " + source_name.split(" ", 1)[1] if test else source_name
    description = root_description(source)
    look_uuid = description.attrib.get(f"{CRS}UUID")
    table_id = description.attrib.get(f"{CRS}RGBTable")
    if not look_uuid or not table_id:
        raise ValueError(f"{source.name}: missing Look UUID or RGBTable")

    look_path = output_dir / f"{name} [LUT].xmp"
    wrapper_path = output_dir / f"{name}.xmp"
    shutil.copy2(source, look_path)
    wrapper_path.write_text(wrapper_xml(name, look_uuid), encoding="utf-8", newline="\n")

    wrapper = ET.parse(wrapper_path).getroot()
    nested = next(wrapper.iter(f"{RDF}Description"))
    nested_look = next(iter(wrapper.iter(f"{CRS}Look")))
    linked = next(iter(nested_look.iter(f"{RDF}Description")))
    if linked.attrib.get(f"{CRS}UUID") != look_uuid:
        raise ValueError(f"{wrapper_path.name}: UUID link mismatch")
    if nested.attrib.get(f"{CRS}ShowInPresets") != "True":
        raise ValueError(f"{wrapper_path.name}: not visible in Presets")
    return look_path, wrapper_path


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--single", action="store_true", help="install one visible test preset")
    args = parser.parse_args()

    output_dir = OUTPUT / ("test" if args.single else "all")
    output_dir.mkdir(parents=True, exist_ok=True)
    if args.single:
        for old in output_dir.glob("*.xmp"):
            old.unlink()

    sources = sorted(SOURCE.glob("[0-9][0-9] *.xmp"))
    sources = [path for path in sources if not path.stem.startswith("00 ")]
    if len(sources) != 27:
        raise ValueError(f"expected 27 favorites, found {len(sources)}")
    sources = sources[:1] if args.single else sources

    pairs: list[tuple[Path, Path]] = []
    INSTALL.mkdir(parents=True, exist_ok=True)
    for source in sources:
        pair = build_pair(source, output_dir, test=args.single)
        pairs.append(pair)
        if args.single:
            shutil.copy2(pair[0], INSTALL / pair[0].name)
            shutil.copy2(pair[1], INSTALL / pair[1].name)

    manifest = []
    for look, wrapper in pairs:
        nested = root_description(wrapper)
        manifest.append({
            "name": wrapper.stem,
            "look_uuid": nested.attrib.get(f"{CRS}UUID"),
            "wrapper": wrapper.name,
            "look": look.name,
            "wrapper_bytes": wrapper.stat().st_size,
            "look_bytes": look.stat().st_size,
        })
    (output_dir / "manifest.json").write_text(
        json.dumps(manifest, ensure_ascii=False, indent=2), encoding="utf-8"
    )

    if not args.single:
        for look, wrapper in pairs:
            shutil.copy2(look, INSTALL / look.name)
            shutil.copy2(wrapper, INSTALL / wrapper.name)
        bundle = OUTPUT / "NX300M-Camera-Favorites-Lightroom-visible.zip"
        with zipfile.ZipFile(bundle, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
            for path in sorted(output_dir.glob("*.xmp")):
                archive.write(path, path.name)
            archive.write(output_dir / "manifest.json", "manifest.json")

    print(f"pairs={len(pairs)} output={output_dir} mode={'test' if args.single else 'all'}")


if __name__ == "__main__":
    main()
