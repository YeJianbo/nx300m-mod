"""Reader-side menu/control update; preserves firmware, libraries and user data."""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import tempfile
import uuid

BASE = Path(__file__).resolve().parent
MENU = 'nx300m-mod/bin/nxui.arm'
FN_MENU = 'nx300m-mod/fn-panel/bin/nxui.arm'
# Home/debug menus in both roots. The shipped mfw-panel.sh is fn-panel.sh,
# which runs nxui with --root $ROOT/fn-panel, so the fn-panel copies are the
# menus that actually open; the top-level copies serve the service panel.
HOME_MENU = 'nx300m-mod/gui_mfw.NX300M'
FN_HOME_MENU = 'nx300m-mod/fn-panel/gui_mfw.NX300M'
FN_DEBUG_MENU = 'nx300m-mod/fn-panel/gui_debug.NX300M'
MENU_TARGETS = {HOME_MENU, FN_HOME_MENU, FN_DEBUG_MENU}
# fn-panel.sh refuses to start unless $ROOT/fn-panel/mfw-panel-actions.sh
# (the action forwarder) is readable in the RAM runtime, so 11-file
# packages must also guarantee this pinned-baseline file is RAM-staged.
FN_FORWARDER = 'nx300m-mod/fn-panel/mfw-panel-actions.sh'
RESTART = 'nx300m-mod/RESTART_SERVICE'
RUNTIME_LIST = 'nx300m-mod/runtime-files.list'
# The current menu loads gui_debug.NX300M from the RAM root, dispatches
# actions through the top-level mfw-panel-actions.sh, and that script execs
# bin/body_status_probe.arm for the body-status page. A menu package that
# stamps runtime_helpers must ship all three and get them into the RAM
# manifest; older packages predate the page and keep their original sets.
HELPER_TARGETS = {
    'nx300m-mod/gui_debug.NX300M', 'nx300m-mod/mfw-panel-actions.sh',
    'nx300m-mod/bin/body_status_probe.arm',
}
LEGACY_TARGETS = {MENU, RESTART}
LEGACY_CONTROL_TARGETS = {
    'nx300m-mod/lut-panel.sh', 'nx300m-mod/smartfilter-preview.sh',
    'nx300m-mod/bin/smartfilter_probe_launcher.arm',
    'nx300m-mod/ipcs-diagnostic/bin/smartfilter_probe_launcher.arm',
}
TARGETS = LEGACY_TARGETS | LEGACY_CONTROL_TARGETS | HELPER_TARGETS | MENU_TARGETS | {RUNTIME_LIST}
FULL_UPGRADE_HINT = '请改用完整升级包（NX300M-MOD-Upgrade 或完整 SD 包）'
# Entries mfw-ram-stage.sh refuses to start without (its required_entry set
# plus the common service files). A complete-payload update whose final
# RAM manifest would still lack any of these cannot run the new menu.
CORE_RUNTIME = {
    'common.sh', 'start.sh', 'stop.sh', 'service.sh', 'mfw-ram-stage.sh',
    'bin/ram_asset_verify.arm', 'bin/nx-remote-controller.arm', 'bin/nxui.arm',
    'fonts/fonts.conf.in', 'mfw-services.sh', 'mfw-panel.sh',
    'mfw-panel-actions.sh', 'gui_mfw.NX300M',
}


def _payload_set(control_targets):
    return {MENU} | control_targets


# Mirror of validate_relative in mfw-ram-stage.sh: only [A-Za-z0-9_./-],
# no empty/absolute/trailing-slash paths, no repeated separators, no '.'
# or '..' components, and no .state/.runtime-*/control-marker entries.
_INVALID_RUNTIME_CHAR = re.compile(r'[^A-Za-z0-9_./-]')
_RUNTIME_MARKERS = ('DISABLED', 'NO_PANEL_SHORTCUT', 'TRACE_HTTP', 'RESTART_SERVICE')


def valid_runtime_entry(line: str) -> bool:
    if not line or _INVALID_RUNTIME_CHAR.search(line):
        return False
    parts = line.split('/')
    if any(part in ('', '.', '..') for part in parts):
        return False
    if parts[0] == '.state' or parts[0].startswith('.runtime-'):
        return False
    return line not in _RUNTIME_MARKERS


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def card_file(card: Path, name: str) -> Path:
    parts = PurePosixPath(name)
    if parts.is_absolute() or '..' in parts.parts or '\\' in name or ':' in name:
        raise ValueError('Invalid package path: ' + name)
    target = card.joinpath(*parts.parts)
    if not target.resolve().is_relative_to(card):
        raise ValueError('Path leaves card: ' + name)
    for parent in (target, *target.parents):
        if parent == card:
            break
        if parent.is_symlink():
            raise ValueError('Linked card path: ' + name)
    return target


