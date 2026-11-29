"""Create source, notes and checksums for the frozen card release."""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import tempfile
from zipfile import ZipFile, ZIP_DEFLATED


ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / 'tools'
VERSION = 'v0.1.0-preview.10'
OUT = ROOT / 'outputs/releases' / VERSION
BASE_SOURCE = ROOT / 'outputs/github-source/preview.8-base'
BASE_COMMIT = '84d5767a0fffcdb19ebae32b9a0f4352b1837601'
CARD = Path('H:/')


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def copy_tree(source: Path, target: Path) -> None:
    for path in source.rglob('*'):
        if not path.is_file() or '.git' in path.parts:
            continue
        destination = target / path.relative_to(source)
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(path, destination)


def source_bundle(validation: dict, fixture: dict) -> Path:
    archive_path = OUT / f'nx300m-menu-source-{VERSION}.zip'
    with tempfile.TemporaryDirectory(prefix='nx-source-') as temp_name:
        temp = Path(temp_name)
        copy_tree(BASE_SOURCE, temp)
        source_target = temp / 'release/frozen-camera-source'
        for relative in ('mod/metol', 'mod/deployment', 'runtime'):
            copy_tree(ROOT / relative, source_target / relative)
        windows_target = temp / 'release/windows-tools'
        windows_target.mkdir(parents=True)
        for name in (
            'nx300m_installer.py', 'nx300m_client_ui.py', 'nx300m_lut_core.py',
            'installer_backend.py', 'manual_lens_wifi_payload.py', 'release_payload.py',
            'build_card_release.py', 'build_first_install_candidate.py',
            'build_windows_installer.py', 'build_original_looks.py',
            'build_public_first_install.py', 'cube_to_d4.py', 'lut_resample.py',
            'lut_integral.py', 'import_lumix_lab_luts.py', 'look_catalog.py',
            'look_library.py', 'lut_table_data.py', 'test_release_package.py',
        ):
            shutil.copy2(TOOLS / name, windows_target / name)
        release_target = temp / 'release'
        for name in ('INSTALL.txt', 'RELEASE.md', 'VALIDATION.json', 'windows-fixture-result.json',
                     'upgrade-fixture-result.json', 'SHA256SUMS.txt'):
            source = OUT / name
            if source.is_file():
                shutil.copy2(source, release_target / name)
        (temp / 'SOURCE-COMMIT.txt').write_text(
            f'base_source_commit={BASE_COMMIT}\n'
            f'frozen_card_runtime_at={validation["frozen_card_runtime_at"]}\n'
            'camera_runtime_files=105\n', encoding='ascii')
        release_readme = (
            f'# {VERSION} 源码快照\n\n'
            f'基础公开 Git 提交：`{BASE_COMMIT}`。本版没有宣称存在一个与所有卡文件一一对应的旧 Git 提交。\n\n'
            '`release/frozen-camera-source/` 是从当前已确认可用 H 卡对应的 '
            f'{validation["frozen_card_runtime_at"]} 工作源码冻结的相机端源码，'
            '覆盖 `mod/metol`、`mod/deployment` 和 `runtime`。卡上二进制身份以 `release/VALIDATION.json` 为准。\n\n'
            '`release/windows-tools/` 是本版 EXE 使用的安装器和 LUT 工具源码。原厂 SDK、rootfs 和系统库不随包提供。\n'
        )
        (release_target / 'README.md').write_text(release_readme, encoding='utf-8')
        if archive_path.exists():
            archive_path.unlink()
        with ZipFile(archive_path, 'w', ZIP_DEFLATED, compresslevel=6) as archive:
            for path in sorted(temp.rglob('*')):
                if path.is_file():
                    archive.write(path, path.relative_to(temp).as_posix())
    assert digest((OUT / f'NX300M-MOD-SD-{VERSION}.zip').read_bytes()) == validation['sd_archive']['sha256']
    with ZipFile(archive_path) as archive:
        if archive.testzip() is not None:
            raise RuntimeError('source archive CRC failed')
        required = {
            'base_source_commit': BASE_COMMIT,
            'frozen_card_runtime_at': validation['frozen_card_runtime_at'],
            'source_files': 'release/frozen-camera-source',
            'windows_tools': 'release/windows-tools',
        }
        text = archive.read('SOURCE-COMMIT.txt').decode('ascii')
        if required['base_source_commit'] not in text:
            raise RuntimeError('source metadata mismatch')
    return archive_path


