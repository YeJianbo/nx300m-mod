"""Package native remote, panels and catalogues for an NX300M SD card.

This does not install the start hook, modify firmware, or contact a camera.
"""
from wsl_paths import wsl_path
import argparse
import gzip
import io
import json
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import tarfile
from look_library import LookLibrary
from look_catalog import camera_looks
from lut_table_data import read_tables
from cube_to_d4 import DEFAULT_METHOD, METHODS
from recipe_style import catalogue as recipe_catalogue
from elftools.elf.elffile import ELFFile

PROJECT = Path(__file__).resolve().parents[1]
OUTPUT = PROJECT / 'outputs/deployment/sd-bundle'
SCRIPTS = ('common.sh', 'start.sh', 'stop.sh', 'service.sh', 'panel.sh',
           'mfw-panel.sh', 'mfw-panel-actions.sh', 'mfw-services.sh',
           'lut-boot.sh', 'lut-load.sh', 'lut-cycle.sh', 'lut-panel.sh', 'lut-with-preview.sh',
           'smartfilter-preview.sh', 'smartfilter-probe-collector.sh', 'ipcs-kdd-collector.sh',
           'ram-start.sh', 'mfw-ram-stage.sh', 'firmware-mod-restore.sh', 'mode-dial-restore.sh',
           'animation-restore.sh', 'mfw-interval.sh', 'mfw-interval-power.sh',
           'mfw-rec-key.sh', 'mfw-back-focus-control.sh', 'view-assist.sh', 'shutter-safe-control.sh', 'shutter-safe-restore.sh',
           'auto-iso-control.sh', 'auto-iso-restore.sh',
           'high-iso-nr-control.sh', 'high-iso-nr-restore.sh')
RAM_SCRIPTS = {'ram-start.sh': 'mfw/autoexec-services.sh', 'mfw-ram-stage.sh': 'mfw/ram-stage.sh',
               'mfw-panel.sh': 'mfw/fn-panel.sh', 'mfw-panel-actions.sh': 'mfw/panel-actions.sh',
               'mfw-services.sh': 'mfw/services.sh',
               'lut-boot.sh': 'mfw/lut-boot.sh', 'lut-load.sh': 'mfw/lut-load.sh',
               'lut-cycle.sh': 'mfw/lut-cycle.sh', 'lut-panel.sh': 'mfw/lut-panel.sh',
               'lut-with-preview.sh': 'mfw/lut-with-preview.sh',
               'smartfilter-preview.sh': 'mfw/smartfilter-live-preview.sh',
               'smartfilter-probe-collector.sh': 'mfw/smartfilter-probe-collector.sh',
               'ipcs-kdd-collector.sh': 'mfw/ipcs-kdd-collector.sh',
               'mfw-interval.sh': 'mfw/interval.sh', 'mfw-interval-power.sh': 'mfw/interval_power.sh',
               'mfw-rec-key.sh': 'mfw/rec-key.sh', 'mfw-back-focus-control.sh': 'mfw/back-focus-control.sh',
               'view-assist.sh': 'mfw/view-assist.sh',
               'shutter-safe-control.sh': 'mfw/shutter-safe-control.sh',
               'shutter-safe-restore.sh': 'mfw/shutter-safe-restore.sh',
               'auto-iso-control.sh': 'mfw/auto-iso-control.sh',
               'auto-iso-restore.sh': 'mfw/auto-iso-restore.sh',
               'high-iso-nr-control.sh': 'mfw/high-iso-nr-control.sh',
               'high-iso-nr-restore.sh': 'mfw/high-iso-nr-restore.sh'}
SWITCH_SCRIPTS = (
    'toggle_dial_lock.sh', 'off_toggle_dial_lock.sh',
    'toggle_auto_iso.sh', 'off_toggle_auto_iso.sh',
    'camera_control.sh', 'set_control.sh', 'cycle_shutter_limit.sh', 'switch_mode.sh', 'apply_look.sh', 'gui_exit.sh'
)
MENUS = ('gui_ini.NX300M', 'gui_modes.NX300M', 'gui_looks.NX300M', 'gui_controls.NX300M', 'gui_exposure.NX300M')
PANEL_BINARIES = ('nxui.arm', 'recipe_engine.arm', 'lut_engine.arm', 'body_status_probe.arm')
PANEL_FONT = 'usr/share/fonts/SDIC_GP_US_20120720.ttf'

