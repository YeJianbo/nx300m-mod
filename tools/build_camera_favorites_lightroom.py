"""Build and install the 27 camera-favorite LUTs for Lightroom Classic.

Lightroom's Presets panel lists a small ``PresetType="Normal"`` wrapper. The
wrapper links by UUID to a full ``PresetType="Look"`` file containing the
complete 32^3 RGB table. These are the same two install locations used by a
working LUT pair on this machine.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import sys
import xml.etree.ElementTree as ET
import zipfile
from html import escape
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "outputs/looks/camera-favorites-lightroom-v2"
OUTPUT = ROOT / "outputs/looks/camera-favorites-lightroom-final"
OUTPUT_LOOKS = OUTPUT / "looks"
OUTPUT_PRESETS = OUTPUT / "presets"
BUNDLE = OUTPUT / "NX300M-Camera-Favorites-Lightroom-Final.zip"

SETTINGS = Path(os.environ["APPDATA"]) / "Adobe/CameraRaw/Settings"
INSTALL_LOOKS = SETTINGS / "通用相机与胶片风格"
INSTALL_PRESETS = SETTINGS / "通用风格左侧预设"
TEMPLATE = INSTALL_PRESETS / "富士 CC 经典正片 [ColorReps模拟].xmp"
GROUP = "NX300M 相机收藏"
LOOK_GROUP = "NX300M 相机收藏 素材"

CRS_URI = "http://ns.adobe.com/camera-raw-settings/1.0/"
RDF_URI = "http://www.w3.org/1999/02/22-rdf-syntax-ns#"
CRS = "{%s}" % CRS_URI
RDF = "{%s}" % RDF_URI
UUID_RE = re.compile(r'crs:UUID="([0-9A-Fa-f]{32})"')
RGB_DIGEST_RE = re.compile(r'crs:RGBTable="([0-9a-fA-F]{32})"')


def _first_description(path: Path) -> ET.Element:
    root = ET.parse(path).getroot()
    return next(root.iter(RDF + "Description"))


def _text_value(root: ET.Element, tag: str) -> str:
    node = root.find(f".//{CRS}{tag}/{RDF}Alt/{RDF}li")
    return "" if node is None or node.text is None else node.text


def _replace_text_block(text: str, tag: str, value: str) -> str:
    pattern = (
        rf'(<crs:{tag}><rdf:Alt><rdf:li xml:lang="x-default">)'
        rf'.*?(</rdf:li></rdf:Alt></crs:{tag}>)'
    )
    result, count = re.subn(
        pattern,
        lambda match: match.group(1) + escape(value) + match.group(2),
        text,
        count=1,
        flags=re.S,
    )
    if count != 1:
        raise ValueError(f"expected one crs:{tag} text block, found {count}")
    return result


def _stable_uuid(kind: str, source_name: str) -> str:
    key = f"nx300m-lightroom-final-v1:{kind}:{source_name}"
    return hashlib.md5(key.encode("utf-8")).hexdigest().upper()


def _build_look(source: Path, destination: Path) -> dict[str, str]:
    source_name = source.stem
    name = "NX300M " + source_name
    text = source.read_text(encoding="utf-8")
    uuids = UUID_RE.findall(text)
    if not uuids:
        raise ValueError(f"{source.name}: missing Look UUID")
    old_uuid = uuids[0]
    look_uuid = _stable_uuid("look", source_name)
    text = text.replace(f'crs:UUID="{old_uuid}"', f'crs:UUID="{look_uuid}"', 1)
    text = _replace_text_block(text, "Name", name)
    text = _replace_text_block(text, "Group", LOOK_GROUP)
    text = _replace_text_block(
        text,
        "Description",
        "NX300M 相机收藏 LUT；完整 32³ RGBTable，预设强度可调。",
    )
    destination.write_text(text, encoding="utf-8", newline="\r\n")
    return {"name": name, "look_uuid": look_uuid, "source_uuid": old_uuid}


def _build_wrapper(template: str, name: str, look_uuid: str) -> str:
    wrapper_uuid = _stable_uuid("wrapper", name.removeprefix("NX300M "))
    template_uuids = UUID_RE.findall(template)
    if not template_uuids:
        raise ValueError("wrapper template has no UUID")
    template_look_uuid = template_uuids[-1]

    text = UUID_RE.sub(f'crs:UUID="{wrapper_uuid}"', template, count=1)
    text = re.sub(
        r'crs:Name="[^"]*"',
        f'crs:Name="{escape(name)}"',
        text,
        count=1,
    )
    text = text.replace(
        f'crs:UUID="{template_look_uuid}"',
        f'crs:UUID="{look_uuid}"',
        1,
    )
    text = _replace_text_block(text, "Name", name)
    text = _replace_text_block(text, "Group", GROUP)
    text = _replace_text_block(
        text,
        "Description",
        "NX300M 相机收藏 LUT；完整 32³ RGBTable，数量可调。",
    )
    pattern = (
        r'(<crs:Look>.*?<rdf:Description crs:Name=")[^"]*'
        r'(" crs:UUID=")[0-9A-Fa-f]{32}'
        r'(".*?<crs:Group><rdf:Alt><rdf:li xml:lang="x-default">)'
        r'.*?(</rdf:li></rdf:Alt></crs:Group>)'
    )
    text, count = re.subn(
        pattern,
        lambda match: (
            match.group(1)
            + escape(name)
            + match.group(2)
            + look_uuid
            + match.group(3)
            + GROUP
            + match.group(4)
        ),
        text,
        count=1,
        flags=re.S,
    )
    if count != 1:
        raise ValueError("failed to rewrite nested Look descriptor")
    return text


def _validate_pair(look_path: Path, wrapper_path: Path, expected: dict[str, str]) -> dict:
    look_root = ET.parse(look_path).getroot()
    wrapper_root = ET.parse(wrapper_path).getroot()
    look = next(look_root.iter(RDF + "Description"))
    wrapper = next(wrapper_root.iter(RDF + "Description"))
    if look.get(CRS + "PresetType") != "Look":
        raise ValueError(f"{look_path.name}: not a Look")
    if look.get(CRS + "SupportsAmount") != "True":
        raise ValueError(f"{look_path.name}: amount unsupported")
    if wrapper.get(CRS + "PresetType") != "Normal":
        raise ValueError(f"{wrapper_path.name}: not a Normal preset")
    if wrapper.get(CRS + "ShowInPresets") != "True":
        raise ValueError(f"{wrapper_path.name}: not visible in Presets")

    look_node = next(iter(wrapper_root.iter(CRS + "Look")))
    linked = next(iter(look_node.iter(RDF + "Description")))
    checks = {
        "linked_uuid": (linked.get(CRS + "UUID"), expected["look_uuid"]),
        "linked_name": (linked.get(CRS + "Name"), expected["name"]),
        "linked_amount": (linked.get(CRS + "Amount"), "1"),
        "linked_supports_amount": (linked.get(CRS + "SupportsAmount"), "true"),
        "linked_stubbed": (linked.get(CRS + "Stubbed"), "true"),
        "look_uuid": (look.get(CRS + "UUID"), expected["look_uuid"]),
        "wrapper_uuid_unique": (wrapper.get(CRS + "UUID") != expected["look_uuid"], True),
        "name": (_text_value(wrapper_root, "Name"), expected["name"]),
        "group": (_text_value(wrapper_root, "Group"), GROUP),
    }
    failed = {key: value for key, value in checks.items() if value[0] != value[1]}
    if failed:
        raise ValueError(f"{wrapper_path.name}: validation failed: {failed}")

    digest = look.get(CRS + "RGBTable")
    if not digest or not RGB_DIGEST_RE.fullmatch(f'crs:RGBTable="{digest}"'):
        raise ValueError(f"{look_path.name}: missing RGBTable fingerprint")
    text = look_path.read_text(encoding="utf-8")
    payload = re.search(rf'crs:Table_{re.escape(digest)}="([^"]*)"', text, re.S)
    if payload is None:
        raise ValueError(f"{look_path.name}: missing RGBTable payload")

    tools = str(ROOT / "tools")
    if tools not in sys.path:
        sys.path.insert(0, tools)
    from import_lightroom_rgb_tables import CreativeRgbTable, decode_payload

    raw = decode_payload(payload.group(1), digest)
    table = CreativeRgbTable(raw)
    if table.size != 32:
        raise ValueError(f"{look_path.name}: grid is {table.size}, expected 32")
    return {
        "wrapper_uuid": wrapper.get(CRS + "UUID"),
        "look_uuid": look.get(CRS + "UUID"),
        "rgb_table": digest.upper(),
        "grid": table.size,
        "raw_bytes": len(raw),
        "raw_md5": hashlib.md5(raw).hexdigest().upper(),
        "look_bytes": look_path.stat().st_size,
        "wrapper_bytes": wrapper_path.stat().st_size,
    }


def build() -> list[dict]:
    sources = sorted(SOURCE.glob("[0-9][0-9] *.xmp"))
    sources = [path for path in sources if not path.stem.startswith("00 ")]
    if len(sources) != 27:
        raise ValueError(f"expected 27 camera favorites, found {len(sources)}")
    if not TEMPLATE.is_file():
        raise FileNotFoundError(TEMPLATE)

    for directory in (OUTPUT_LOOKS, OUTPUT_PRESETS):
        if directory.exists():
            for old in directory.glob("NX300M *.xmp"):
                old.unlink()
        directory.mkdir(parents=True, exist_ok=True)

    template = TEMPLATE.read_text(encoding="utf-8")
    manifest = []
    used_uuid = set()
    for source in sources:
        source_name = source.stem
        look_path = OUTPUT_LOOKS / f"NX300M {source_name}.xmp"
        expected = _build_look(source, look_path)
        wrapper_path = OUTPUT_PRESETS / f"NX300M {source_name}.xmp"
        wrapper = _build_wrapper(template, expected["name"], expected["look_uuid"])
        wrapper_path.write_text(wrapper, encoding="utf-8", newline="\r\n")
        details = _validate_pair(look_path, wrapper_path, expected)
        for uuid in (details["wrapper_uuid"], details["look_uuid"]):
            if uuid in used_uuid:
                raise ValueError(f"duplicate final UUID: {uuid}")
            used_uuid.add(uuid)
        manifest.append(
            {
                "index": int(source_name[:2]),
                "name": expected["name"],
                "group": GROUP,
                "source": source.name,
                "look_file": look_path.relative_to(OUTPUT).as_posix(),
                "preset_file": wrapper_path.relative_to(OUTPUT).as_posix(),
                **details,
            }
        )

    (OUTPUT / "manifest.json").write_text(
        json.dumps(manifest, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
    )
    if BUNDLE.exists():
        BUNDLE.unlink()
    with zipfile.ZipFile(BUNDLE, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for look in sorted(OUTPUT_LOOKS.glob("*.xmp")):
            archive.write(look, look.relative_to(OUTPUT).as_posix())
        for preset in sorted(OUTPUT_PRESETS.glob("*.xmp")):
            archive.write(preset, preset.relative_to(OUTPUT).as_posix())
        archive.write(OUTPUT / "manifest.json", "manifest.json")
    return manifest


def install(manifest: list[dict]) -> None:
    INSTALL_LOOKS.mkdir(parents=True, exist_ok=True)
    INSTALL_PRESETS.mkdir(parents=True, exist_ok=True)
    for row in manifest:
        look_source = OUTPUT / row["look_file"]
        preset_source = OUTPUT / row["preset_file"]
        shutil.copy2(look_source, INSTALL_LOOKS / look_source.name)
        shutil.copy2(preset_source, INSTALL_PRESETS / preset_source.name)


def clean_tests() -> None:
    for directory in (INSTALL_LOOKS, INSTALL_PRESETS):
        for path in directory.glob("NX300M 00 TEST *.xmp"):
            path.unlink()
    for path in (
        SETTINGS / "NX300M 相机收藏 素材",
        SETTINGS / "NX300M 相机收藏",
        Path(os.environ["APPDATA"]) / "Adobe/Lightroom/Develop Presets/NX300M Camera Favorites Test",
        Path(os.environ["APPDATA"]) / "Adobe/Lightroom/Develop Presets/NX300M CAMERA FAVORITES TEST 02",
    ):
        if path.is_dir():
            shutil.rmtree(path)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--install", action="store_true", help="install the validated 27 preset pairs")
    parser.add_argument("--clean-tests", action="store_true", help="remove only this task's old test files")
    args = parser.parse_args()

    manifest = build()
    if args.install:
        install(manifest)
    if args.clean_tests:
        clean_tests()
    print(f"pairs={len(manifest)} installed={args.install} output={OUTPUT}")


if __name__ == "__main__":
    main()
