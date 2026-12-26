"""Keep complete SD, first-install and upgrade payloads on the deployed code."""
import hashlib
import json
from pathlib import Path, PurePosixPath

from installer_backend import BACKEND_FILES, verify_backend
from manual_lens_wifi_payload import verify_wifi_payload


PREFIX = 'nx300m-mod/'
DIAL_RUNTIME = {
    'bin/mode_dial_x11.arm': 'outputs/controls/mode-dial-x11/mode_dial_x11.arm',
    'bin/settings_animation.arm': 'outputs/controls/settings-animation/settings_animation.arm',
    'mode-dial-restore.sh': 'mod/deployment/mode-dial-restore.sh',
    'animation-restore.sh': 'mod/deployment/animation-restore.sh',
}
USER_FILES = {PREFIX + name for name in ('looks.txt', 'looks-cycle.txt', 'lenses.txt')}


def verify_menu_sources(root):
    """Reject a menu binary that predates any current menu/runtime source."""
    menu = root / 'outputs/metol/nxui.arm'
    if not menu.is_file():
        raise ValueError('最新菜单程序缺失：outputs/metol/nxui.arm')
    candidates = []
    metol = root / 'mod/metol'
    if metol.is_dir():
        candidates.extend(path for path in metol.rglob('*')
                          if path.is_file() and path.suffix in ('.c', '.h'))
    candidates.extend(root / 'runtime' / name for name in (
        'nx_texture_jpeg.c', 'nx_texture_jpeg.h', 'nx_texture.h',
        'jpeg_cpu_adapter.c', 'jpeg_cpu_adapter.h'))
    source_paths = [path for path in candidates if path.is_file()]
    if not source_paths:
        raise ValueError('未找到菜单源码，无法确认 nxui.arm 与当前源码一致。')
    stale = [str(path.relative_to(root)) for path in source_paths
             if path.stat().st_mtime_ns > menu.stat().st_mtime_ns]
    if stale:
        raise ValueError('菜单程序晚于当前源码，必须重新运行 tools/build_metol.py。'
                         + stale[0])


def is_core(name):
    return name not in USER_FILES and not name.startswith(PREFIX + 'looks/')


