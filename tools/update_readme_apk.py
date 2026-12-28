"""自动探测 GitHub Releases 中最新的 NXConnect APK，并同步更新 README 链接。"""
from __future__ import annotations

import argparse
import html
import json
import os
from pathlib import Path
import re
import sys
import urllib.parse
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_REPO = 'YeJianbo/nx300m-mod'
VERSION_RE = re.compile(r'NXConnect-NX300M-(v\d+(?:\.\d+)*)\.apk$', re.IGNORECASE)
BLOCK_SPECS = (
    ('nxconnect-apk-shortcut', lambda info: (
        f'<a href="{html.escape(info["url"], quote=True)}">'
        f'<strong>安卓 APK</strong></a>'
    )),
    ('nxconnect-apk-badge', lambda info: (
        f'<a href="{html.escape(info["url"], quote=True)}">'
        f'<img src="https://img.shields.io/badge/NXConnect-{urllib.parse.quote(info["version"])}-00BCD4?style=flat-square" '
        f'height="20" alt="NXConnect {html.escape(info["version"], quote=True)} APK" /></a>'
    )),
    ('nxconnect-apk-row', lambda info: (
        f'[{info["name"]}]({info["url"]})（`{info["tag"]}`）'
    )),
)


def parse_version_tuple(version: str) -> tuple[int, ...]:
    return tuple(int(part) for part in version.lstrip('vV').split('.'))


def fetch_releases(repo: str) -> list[dict]:
    url = f'https://api.github.com/repos/{repo}/releases?per_page=100'
    headers = {
        'Accept': 'application/vnd.github+json',
        'User-Agent': 'nx300m-mod-apk-sync',
    }
    token = os.environ.get('GITHUB_TOKEN') or os.environ.get('GH_TOKEN')
    if token:
        headers['Authorization'] = f'Bearer {token}'
    request = urllib.request.Request(url, headers=headers)
    with urllib.request.urlopen(request, timeout=20) as response:
        return json.loads(response.read().decode('utf-8'))


def find_latest_apk(releases: list[dict]) -> dict | None:
    candidates = [
        rel for rel in releases
        if not rel.get('draft') and rel.get('published_at')
    ]
    candidates.sort(key=lambda rel: rel['published_at'], reverse=True)
    for rel in candidates:
        matched: list[dict] = []
        for asset in rel.get('assets', []):
            name = asset.get('name', '')
            url = asset.get('browser_download_url', '')
            if not url or not name.lower().endswith('.apk'):
                continue
            m = VERSION_RE.search(name)
            version = m.group(1) if m else rel['tag_name']
            matched.append({
                'tag': rel['tag_name'],
                'name': name,
                'url': url,
                'version': version,
                'is_nxconnect': bool(m),
                'ver_key': parse_version_tuple(m.group(1)) if m else (),
            })
        if matched:
            matched.sort(key=lambda item: (item['is_nxconnect'], item['ver_key'], item['name']), reverse=True)
            return matched[0]
    return None


def apply_apk_info(text: str, info: dict) -> tuple[str, int]:
    replaced = 0
    for marker, render in BLOCK_SPECS:
        pattern = re.compile(
            rf'(<!--\s*{re.escape(marker)}:start\s*-->).*?(<!--\s*{re.escape(marker)}:end\s*-->)',
            re.DOTALL,
        )
        new_body = render(info)
        text, count = pattern.subn(lambda m, b=new_body: f'{m.group(1)}{b}{m.group(2)}', text)
        replaced += count
    return text, replaced


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--repo', default=DEFAULT_REPO)
    parser.add_argument('--releases-json', type=Path, help='离线测试用 Releases JSON 文件')
    parser.add_argument('--files', nargs='*', type=Path, help='待更新的 Markdown 文件列表')
    parser.add_argument('--check', action='store_true', help='仅检查是否已最新，不写入')
    args = parser.parse_args()

    releases = (
        json.loads(args.releases_json.read_text(encoding='utf-8-sig'))
        if args.releases_json
        else fetch_releases(args.repo)
    )
    info = find_latest_apk(releases)
    if not info:
        print('未在 Releases 中找到任何 APK 附件', file=sys.stderr)
        return 1

    if args.files:
        targets = args.files
    else:
        targets = [p for p in (ROOT / 'README.md', ROOT / 'docs/repository/README.md') if p.is_file()]

    changed = False
    for path in targets:
        original = path.read_text(encoding='utf-8')
        updated, count = apply_apk_info(original, info)
        if count == 0:
            continue
        if updated != original:
            changed = True
            if args.check:
                print(f'OUTDATED {path}: latest={info["name"]} ({info["tag"]})')
            else:
                path.write_text(updated, encoding='utf-8', newline='\n')
                print(f'UPDATED {path}: {info["name"]} ({info["tag"]})')
        else:
            print(f'OK {path}: {info["name"]} ({info["tag"]})')

    if args.check and changed:
        return 2
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
