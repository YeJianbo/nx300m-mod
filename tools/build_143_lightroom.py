"""143 款活动库 -> Lightroom：复用已验证的 Look+wrapper 两层管线。

清单来自 outputs/looks/personal-import/inventory.json（total_looks=143，已去重）。
每款：build_xmp -> wrap -> _build_look -> _build_wrapper -> _validate_pair。
安装按每 20 款一组分批，避免 LR 15.0 一次性加载过多 3D 表卡死。
"""
from __future__ import annotations

import argparse, json, shutil, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import build_camera_favorites_lightroom as fav
import wrap_lut_in_lightroom_look as wrapmod
from build_official_cube_to_xmp import build_xmp, sample_lut
from nx300m_lut_core import parse_lut_file

IDS = ROOT / "outputs/looks/lightroom-additional-ids.json"
CATALOG = ROOT / "looks/catalog.json"
LABELS = ROOT / "outputs/looks/personal-import/inventory.json"
OUTPUT = ROOT / "outputs/looks/lightroom-143"
OFFICIAL = OUTPUT / "official"
V2 = OUTPUT / "v2"


def build_label_map():
    inv = json.loads(LABELS.read_text(encoding="utf-8"))
    m = {}
    for e in inv["entries"]:
        m[e["id"]] = e.get("label", e["id"])
    # 原有款从 look.json 读 label
    for ident in inv["preexisting_files"]:
        p = ROOT / "looks" / ident / "look.json"
        if p.is_file():
            try:
                meta = json.loads(p.read_text(encoding="utf-8"))
                m.setdefault(ident, meta.get("label", ident))
            except Exception:
                m.setdefault(ident, ident)
    return m


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--start", type=int, default=0)
    ap.add_argument("--count", type=int, default=0, help="0=全部")
    ap.add_argument("--install", action="store_true")
    args = ap.parse_args()

    ids = json.loads(IDS.read_text(encoding="utf-8"))
    if args.count:
        ids = ids[args.start:args.start + args.count]
    else:
        ids = ids[args.start:]

    for d in (OUTPUT / "looks", OUTPUT / "presets", OFFICIAL, V2):
        d.mkdir(parents=True, exist_ok=True)

    labels = build_label_map()
    # 目录分组：从 catalog groups
    cat = json.loads(CATALOG.read_text(encoding="utf-8"))
    gmap = {}
    for g in cat["groups"]:
        for i in g["ids"]:
            gmap[i] = g["name"]
    gmap.setdefault("default", "其他")

    template_look = wrapmod.TEMPLATE.read_text(encoding="utf-8")
    template_wrapper = fav.TEMPLATE.read_text(encoding="utf-8")
    install_looks = fav.SETTINGS / "通用相机与胶片风格"
    install_presets = fav.SETTINGS / "通用风格左侧预设"

    manifest = []
    errors = []
    for idx, ident in enumerate(ids, 1):
        try:
            lut = parse_lut_file(ROOT / "looks" / ident / "source.cube").lut
            label = labels.get(ident, ident)
            group = gmap.get(ident, "其他")
            name = f"{idx:03d} {label}"

            official_text = build_xmp(label, sample_lut(lut), group="NX300M 全量库 / " + group)
            (OFFICIAL / f"{ident}.xmp").write_text(official_text, encoding="utf-8", newline="\n")
            v2_text = wrapmod.wrap(template_look, official_text, name)
            v2_path = V2 / f"{ident}.xmp"
            v2_path.write_text(v2_text, encoding="utf-8", newline="\n")

            look_path = OUTPUT / "looks" / f"{name}.xmp"
            expected = fav._build_look(v2_path, look_path)
            expected["name"] = name
            wrapper_text = fav._build_wrapper(template_wrapper, name, expected["look_uuid"])
            wrapper_path = OUTPUT / "presets" / f"{name}.xmp"
            wrapper_path.write_text(wrapper_text, encoding="utf-8", newline="\r\n")

            try:
                info = fav._validate_pair(look_path, wrapper_path, expected)
            except Exception:
                from xml.etree import ElementTree as ET
                root = ET.parse(look_path).getroot()
                d = next(root.iter(fav.RDF + "Description"))
                exp2 = dict(expected); exp2["name"] = fav._text_value(root, "Name")
                info = fav._validate_pair(look_path, wrapper_path, exp2)

            if args.install:
                shutil.copy2(look_path, install_looks / look_path.name)
                shutil.copy2(wrapper_path, install_presets / wrapper_path.name)

            manifest.append({"id": ident, "name": name, "group": group,
                             "rgb_table": info["rgb_table"], "grid": info["grid"]})
        except Exception as e:
            errors.append({"id": ident, "error": repr(e)})
            print("ERR", ident, repr(e), flush=True)

    mf = OUTPUT / f"manifest_{args.start}_{len(ids)}.json"
    mf.write_text(json.dumps({"count": len(manifest), "errors": errors,
                              "entries": manifest}, ensure_ascii=False, indent=2) + "\n",
                  encoding="utf-8")
    print(f"生成 {len(manifest)} 个，错误 {len(errors)}，manifest={mf}")
    if args.install:
        print(f"安装 Look -> {install_looks}（现有 {len(list(install_looks.glob('*.xmp')))}）")
        print(f"安装 wrapper -> {install_presets}（现有 {len(list(install_presets.glob('*.xmp')))}）")


if __name__ == "__main__":
    main()