def deployed_overlay(root):
    """Promote the latest checked standard runtime into the first-install payload."""
    import lut_build_contract
    lut_build_contract.require(root / 'outputs/metol/lut_engine.arm', root / 'outputs/metol/lut-build-report.json')
    lut_build_contract.require(root / 'outputs/deployment/lut-live-loader/lut_live_loader.arm',
                               root / 'outputs/deployment/lut-live-loader/lut-build-report.json')
    menu = root / 'outputs/metol/nxui.arm'
    probe_path = root / 'outputs/performance/panel-control-prep/report.json'
    if probe_path.is_file():
        probe = json.loads(probe_path.read_text(encoding='utf-8'))
        if not probe.get('passed') or not probe.get('private_vms_stopped'):
            raise ValueError('启动与面板 ARM 回归未完成。')
        checked = probe['source_sha256']
        for name, expected in checked.items():
            if hashlib.sha256((root / name).read_bytes()).hexdigest() != expected:
                raise ValueError('发布文件与本轮 ARM 回归不一致：' + name)
        if checked.get('outputs/metol/nxui.arm') != hashlib.sha256(menu.read_bytes()).hexdigest():
            raise ValueError('菜单缺少本轮 ARM 验证记录。')
    else:
        verify_menu_sources(root)
    session = root / 'outputs/deployment/smartfilter-session'
    for name in ('smartfilter_ram.bin', 'smartfilter_loader.arm', 'smartfilter_probe_launcher.arm'):
        if not (session / name).is_file():
            raise ValueError('最新 Session 后端产物缺失：' + name)
    report_path = session / 'ram-build-report.json'
    if not report_path.is_file():
        raise ValueError('缺少 Session 后端构建报告：' + str(report_path))
    build = json.loads(report_path.read_text(encoding='utf-8'))
    if build.get('build_exit_code') != 0 or not isinstance(build.get('build'), int) or build['build'] <= 0:
        raise ValueError('Session 后端构建报告无效。')
    sources = {
        **{PREFIX + name: path for name, path in DIAL_RUNTIME.items()},
        PREFIX + 'firmware-mod-restore.sh': 'mod/deployment/firmware-mod-restore.sh',
        PREFIX + 'fn-panel/mfw-panel-actions.sh': 'mod/deployment/mfw/fn-panel-actions.sh',
        PREFIX + 'start.sh': 'mod/deployment/start.sh',
        PREFIX + 'common.sh': 'mod/deployment/common.sh',
        PREFIX + 'stop.sh': 'mod/deployment/stop.sh',
        PREFIX + 'service.sh': 'mod/deployment/service.sh',
        PREFIX + 'camera_control.sh': 'mod/deployment/camera_control.sh',
        PREFIX + 'nxmod-ondemand.sh': 'mod/deployment/mfw/nxmod-ondemand.sh',
        PREFIX + 'nxmod-menu-loader.sh': 'mod/deployment/mfw/nxmod-menu-loader.sh',
        PREFIX + 'hotspot.sh': 'mod/deployment/mfw/hotspot.sh',
        PREFIX + 'telnet_toggle.sh': 'mod/deployment/mfw/telnet_toggle.sh',
        PREFIX + 'lut-boot.sh': 'mod/deployment/mfw/lut-boot.sh',
        PREFIX + 'lut-load.sh': 'mod/deployment/mfw/lut-load.sh',
        PREFIX + 'lut-cycle.sh': 'mod/deployment/mfw/lut-cycle.sh',
        PREFIX + 'lut-with-preview.sh': 'mod/deployment/mfw/lut-with-preview.sh',
        PREFIX + 'lut-panel.sh': 'mod/deployment/mfw/lut-panel.sh',
        PREFIX + 'mfw-panel.sh': 'mod/deployment/mfw/fn-panel.sh',
        # Shipped mfw-panel.sh is fn-panel.sh, which runs nxui with
        # --root $ROOT/fn-panel: the fn-panel copies are the menus that
        # actually open, so ship explicit fn-panel counterparts of both
        # home/debug menus alongside the top-level ones.
        PREFIX + 'gui_mfw.NX300M': 'mod/deployment/mfw/gui_mfw.NX300M',
        PREFIX + 'fn-panel/gui_mfw.NX300M': 'mod/deployment/mfw/fn-gui_mfw.NX300M',
        PREFIX + 'gui_debug.NX300M': 'mod/deployment/mfw/gui_debug.NX300M',
        PREFIX + 'fn-panel/gui_debug.NX300M': 'mod/deployment/mfw/gui_debug.NX300M',
        PREFIX + 'bin/ram_asset_verify.arm': 'outputs/controls/ram-asset-verify/ram_asset_verify.arm',
        PREFIX + 'mfw-ram-stage.sh': 'mod/deployment/mfw/ram-stage.sh',
        PREFIX + 'bin/nx-remote-controller.arm': 'outputs/metol/remote/nx-remote-controller.arm',
        PREFIX + 'web_root/index.html': 'outputs/metol/remote/web_root/index.html',
        PREFIX + 'bin/nxui.arm': menu,
        PREFIX + 'fn-panel/bin/nxui.arm': menu,
        PREFIX + 'bin/body_status_probe.arm': 'outputs/metol/body_status_probe.arm',
        # Feature payloads dispatched by mfw-panel-actions.sh. The menu-only
        # upgrade keeps its old format and does not carry these; they ship
        # only with the complete bundle (I01/I02 interval + keep-awake,
        # K01/K02/K03 REC/focus, N01 high-ISO NR, V01-V05 view assist,
        # E02 shutter-safe RAM path, E01 Auto ISO RAM path).
        PREFIX + 'mfw-interval.sh': 'mod/deployment/mfw/interval.sh',
        PREFIX + 'mfw-interval-power.sh': 'mod/deployment/mfw/interval_power.sh',
        PREFIX + 'bin/interval_shutter.arm': 'outputs/metol/interval_shutter.arm',
        PREFIX + 'mfw-rec-key.sh': 'mod/deployment/mfw/rec-key.sh',
        PREFIX + 'bin/focus_ctl.arm': 'outputs/focus-ctl/focus_ctl.arm',
        PREFIX + 'mfw-back-focus-control.sh': 'mod/deployment/mfw/back-focus-control.sh',
        PREFIX + 'bin/back_focus_ram.arm': 'outputs/controls/back-focus-ram/back_focus_ram.arm',
        PREFIX + 'view-assist.sh': 'mod/deployment/mfw/view-assist.sh',
        PREFIX + 'bin/view_assist.arm': 'outputs/controls/view-assist/view_assist.arm',
        PREFIX + 'bin/manual-lens-probe.arm': 'outputs/controls/manual-lens/manual-lens-probe.arm',
        PREFIX + 'bin/cs_live_loader.arm': 'outputs/deployment/cs-live-loader/cs_live_loader.arm',
        PREFIX + 'lib/manual_lens_cs_ram.bin': 'outputs/controls/manual-lens/cs-ram/manual_lens_cs_ram.bin',
        PREFIX + 'shutter-safe-control.sh': 'mod/deployment/mfw/shutter-safe-control.sh',
        PREFIX + 'shutter-safe-restore.sh': 'mod/deployment/mfw/shutter-safe-restore.sh',
        PREFIX + 'bin/shutter_safe_ram.arm': 'outputs/controls/shutter-safe-ram/shutter_safe_ram.arm',
        PREFIX + 'auto-iso-control.sh': 'mod/deployment/mfw/auto-iso-control.sh',
        PREFIX + 'auto-iso-restore.sh': 'mod/deployment/mfw/auto-iso-restore.sh',
        PREFIX + 'bin/auto_iso_ram.arm': 'outputs/controls/auto-iso-ram/auto_iso_ram.arm',
        PREFIX + 'high-iso-nr-control.sh': 'mod/deployment/mfw/high-iso-nr-control.sh',
        PREFIX + 'high-iso-nr-restore.sh': 'mod/deployment/mfw/high-iso-nr-restore.sh',
        PREFIX + 'bin/high_iso_nr_ram.arm': 'outputs/controls/high-iso-nr-ram/high_iso_nr_ram.arm',
        PREFIX + 'bin/lut_engine.arm': 'outputs/metol/lut_engine.arm',
        PREFIX + 'bin/lut_live_loader.arm': 'outputs/deployment/lut-live-loader/lut_live_loader.arm',
        PREFIX + 'lib/lut_ram_blob.bin': 'outputs/deployment/lut-live-loader/lut_ram_blob.bin',
        PREFIX + 'bin/settings_runtime.arm': 'outputs/controls/settings-runtime/settings_runtime.arm',
        PREFIX + 'bin/smartfilter_loader.arm': 'outputs/deployment/smartfilter-session/smartfilter_loader.arm',
        PREFIX + 'bin/smartfilter_probe_launcher.arm': 'outputs/deployment/smartfilter-session/smartfilter_probe_launcher.arm',
        PREFIX + 'lib/smartfilter_ram.bin': 'outputs/deployment/smartfilter-session/smartfilter_ram.bin',
        PREFIX + 'ipcs-diagnostic/bin/smartfilter_loader.arm': 'outputs/deployment/smartfilter-session/smartfilter_loader.arm',
        PREFIX + 'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'outputs/deployment/smartfilter-session/smartfilter_probe_launcher.arm',
        PREFIX + 'ipcs-diagnostic/lib/smartfilter_ram.bin': 'outputs/deployment/smartfilter-session/smartfilter_ram.bin',
        PREFIX + 'smartfilter-probe-collector.sh': 'mod/deployment/mfw/smartfilter-probe-collector.sh',
        PREFIX + 'ipcs-kdd-collector.sh': 'mod/deployment/mfw/ipcs-kdd-collector.sh',
        PREFIX + 'smartfilter-preview.sh': 'mod/deployment/mfw/smartfilter-live-preview.sh',
        PREFIX + 'gui_preview.NX300M': 'mod/deployment/mfw/gui_preview.NX300M',
        PREFIX + 'fn-panel/gui_preview.NX300M': 'mod/deployment/mfw/gui_preview.NX300M',
        PREFIX + 'mfw-panel-actions.sh': 'mod/deployment/mfw/panel-actions.sh',
        PREFIX + 'mfw-services.sh': 'mod/deployment/mfw/services.sh',
        PREFIX + 'logs-export.sh': 'mod/deployment/mfw/logs-export.sh',
    }
    web_root = root / 'outputs/metol/remote/web_root'
    if not (web_root / 'index.html').is_file():
        raise ValueError('远程网页资源缺失：outputs/metol/remote/web_root/index.html')
    for path in sorted(web_root.rglob('*')):
        if path.is_symlink():
            raise ValueError('远程网页资源包含符号链接：' + str(path))
        if path.is_file():
            sources[PREFIX + 'web_root/' + path.relative_to(web_root).as_posix()] = path
    files = {}
    for name, source in sources.items():
        path = source if isinstance(source, Path) else root / source
        if not path.is_file():
            raise ValueError('最新运行文件缺失：' + name)
        data = path.read_bytes()
        files[name] = data
    return files