# Short Custom-key cycling is deliberately smaller than the full in-panel
# catalogue. Favorites still take priority when the user creates them.
CYCLE_IDS = (
    'nx300-fuji-classic-chrome-cxo50', 'nx300-fuji-astia-cxo50',
    'nx300-fuji-eterna-cxo40', 'nx300-fuji-classic-negative-cxo60',
    'blend-metol-portra400-cxo60', 'blend-metol-ektachrome-cxo75',
    'metol-trix400-cxo50', 'metol-velvia50-cxo80',
    'cxo-digital-fujirealaace', 'panasonic-lumix-skin-tone-boost',
    'blend-cxo-teal-orange-cxo60', 'panasonic-lumix-color-harmony',
)


def bake_rgb33(source, direct):
    """Pack an sRGB master in red-fastest order, bound to the installed direct LUT."""
    from nx300m_lut_core import parse_lut_file, resample_lut
    import numpy as np
    table = resample_lut(parse_lut_file(source).lut, 33).table
    if len(direct) != 4380 or not np.isfinite(table).all():
        raise ValueError(f'Invalid bake table: {source}')
    rgb = np.rint(table.clip(0, 1) * 255).astype(np.uint8)
    return direct + rgb.transpose(2, 1, 0, 3).tobytes()


def bundle_looks(root, *, method=DEFAULT_METHOD, complete=False, include_ids=None):
    library = LookLibrary()
    if include_ids is None:
        looks = camera_looks(library, complete=complete)
    else:
        ordered = list(dict.fromkeys(include_ids))
        looks = [library.get(key) for key in ordered]
    if len(looks) > 256:
        raise ValueError('Native LUT catalog supports at most 256 entries')
    rows, ids = [], set()
    # Neutral adjustment base: native identity for preview, exact factory
    # 3D table for the composed Still branch. No creative transform is added.
    from stock_lut import factory_3d_lut
    key='nx300-adjust-base'
    base=root/'looks'/key;base.mkdir(parents=True)
    direct=[]
    for channel in range(3):
        direct.extend(round((r,g,b)[channel]*1023/8) for r in range(9) for g in range(9) for b in range(9))
        direct.append(0)
    (base/'table.d4lut').write_bytes(struct.pack('<2190H',*direct))
    (base/'table-stock3d.d4lut').write_bytes(struct.pack('<2190H',*factory_3d_lut()))
    (base/'look.json').write_text(json.dumps(dict(id=key,label='原图微调',source_kind='builtin-identity',
        input_space='native',native_table='table.d4lut',native_stock_3d_table='table-stock3d.d4lut',
        native_format=dict(grid=9,channels=3,bits=10,bytes=4380)),ensure_ascii=False,indent=2)+'\n',encoding='utf-8')
    # Keep the factory composition table for imports, outside the menu list.
    ids.add(key)
    for look in looks:
        key = look['id']
        if method is not None:
            look = library.ensure_compiled(key, method=method)
        source = library.directory(key)
        if key in ids or source.name != key or library.get(key) != look:
            raise ValueError(f'Ambiguous LUT entry: {key}')
        ids.add(key)
        label = library.label(look['label'])
        if any(ord(c) < 32 or ord(c) == 127 for c in label):
            raise ValueError(f'Control character in LUT label: {key}')
        tables = read_tables(source, look)
        target = root / 'looks' / key
        target.mkdir(parents=True)
        for name, data in tables.items():
            (target / name).write_bytes(data)
        if complete and look.get('input_space') == 'srgb' and (source / 'source.cube').is_file():
            (target / 'bake.rgb33').write_bytes(bake_rgb33(source / 'source.cube', tables['table.d4lut']))
        # Keep portable metadata; local LR profile paths are not runtime inputs.
        metadata = {k: v for k, v in look.items() if k != 'source_path'}
        (target / 'look.json').write_text(json.dumps(metadata, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
        rows.append('|'.join([key, label, *['0'] * 7]) + '\n')
    (root / 'looks.txt').write_text(''.join(rows), encoding='utf-8', newline='\n')
    if complete:
        cycle=set(CYCLE_IDS)
        selected=[row for row in rows if row.split('|',1)[0] in cycle]
        if not selected:
            raise ValueError('Short LUT cycle has no deployed entries')
        (root/'looks-cycle.txt').write_text(''.join(selected),encoding='utf-8',newline='\n')
    return sorted(ids - {'nx300-adjust-base'})


def arm_elf(path):
    header = path.read_bytes()[:20]
    if len(header) != 20 or header[:6] != b'\x7fELF\x01\x01' or struct.unpack_from('<H', header, 18)[0] != 40:
        raise ValueError(f'Expected little-endian ELF32 ARM binary: {path}')
    with path.open('rb') as stream:
        dynamic = ELFFile(stream).get_section_by_name('.dynamic')
        return [tag.needed for tag in dynamic.iter_tags() if tag.entry.d_tag == 'DT_NEEDED'] if dynamic else []


def bundle_panel_assets(root):
    records = recipe_catalogue()
    if not records:
        raise ValueError('Build a nonempty recipe catalogue with tools/build_metol.py')
    shutil.copyfile(PROJECT / 'outputs/metol/recipes.txt', root / 'recipes.txt')
    shutil.copyfile(PROJECT / 'mod/deployment/mfw/lenses.txt', root / 'lenses.txt')
    shutil.copyfile(PROJECT / 'mod/metol/assets/README.md', root / 'REFERENCE_IMAGES.txt')
    for menu in MENUS:
        target = root / menu
        target.write_text((PROJECT / 'mod/deployment' / menu).read_text(encoding='utf-8'), encoding='utf-8', newline='\n')
    for script in SWITCH_SCRIPTS:
        target = root / script
        target.write_text((PROJECT / 'mod/deployment' / script).read_text(encoding='utf-8'), encoding='utf-8', newline='\n')
    target_font_conf = root / 'fonts/fonts.conf.in'
    target_font_conf.parent.mkdir(parents=True, exist_ok=True)
    target_font_conf.write_text((PROJECT / 'mod/deployment/fonts.conf.in').read_text(encoding='utf-8'), encoding='utf-8', newline='\n')
    with tarfile.open(PROJECT / 'work/stock-1.15/rootfs.tar') as stock:
        member = stock.getmember(PANEL_FONT)
        if not member.isfile() or not member.size:
            raise ValueError('Original NX300M panel font is unavailable')
        (root / 'fonts' / Path(PANEL_FONT).name).write_bytes(stock.extractfile(member).read())
    (root / 'fonts/SOURCE.txt').write_text(
        'Original NX300M firmware 1.15 font, copied from work/stock-1.15/rootfs.tar:\n' + PANEL_FONT + '\n',
        encoding='utf-8', newline='\n')
    (root / 'licenses').mkdir()
    for source, name in (('mod/metol/LICENSE', 'metol-AGPL-3.0.txt'),
                         ('mod/metol/ATTRIBUTION.md', 'metol-ATTRIBUTION.md'),
                         ('mod/metol/vendor/nuklear-LICENSE', 'Nuklear-MIT.txt'),
                         ('mod/metol/vendor/jsmn-LICENSE', 'jsmn-MIT.txt')):
        shutil.copyfile(PROJECT / source, root / 'licenses' / name)
    return {'recipes': list(records), 'font': {'stock_source': PANEL_FONT, 'bytes': member.size},
            'font_family': 'SDIC_GP_US', 'native_default': True}


def workspace_gate():
    import os
    gate = subprocess.run([os.sys.executable, str(PROJECT/'tools/check_workspace_size.py')],
                          capture_output=True, text=True)
    if gate.returncode:
        raise SystemExit('Workspace size gate failed:\n' + gate.stdout + gate.stderr)


def build(remote=None, *, lut_method=DEFAULT_METHOD):
    workspace_gate()
    remote = remote or PROJECT / 'outputs/metol/remote/nx-remote-controller.arm'
    web = PROJECT / 'outputs/metol/remote/web_root'
    binaries = (remote, PROJECT / 'outputs/controls/ram-asset-verify/ram_asset_verify.arm',
                PROJECT / 'outputs/controls/mode-dial-x11/mode_dial_x11.arm',
                PROJECT / 'outputs/controls/settings-animation/settings_animation.arm',
                PROJECT / 'outputs/focus-ctl/focus_ctl.arm',
                PROJECT / 'outputs/controls/back-focus-ram/back_focus_ram.arm',
                PROJECT / 'outputs/controls/view-assist/view_assist.arm',
                PROJECT / 'outputs/controls/manual-lens/manual-lens-probe.arm',
                PROJECT / 'outputs/deployment/cs-live-loader/cs_live_loader.arm',
                PROJECT / 'outputs/controls/shutter-safe-ram/shutter_safe_ram.arm',
                PROJECT / 'outputs/controls/auto-iso-ram/auto_iso_ram.arm',
                PROJECT / 'outputs/controls/high-iso-nr-ram/high_iso_nr_ram.arm',
                PROJECT / 'outputs/controls/settings-runtime/settings_runtime.arm',
                PROJECT / 'outputs/deployment/smartfilter-session/smartfilter_loader.arm',
                PROJECT / 'outputs/deployment/smartfilter-session/smartfilter_probe_launcher.arm',
                PROJECT / 'outputs/deployment/lut-live-loader/lut_live_loader.arm',
                *(PROJECT / 'outputs/metol' / name for name in PANEL_BINARIES),
                PROJECT / 'outputs/metol/interval_shutter.arm')
    native_dependencies = {binary.name: arm_elf(binary) for binary in binaries}
    if not (web / 'index.html').is_file():
        raise ValueError('Build the remote web client first with tools/build_remote.py')
    OUTPUT.mkdir(parents=True, exist_ok=True)
    root = OUTPUT / 'nx300m-mod'
    # Only replace this builder's own staging tree; no camera/runtime directory.
    if root.exists():
        if root.is_symlink() or root.resolve().parent != OUTPUT.resolve():
            raise ValueError(f'Unexpected staging path: {root}')
        shutil.rmtree(root)
    (root / 'bin').mkdir(parents=True)
    for name in SCRIPTS:
        source = PROJECT / 'mod/deployment' / RAM_SCRIPTS.get(name, name)
        (root / name).write_text(source.read_text(encoding='utf-8'), encoding='utf-8', newline='\n')
    (root / 'README.md').write_text((PROJECT / 'mod/deployment/README.md').read_text(encoding='utf-8'),
                                   encoding='utf-8', newline='\n')
    for binary in binaries:
        shutil.copyfile(binary, root / 'bin' / binary.name)
    lib_dir = root / 'lib'
    lib_dir.mkdir(parents=True, exist_ok=True)
    fw_mod_so = PROJECT / 'outputs/controls/camera_firmware_mod.so'
    if fw_mod_so.exists():
        shutil.copyfile(fw_mod_so, lib_dir / fw_mod_so.name)
    for source, target in (
        (PROJECT / 'outputs/deployment/smartfilter-session/smartfilter_ram.bin', lib_dir / 'smartfilter_ram.bin'),
        (PROJECT / 'outputs/deployment/lut-live-loader/lut_ram_blob.bin', lib_dir / 'lut_ram_blob.bin'),
        (PROJECT / 'outputs/controls/manual-lens/cs-ram/manual_lens_cs_ram.bin', lib_dir / 'manual_lens_cs_ram.bin'),
    ):
        shutil.copyfile(source, target)
    shutil.copytree(web, root / 'web_root')
    look_ids = bundle_looks(root, method=lut_method)
    panels = bundle_panel_assets(root)
    fn_panel = root / 'fn-panel'
    fn_panel.mkdir(exist_ok=True)
    (fn_panel / 'bin').mkdir(exist_ok=True)
    shutil.copyfile(PROJECT / 'outputs/metol/nxui.arm', fn_panel / 'bin/nxui.arm')
    shutil.copyfile(PROJECT / 'mod/deployment/mfw/fn-gui_mfw.NX300M', fn_panel / 'gui_mfw.NX300M')
    shutil.copyfile(PROJECT / 'mod/deployment/mfw/gui_debug.NX300M', fn_panel / 'gui_debug.NX300M')
    shutil.copyfile(PROJECT / 'mod/deployment/mfw/fn-panel-actions.sh', fn_panel / 'mfw-panel-actions.sh')
    shutil.copyfile(PROJECT / 'mod/deployment/mfw/gui_preview.NX300M', root / 'gui_preview.NX300M')
    shutil.copyfile(PROJECT / 'mod/deployment/mfw/gui_preview.NX300M', fn_panel / 'gui_preview.NX300M')
    runtime_files = sorted(path.relative_to(root).as_posix() for path in root.rglob('*') if path.is_file())
    runtime_files.append('runtime-files.list')
    (root / 'runtime-files.list').write_text(''.join(name + '\n' for name in sorted(runtime_files)),
                                            encoding='ascii', newline='\n')
    inventory = []
    archive = OUTPUT / 'nx300m-mod-sd.tar.gz'
    with archive.open('wb') as stream, gzip.GzipFile(filename='', mode='wb', fileobj=stream, mtime=0) as zipped, tarfile.open(fileobj=zipped, mode='w') as tar:
        for path in sorted(root.rglob('*')):
            relative = path.relative_to(root).as_posix()
            if path.is_symlink():
                raise ValueError(f'Unexpected bundle symlink: {path}')
            is_dir = path.is_dir()
            mode = 0o755 if is_dir or relative in SCRIPTS or relative in SWITCH_SCRIPTS or relative.startswith('bin/') else 0o644
            info = tarfile.TarInfo('nx300m-mod/' + relative)
            info.mode = mode
            if is_dir:
                info.type = tarfile.DIRTYPE
                tar.addfile(info)
            else:
                data = path.read_bytes()
                info.size = len(data)
                tar.addfile(info, io.BytesIO(data))
                inventory.append({'path': relative, 'bytes': len(data), 'mode': oct(mode)})
    report = {'bundle': archive.relative_to(PROJECT).as_posix(), 'root': '/mnt/mmc/nx300m-mod',
              'listen_default': '127.0.0.1:8781', 'services': ['remote'],
              'looks': look_ids, 'lut_compiler_method': lut_method, 'panels': panels, 'native_dependencies': native_dependencies,
              'runtime': {'migrated': True, 'entry': 'ram-start.sh --service',
                          'stage_source': 'mod/deployment/mfw/ram-stage.sh',
                          'root': 'resolved /tmp/nx300m-mfw/runtime on writable executable tmpfs',
                          'state': 'resolved /tmp/nx300m-mfw/state',
                          'parent_app_root': 'unchanged; source/LUT root remains the app launch root',
                          'old_sd_service': 'refuse; no SD fallback or automatic old-process migration'},
              'firmware_modified': False, 'files': inventory}
    (OUTPUT / 'build-report.json').write_text(json.dumps(report, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
    return report


def probe():
    guest_project = wsl_path(PROJECT)
    script = 'cd ' + shlex.quote(guest_project) + ' && exec unshare --mount --net --ipc --pid --fork --mount-proc python3 mod/deployment/probe_lifecycle.py'
    result = subprocess.run(['wsl.exe', '-d', 'Debian', '-u', 'root', '-e', 'sh', '-c', script], capture_output=True, encoding='utf-8', errors='replace')
    (OUTPUT / 'probe.stdout.log').write_text(result.stdout, encoding='utf-8')
    (OUTPUT / 'probe.stderr.log').write_text(result.stderr, encoding='utf-8')
    if result.returncode:
        raise RuntimeError(f'Isolated lifecycle probe exited {result.returncode}:\n{result.stderr[-6000:]}')


def main():
    global OUTPUT
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--probe', action='store_true', help='Run shell lifecycle probes in a fresh WSL PID/mount/network namespace')
    parser.add_argument('--lut-method', choices=METHODS, default=DEFAULT_METHOD)
    parser.add_argument('--output', type=Path, help='Separate staging directory under outputs/ for concurrent integration work')
    args = parser.parse_args()
    if args.output:
        candidate=args.output.resolve()
        if not candidate.is_relative_to((PROJECT/'outputs').resolve()) or candidate==(PROJECT/'outputs').resolve():
            parser.error('--output must be a subdirectory of project outputs/')
        if args.probe:
            parser.error('--output cannot be combined with the existing fixed-path lifecycle probe')
        OUTPUT=candidate
    report = build(lut_method=args.lut_method)
    if args.probe:
        probe()
    print(f"SD bundle built: {report['bundle']} ({len(report['files'])} files)")


if __name__ == '__main__':
    main()