def replace_verified(target: Path, data: bytes) -> None:
    fd, temporary = tempfile.mkstemp(prefix=target.name+'.', suffix='.next', dir=target.parent)
    try:
        with os.fdopen(fd, 'wb') as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        if Path(temporary).read_bytes() != data:
            raise OSError('Temporary readback differs: ' + str(target))
        os.replace(temporary, target)
        if target.read_bytes() != data:
            raise OSError('Final readback differs: ' + str(target))
    finally:
        Path(temporary).unlink(missing_ok=True)


def load_update(card: Path) -> dict[str, bytes]:
    manifest = json.loads((BASE/'manifest.json').read_text(encoding='utf-8'))
    if manifest['schema'] not in (1, 2) or manifest['kind'] != 'nx300m-menu-upgrade':
        raise ValueError('Unsupported package')
    for name, expected in manifest['requires'].items():
        asset = card_file(card, name)
        if not asset.is_file() or digest(asset.read_bytes()) != expected:
            raise ValueError('版本不匹配或文件缺失：'+name+'；没有写卡。')
    if not card_file(card, MENU).is_file():
        raise ValueError('Existing menu is missing')
    if manifest['schema'] == 1:
        binary = (BASE/'payload/nxui.arm').read_bytes()
        if digest(binary) != manifest['menu_sha256']:
            raise ValueError('Package menu checksum differs')
        writes = {MENU: binary}
    else:
        payload = manifest['payload']
        # The 8-file set (menu + controls + body-status helpers) remains a
        # legal complete package; current builds (11 files) also ship the
        # home/debug menus in both roots so the SRW entry and body-status
        # page open through the fn-panel launcher actually in use. Both
        # sets take the same strict stamp/manifest prechecks below. (A
        # 9-file set was never issued and is not retained.)
        complete_payload = _payload_set(LEGACY_CONTROL_TARGETS | HELPER_TARGETS)
        menu_payload = complete_payload | MENU_TARGETS
        legacy_payload = _payload_set(LEGACY_CONTROL_TARGETS)
        menu11 = False
        if set(payload) == {MENU, FN_MENU}:
            replace_targets = {MENU, FN_MENU}
            complete = False
        elif set(payload) == menu_payload:
            replace_targets = LEGACY_CONTROL_TARGETS | HELPER_TARGETS | MENU_TARGETS
            complete = True
            menu11 = True
        elif set(payload) == complete_payload:
            replace_targets = LEGACY_CONTROL_TARGETS | HELPER_TARGETS
            complete = True
        elif set(payload) == legacy_payload:
            replace_targets = LEGACY_CONTROL_TARGETS
            complete = False
        else:
            raise ValueError('Unexpected update targets')
        if set(manifest['replaces']) != replace_targets:
            raise ValueError('Unexpected update targets')
        helpers_declared = manifest.get('runtime_helpers')
        # Only legacy packages may omit the stamp. A complete package must
        # declare exactly the three helper card paths, as a duplicate-free
        # list of strings; a missing or null stamp is an incomplete package,
        # never a pass. A stamp on a legacy-payload package is likewise a
        # package/updater mismatch, as before.
        stamp_valid = (isinstance(helpers_declared, list)
                       and len(helpers_declared) == len(HELPER_TARGETS)
                       and all(isinstance(item, str) for item in helpers_declared)
                       and set(helpers_declared) == HELPER_TARGETS)
        if (complete and not stamp_valid) or (not complete and helpers_declared is not None):
            raise ValueError('菜单包未带齐机身状态页所需文件；'+FULL_UPGRADE_HINT+'；没有写卡。')
        if menu11:
            # The requires loop above already pinned the forwarder's exact
            # card bytes; here it must exist as a baseline pin at all and be
            # a real regular file (ram-stage refuses linked sources), or the
            # fn panel would fail its start gate on the next boot.
            if FN_FORWARDER not in manifest['requires']:
                raise ValueError('菜单包缺少 Fn 转发脚本基线：'+FN_FORWARDER+'；'+FULL_UPGRADE_HINT+'；没有写卡。')
            forwarder = card_file(card, FN_FORWARDER)
            if not forwarder.is_file() or forwarder.is_symlink():
                raise ValueError('Fn 转发脚本在卡上不可用：'+FN_FORWARDER+'；'+FULL_UPGRADE_HINT+'；没有写卡。')
        staged_path = card_file(card, RUNTIME_LIST)
        if not staged_path.is_file():
            raise ValueError('RAM 资源清单缺失，无法确认仅更新菜单的安全性；'+FULL_UPGRADE_HINT+'；没有写卡。')
        staged_lines = staged_path.read_text(encoding='ascii').splitlines()
        staged = set(staged_lines)
        payload_relative = {name.removeprefix('nx300m-mod/') for name in payload}
        if complete:
            # Strict raw-byte shape, complete packages only: the RAM C
            # verifier requires every line to end in LF (ram_asset_verify.c)
            # and ram-stage's `read -r` drops a final unterminated line and
            # keeps any CR. splitlines() above hides both faults (and splits
            # on VT/FF/\x1c-\x1e), so a list already naming the helpers
            # would pass unchanged and then fail staging after restart.
            staged_bytes = staged_path.read_bytes()
            if staged_bytes and (not staged_bytes.endswith(b'\n')
                                 or any(byte in staged_bytes for byte in b'\r\x0b\x0c\x1c\x1d\x1e')):
                raise ValueError('RAM 资源清单无效，无法补齐机身状态页文件；'+FULL_UPGRADE_HINT+'；没有写卡。')
            if not staged_lines or not CORE_RUNTIME.issubset(staged | payload_relative):
                raise ValueError('RAM 资源清单缺少核心运行文件，无法补齐机身状态页文件；'+FULL_UPGRADE_HINT+'；没有写卡。')
            if len(staged) != len(staged_lines) or any(
                    not valid_runtime_entry(line) for line in staged_lines):
                raise ValueError('RAM 资源清单无效，无法补齐机身状态页文件；'+FULL_UPGRADE_HINT+'；没有写卡。')
            # A listed core file the payload does not replace must already be
            # a real regular file on the card, or RAM staging will refuse the
            # whole runtime after this update writes its restart marker.
            for relative in sorted(CORE_RUNTIME - payload_relative):
                core_asset = card_file(card, 'nx300m-mod/' + relative)
                if not core_asset.is_file() or core_asset.is_symlink():
                    raise ValueError('RAM 清单核心文件在卡上不可用：nx300m-mod/'+relative+'；'+FULL_UPGRADE_HINT+'；没有写卡。')
            # 11-file packages also stage the pinned Fn forwarder (not a
            # payload file): append it when the card list omits it, so the
            # list write — and its rollback — cover the new entry.
            list_required = payload_relative | ({FN_FORWARDER.removeprefix('nx300m-mod/')} if menu11 else set())
            missing_staged = sorted(list_required - staged)
        else:
            if not payload_relative.issubset(staged):
                raise ValueError('RAM 资源清单不匹配；没有写卡。')
            missing_staged = []
        writes = {}
        for name, record in payload.items():
            if not record['asset'].startswith('payload/'):
                raise ValueError('Invalid payload asset')
            data = card_file(BASE, record['asset']).read_bytes()
            if digest(data) != record['sha256']:
                raise ValueError('Package checksum differs: '+name)
            writes[name] = data
        if digest(writes[MENU]) != manifest['menu_sha256']:
            raise ValueError('Package menu checksum differs')
        if FN_MENU in writes and writes[FN_MENU] != writes[MENU]:
            raise ValueError('Normal and Fn menu binaries differ')
        if missing_staged:
            # RAM staging copies only listed files, so appended entries make
            # the shipped helpers reachable after the restart marker. The
            # list is written after the payload files and before RESTART
            # (see write order in main), and rollback restores it wholesale.
            writes[RUNTIME_LIST] = ('\n'.join(staged_lines + missing_staged) + '\n').encode('ascii')
        for name, accepted in manifest['replaces'].items():
            asset = card_file(card, name)
            # null in an accepted list means the file may still be absent
            # (a helper that the checked baseline predates); any other
            # mismatch names an incompatible card baseline, not a partial
            # menu update, so demand the complete upgrade before any write.
            if not asset.is_file() and (asset.exists() or asset.is_symlink()):
                # A directory (or link) at a helper path is not an absent
                # file: null-accepted helpers must not let it masquerade as
                # missing and then fail halfway through the writes.
                raise ValueError('控制文件不是普通文件：'+name+'；没有写卡。当前卡基线无法仅靠菜单升级，'+FULL_UPGRADE_HINT+'。')
            actual = digest(asset.read_bytes()) if asset.is_file() else None
            if not isinstance(accepted, list) or actual not in accepted:
                raise ValueError('控制文件版本不匹配：'+name+'；没有写卡。当前卡基线无法仅靠菜单升级，'+FULL_UPGRADE_HINT+'。')
    writes[RESTART] = ('release-'+manifest['version']+'-'+uuid.uuid4().hex+'\n').encode('ascii')
    return writes


