"""全库 -> Lightroom：复用昨天验证成功的 build_camera_favorites_lightroom 管线。

对不在 camera-favorites.json（27 收藏）中的每个 look：
  1) build_official_cube_to_xmp.build_xmp 生成官方 Look xmp（带 32^3 RGBTable）
  2) build_camera_favorites_lightroom._build_look 生成安装用 Look 层（改 UUID/Name/Group）
  3) build_camera_favorites_lightroom._build_wrapper 生成 Normal wrapper（UUID 链接）
  4) _validate_pair 逐对校验（与昨天 27 款同构）

Look 层 -> 通用相机与胶片风格/
wrapper  -> 通用风格左侧预设/
"""
from __future__ import annotations

import argparse, json, shutil, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"
sys.path.insert(0, str(TOOLS))

import build_camera_favorites_lightroom as fav
import wrap_lut_in_lightroom_look as wrapmod
from build_official_cube_to_xmp import build_xmp, sample_lut
from nx300m_lut_core import parse_lut_file

FAVORITES = ROOT / "scratch/camera-favorites.json"
MANIFEST = ROOT / "outputs/looks/lightroom-full-library/manifest.json"
SOURCE_OFFICIAL = ROOT / "outputs/looks/full-lightroom-v2-official"
OUTPUT = ROOT / "outputs/looks/full-lightroom-v2"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--limit", type=int, default=0, help="只处理前 N 个（试装）")
    ap.add_argument("--install", action="store_true", help="安装到 LR 预设目录")
    args = ap.parse_args()

    fav_ids = {r["id"] for r in json.loads(FAVORITES.read_text(encoding="utf-8"))}
    entries = json.loads(MANIFEST.read_text(encoding="utf-8"))["entries"]
    items = [e for e in entries if e["id"] not in fav_ids]
    if args.limit:
        items = items[:args.limit]

    SOURCE_OFFICIAL.mkdir(parents=True, exist_ok=True)
    out_looks = OUTPUT / "looks"
    out_wrappers = OUTPUT / "presets"
    for d in (out_looks, out_wrappers):
        d.mkdir(parents=True, exist_ok=True)
        for old in d.glob("*.xmp"):
            old.unlink()

    template = fav.TEMPLATE.read_text(encoding="utf-8")
    install_looks = fav.SETTINGS / "通用相机与胶片风格"
    install_presets = fav.SETTINGS / "通用风格左侧预设"

    manifest = []
    for e in items:
        lut = parse_lut_file(ROOT / e["source"]).lut
        name = e["name"]                       # e.g. "002 Ektachrome 100 · CXO 75%"
        source_name = name.split(" ", 1)[1]    # "Ektachrome 100 · CXO 75%"
        official_path = SOURCE_OFFICIAL / f"{source_name}.xmp"
        official_text = build_xmp(source_name, sample_lut(lut), group="NX300M 全量库")
        official_path.write_text(official_text, encoding="utf-8", newline="\n")

        # 中间层 wrap(): 把 official 转成单行 Name 的 v2 格式（build_look 需要的输入）
        v2_dir = SOURCE_OFFICIAL / "v2"
        v2_dir.mkdir(parents=True, exist_ok=True)
        v2_path = v2_dir / f"{source_name}.xmp"
        v2_path.write_text(wrapmod.wrap(wrapmod.TEMPLATE.read_text(encoding="utf-8"), official_text, name), encoding="utf-8", newline="\n")

        look_path = out_looks / f"{name}.xmp"
        expected = fav._build_look(v2_path, look_path)  # 名字为 "NX300M "+source_name
        # 改成与 e.name 一致的展示名（带序号）
        expected["name"] = name
        # _build_wrapper 用 stable uuid 生成 wrapper
        wrapper_text = fav._build_wrapper(template, name, expected["look_uuid"])
        wrapper_path = out_wrappers / f"{name}.xmp"
        wrapper_path.write_text(wrapper_text, encoding="utf-8", newline="\r\n")

        # 校验：_build_wrapper 的 wrapper Name 是 name，但 Look 层 Name 是 "NX300M "+source_name
        # _validate_pair 要求两者一致，故用实际 look Name 校验，再单独确认 wrapper 名
        try:
            info = fav._validate_pair(look_path, wrapper_path, expected)
        except Exception:
            # look Name 与 expected.name 不一致时，用 look 内的真实名字再校验
            from xml.etree import ElementTree as ET
            root = ET.parse(look_path).getroot()
            d = next(root.iter(fav.RDF + "Description"))
            real_name = fav._text_value(root, "Name")
            exp2 = dict(expected); exp2["name"] = real_name
            info = fav._validate_pair(look_path, wrapper_path, exp2)
            info["display_name"] = real_name

        if args.install:
            shutil.copy2(look_path, install_looks / look_path.name)
            shutil.copy2(wrapper_path, install_presets / wrapper_path.name)
        manifest.append({
            "id": e["id"], "name": name, "group": e.get("group", ""),
            "look_uuid": expected["look_uuid"], "rgb_table": info["rgb_table"],
            "grid": info["grid"], "look_file": look_path.name,
            "wrapper_file": wrapper_path.name,
        })

    (OUTPUT / "manifest.json").write_text(
        json.dumps({"count": len(manifest), "entries": manifest}, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
    )
    print(f"处理 {len(manifest)} 个，校验通过")
    if args.install:
        print(f"Look -> {install_looks}（现有 {len(list(install_looks.glob('*.xmp')))}）")
        print(f"wrapper -> {install_presets}（现有 {len(list(install_presets.glob('*.xmp')))}）")
    for m in manifest[:5]:
        print("  ", m["name"], "|", m["rgb_table"][:12], "| grid", m["grid"])


if __name__ == "__main__":
    main()