def verify_complete(read, *, allow_stock_wifi=False, backend_files=None, backend_profile=None):
    """Check the actual runtime closure, including the separate Wi-Fi entry."""
    backend = verify_backend(read, backend_files, backend_profile)
    wifi = verify_wifi_payload(read, allow_stock=allow_stock_wifi)
    runtime = read(PREFIX + 'runtime-files.list').decode('ascii').splitlines()
    required = {
        *DIAL_RUNTIME,
        'bin/nxui.arm', 'fn-panel/bin/nxui.arm', 'bin/body_status_probe.arm', 'bin/lut_engine.arm', 'bin/lut_live_loader.arm',
        'bin/nx-remote-controller.arm', 'bin/ram_asset_verify.arm', 'lib/lut_ram_blob.bin',
        'bin/settings_runtime.arm',
        'bin/smartfilter_loader.arm', 'bin/smartfilter_probe_launcher.arm', 'lib/smartfilter_ram.bin',
        'ipcs-diagnostic/bin/smartfilter_loader.arm',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm',
        'ipcs-diagnostic/lib/smartfilter_ram.bin',
        'smartfilter-probe-collector.sh', 'ipcs-kdd-collector.sh',
        'gui_preview.NX300M', 'fn-panel/gui_preview.NX300M',
        'mfw-ram-stage.sh', 'mfw-services.sh', 'mfw-panel.sh', 'mfw-panel-actions.sh',
        'firmware-mod-restore.sh', 'shutter-safe-restore.sh', 'auto-iso-restore.sh', 'high-iso-nr-restore.sh',
        'common.sh', 'start.sh', 'stop.sh', 'service.sh', 'lut-boot.sh', 'lut-load.sh',
        'camera_control.sh', 'nxmod-ondemand.sh', 'nxmod-menu-loader.sh', 'hotspot.sh', 'telnet_toggle.sh',
        'lut-panel.sh', 'fonts/mfw-font.charset', 'gui_mfw.NX300M', 'web_root/index.html',
        'fn-panel/gui_mfw.NX300M', 'gui_debug.NX300M', 'fn-panel/gui_debug.NX300M', 'fn-panel/mfw-panel-actions.sh',
        'mfw-interval.sh', 'mfw-interval-power.sh', 'bin/interval_shutter.arm',
        'mfw-rec-key.sh', 'bin/focus_ctl.arm', 'mfw-back-focus-control.sh', 'bin/back_focus_ram.arm',
        'view-assist.sh', 'bin/view_assist.arm',
        'bin/manual-lens-probe.arm',
        'bin/cs_live_loader.arm',
        'lib/manual_lens_cs_ram.bin',
        'shutter-safe-control.sh', 'bin/shutter_safe_ram.arm',
        'auto-iso-control.sh', 'bin/auto_iso_ram.arm',
        'high-iso-nr-control.sh', 'bin/high_iso_nr_ram.arm',
    }
    if not required.issubset(runtime):
        raise ValueError('完整运行清单缺少：' + ', '.join(sorted(required - set(runtime))))
    try:
        entry = read('autoexec.sh')
        if b'"$lens/autoexec-wifi.sh"' not in entry or b'"$service/mfw-service-entry.sh"' not in entry:
            raise ValueError('根启动入口没有接通无线补丁及 MOD 服务。')
        read(PREFIX + 'mfw-service-entry.sh')
        for name in runtime:
            path = PurePosixPath(name)
            if not name or path.is_absolute() or '..' in path.parts or '\\' in name or ':' in name:
                raise ValueError('运行清单路径无效：' + name)
            read(PREFIX + name)
    except (KeyError, FileNotFoundError) as exc:
        raise ValueError('完整运行资源缺失：' + str(exc)) from exc
    if read(PREFIX + 'bin/nxui.arm') != read(PREFIX + 'fn-panel/bin/nxui.arm'):
        raise ValueError('两个菜单程序版本不同。')
    return {'backend': backend, 'manual_lens_wifi': wifi, 'runtime_files': len(runtime)}