def release_notes(validation: dict, windows_fixture: dict, upgrade_fixture: dict) -> str:
    baselines = '、'.join(validation.get('accepted_baselines', ('preview.8', 'preview.9')))
    menu_sha = validation.get('menu_sha256', '')
    return rf'''# {VERSION} · 已写卡运行版本

当前 H 卡运行组合已由用户确认可用，本次在 {validation['frozen_card_runtime_at']} 从该卡冻结 {validation['runtime_files']} 个运行文件；基础公开源码为 `{BASE_COMMIT}`。

- 与上一发布相比只替换各级 `nxui.arm`：新菜单为 `{menu_sha[:16]}…`，通过 ARM Xvfb 虚拟机回归（回放返回门逐页验证），尚未在实机上运行。
- Windows 安装器支持空卡首装、{baselines} 已有 MOD 升级、重复升级、LUT 导入与管理、卸载和日志导出。
- 升级清单不包含 `looks.txt`、个人 LUT、收藏、调参、`.state`、日志或照片；只更新冻结运行文件并按清单合并已有附加运行项。
- EXE 未进行商业代码签名，Windows 可能显示 SmartScreen 提示；请先核对 `SHA256SUMS.txt`。

## 下载

- **已有 MOD：下载 `NX300M-MOD-Upgrade-{VERSION}.zip`**，完整解压，在 PowerShell 运行 `powershell -ExecutionPolicy Bypass -File .\update-card.ps1 -CardPath H:\`，盘符按实际替换。
- **新卡：下载 `NX300M-MOD-SD-{VERSION}.zip`**，相机已刷入 MFW 后解压至卡根目录。内含运行程序和六款 CC0 原创风格。
- **Windows 图形安装器：下载 `NX300M-MOD-Windows-{VERSION}.zip`**，解压到电脑后运行 `NX300M-MOD.exe`。
- `nx300m-menu-source-{VERSION}.zip` 记录卡文件身份、冻结的相机端源码和本版 Windows 工具源码。

## 验证

已通过 ZIP CRC 和逐文件哈希、打包 EXE 启动、LUT 转换器 4380 字节结果、空目录首装、preview.8 升级、preview.9 升级、重复升级、个人文件和附加模块保留、无线配置保留、损坏载荷拒绝以及卸载检查。新菜单二进制仅在 ARM VM 中验证；实机行为待用户装卡后反馈。

当前卡的用户反馈已验证实际运行组合（除本次替换的菜单二进制）；空白卡新装后的完整功能仍需在同一台 NX300M 1.15 上复测。适用 MFW 环境，NX300 和其他固件未验证。
'''


def main() -> None:
    if not BASE_SOURCE.is_dir():
        raise FileNotFoundError('preview.8 public source base is missing')
    validation_path = OUT / 'VALIDATION.json'
    validation = json.loads(validation_path.read_text(encoding='utf-8'))
    windows_fixture = json.loads((OUT / 'windows-fixture-result.json').read_text(encoding='utf-8'))
    upgrade_fixture = json.loads((OUT / 'upgrade-fixture-result.json').read_text(encoding='utf-8'))
    if not windows_fixture.get('passed') or not upgrade_fixture.get('passed'):
        raise ValueError('release fixture did not pass')
    notes = release_notes(validation, windows_fixture, upgrade_fixture)
    (OUT / 'RELEASE.md').write_text(notes, encoding='utf-8')
    (OUT / 'INSTALL.txt').write_text(notes, encoding='utf-8')
    validation['release_notes_sha256'] = digest(notes.encode('utf-8'))
    validation['windows_installer_fixture'] = windows_fixture
    validation['standalone_upgrade_fixture'] = upgrade_fixture
    validation['executable_signed'] = False
    validation['checks'] = [
        'card_runtime_files_frozen_from_current_H_card',
        'zip_crc_and_manifest_hashes',
        'actual_packaged_exe_and_lut_converter',
        'empty_card_first_install',
        'preview8_and_preview9_upgrade_and_repeat_upgrade',
        'personal_luts_favorites_tunes_photos_and_modules_preserved',
        'corrupt_payload_rejected_before_writes',
        'source_and_windows_tool_identity',
    ]
    validation['source_snapshot'] = {
        'base_source_commit': BASE_COMMIT,
        'camera_source_scope': ['mod/metol', 'mod/deployment', 'runtime'],
        'source_archive': f'nx300m-menu-source-{VERSION}.zip',
    }
    source = source_bundle(validation, windows_fixture)
    validation['source_archive'] = {
        'name': source.name, 'bytes': source.stat().st_size,
        'sha256': digest(source.read_bytes()),
    }
    validation_path.write_text(json.dumps(validation, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
    assets = [
        OUT / f'NX300M-MOD-Windows-{VERSION}.zip',
        OUT / f'NX300M-MOD-Upgrade-{VERSION}.zip',
        OUT / f'NX300M-MOD-SD-{VERSION}.zip',
        source,
        OUT / 'VALIDATION.json',
    ]
    (OUT / 'SHA256SUMS.txt').write_text(
        ''.join(digest(path.read_bytes()) + '  ' + path.name + '\n' for path in assets),
        encoding='ascii')
    print(json.dumps({'assets': [{'name': p.name, 'bytes': p.stat().st_size} for p in assets]}, indent=2))


if __name__ == '__main__':
    main()