def load_restore(card: Path, backup: Path) -> tuple[dict[str, bytes], set[str]]:
    info = json.loads((backup/'backup.json').read_text(encoding='utf-8'))
    names = set(info['files'])
    supported_targets = names == LEGACY_TARGETS | {FN_MENU} or names.issubset(TARGETS)
    if info.get('schema') != 1 or not LEGACY_TARGETS.issubset(names) or not supported_targets:
        raise ValueError('Unsupported backup')
    writes: dict[str, bytes] = {}
    removes: set[str] = set()
    for name, record in info['files'].items():
        target = card_file(card, name)
        if target.is_file():
            actual = digest(target.read_bytes())
        elif target.exists():
            raise ValueError('更新后文件已改变，不覆盖新的修改：'+name)
        else:
            actual = None
        before_sha256 = record['before_sha256'] if record['existed'] else None
        if actual not in (before_sha256, record['installed_sha256']):
            raise ValueError('更新后文件已改变，不覆盖新的修改：'+name)
        if record['existed']:
            source = backup/'before'/name
            if source.is_symlink() or not source.resolve().is_relative_to(backup.resolve()):
                raise ValueError('Invalid backup source')
            data = source.read_bytes()
            if digest(data) != record['before_sha256']:
                raise ValueError('Backup checksum differs: '+name)
            if actual != record['before_sha256']:
                writes[name] = data
        elif actual is not None:
            removes.add(name)
    # A fresh marker makes the resident RAM launcher reload the restored menu
    # even when an older restart marker had already been consumed before backup.
    writes[RESTART] = ('rollback-'+uuid.uuid4().hex+'\n').encode('ascii')
    removes.discard(RESTART)
    return writes, removes


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--card', type=Path, required=True, help='关机后接入读卡器的卡根目录，如 H:/')
    parser.add_argument('--apply', action='store_true', help='实际写入；默认只检查')
    parser.add_argument('--restore', type=Path, help='本工具生成的备份目录')
    args = parser.parse_args()
    try:
        if args.card.is_symlink():
            raise ValueError('Card root must not be a link')
        card = args.card.resolve(strict=True)
        autoexec = card_file(card, 'autoexec.sh')
        startup = autoexec.read_bytes()
        writes, removes = load_restore(card, args.restore.resolve(strict=True)) if args.restore else (load_update(card), set())
        if not args.apply:
            print('检查通过，未写卡。确认相机已关机，再加 --apply 执行。')
            return 0
        backup_root = BASE/'backups'
        if backup_root.resolve().is_relative_to(card):
            raise ValueError('请将升级包解压到电脑，备份不能放在目标卡上。')
        backup = backup_root/(datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%SZ')+'-'+uuid.uuid4().hex[:8])
        backup.mkdir(parents=True)
        info = {'schema': 1, 'files': {}}
        for name in sorted(writes.keys() | removes):
            target = card_file(card, name)
            old = target.read_bytes() if target.is_file() else None
            if old is not None:
                saved = backup/'before'/name
                saved.parent.mkdir(parents=True, exist_ok=True)
                replace_verified(saved, old)
            info['files'][name] = {'existed': old is not None,
                                   'before_sha256': digest(old) if old is not None else None,
                                   'installed_sha256': digest(writes[name]) if name in writes else None}
        replace_verified(backup/'backup.json', (json.dumps(info, indent=2)+'\n').encode())
        print('备份：'+str(backup), flush=True)
        # On restore, remove files the interrupted update created before
        # publishing restored ones. Always publish the restart request last,
        # and the RAM manifest just before it: every file the manifest newly
        # names must already be on the card. No boot entry or user state is
        # touched.
        for name in sorted(removes):
            card_file(card, name).unlink()
        for name in sorted(writes, key=lambda name: (2 if name == RESTART else 1 if name == RUNTIME_LIST else 0, name)):
            replace_verified(card_file(card, name), writes[name])
        if autoexec.read_bytes() != startup:
            raise OSError('Startup file changed during update')
        print('写入及回读通过。安全弹出卡后装回相机。')
        return 0
    except (OSError, ValueError, KeyError, TypeError) as exc:
        print('失败：'+str(exc))
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
