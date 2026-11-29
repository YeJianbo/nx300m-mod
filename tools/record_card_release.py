"""Record the verified published card-release asset identities."""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import subprocess


ROOT = Path(__file__).resolve().parents[1]
GH = r'C:/Program Files/GitHub CLI/gh.exe'
REPO = 'LOCAL_REDACTED/nx300m-mod'


def asset_names(version: str) -> tuple:
    return (
        f'NX300M-MOD-Windows-{version}.zip',
        f'NX300M-MOD-Upgrade-{version}.zip',
        f'NX300M-MOD-SD-{version}.zip',
        f'nx300m-menu-source-{version}.zip',
        'VALIDATION.json',
        'SHA256SUMS.txt',
    )


def api(path: str) -> dict:
    result = subprocess.run(
        [GH, 'api', path], capture_output=True, text=True,
        encoding='utf-8', errors='replace', timeout=120)
    if result.returncode:
        raise RuntimeError(result.stderr)
    return json.loads(result.stdout)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--version', default='v0.1.0-preview.10')
    args = parser.parse_args()
    version = args.version
    out = ROOT / 'outputs/releases' / version
    names = asset_names(version)
    release = api(f'repos/{REPO}/releases/tags/{version}')
    tag = api(f'repos/{REPO}/git/ref/tags/{version}')
    assets = {item['name']: item for item in release['assets']}
    if release['draft'] or not release['prerelease'] or set(assets) != set(names):
        raise ValueError('remote release metadata mismatch')
    if tag['object']['sha'] != '84d5767a0fffcdb19ebae32b9a0f4352b1837601':
        raise ValueError('remote tag target mismatch')
    checked = []
    for name in names:
        local = out / name
        item = assets[name]
        digest = hashlib.sha256(local.read_bytes()).hexdigest()
        if item['state'] != 'uploaded' or item['size'] != local.stat().st_size:
            raise ValueError('remote asset size mismatch: ' + name)
        if item.get('digest') != 'sha256:' + digest:
            raise ValueError('remote asset digest mismatch: ' + name)
        checked.append({
            'name': name, 'bytes': item['size'], 'sha256': digest,
            'url': item['browser_download_url'],
        })
    record = {
        'published': True,
        'prerelease': True,
        'url': release['html_url'],
        'published_at': release['published_at'],
        'target_commitish': release['target_commitish'],
        'tag_commit': tag['object']['sha'],
        'assets_verified': checked,
    }
    (out / 'publication-result.json').write_text(
        json.dumps(record, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(record, ensure_ascii=False, indent=2))


if __name__ == '__main__':
    main()
