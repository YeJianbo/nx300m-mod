"""Export a source-only, privacy-filtered snapshot without touching local assets.

This tool never creates a remote repository or pushes commits. Inspect its local
report and exported files before uploading. Source licensing is preserved per
component; firmware and externally derived look data are deliberately omitted.
"""
from __future__ import annotations

import argparse
import io
import json
import os
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
SOURCE_DIRS = ('docs', 'runtime', 'tools', 'mod/metol', 'mod/deployment',
               'mod/nxconnect', 'looks/nx300-hard-mono')
SKIP_DIRS = {'.git', '.gradle', '.kotlin', '.cxx', '.idea', '.vscode',
             '__pycache__', 'build', 'target', 'node_modules', '_host',
             'upstream-rquickshare', 'images', 'captures'}
SKIP_NAMES = {'local.properties', 'keystore.properties', 'project.local.json',
              '.DS_Store', 'Thumbs.db', 'desktop.ini'}
RETIRED_QUICKSHARE_TOOLS = {
    'quickshare_build.py', 'quickshare_kernel.py', 'quickshare_link.py',
    'quickshare_phone_test.py', 'quickshare_rustc.py',
}
ONEOFF_ANDROID_PATCHERS = {
    'add_color_studio_entry.py', 'generate_exposure_settings_dialog.py',
    'update_viewer_activity.py', 'update_zoom_image_view.py',
}
ONEOFF_PHOTO_BATCH_TOOLS = {
    'dump_1116_manifest.py', 'dump_1116_previews.py',
    'export_1116_previews.py', 'export_1116_review.py',
    'make_1116_contact.py', 'make_sample_catalog.py',
    'preview_1116.py', 'render_rainy_botanical_garden.py',
    'resize_1116_priority.py',
}
ONEOFF_LIGHTROOM_TOOLS = {
    'build_143_lightroom.py', 'build_camera_favorites_left_panel.py',
    'build_camera_favorites_lightroom.py', 'build_camera_favorites_lr.py',
    'build_camera_favorites_params.py', 'build_full_lightroom_presets.py',
    'build_full_lightroom_v2.py', 'build_lightroom_nested_presets.py',
    'build_lightroom_parametric_presets.py', 'build_lr_template_looks.py',
    'build_official_cube_to_xmp.py', 'build_supplement_lightroom_profiles.py',
    'clone_working_lr_presets.py', 'convert_lr_presets_to_normal.py',
    'fix_lightroom_look_compat.py', 'install_develop_presets.py',
    'install_supplement_lightroom.py', 'wrap_lut_in_lightroom_look.py',
}
ONEOFF_CURATION_REVIEW_TOOLS = {
    'analyze_lut_overlap.py', 'apply_camera_curation.py',
    'audit_ricoh_looks.py', 'audit_selected_native_precision.py',
    'build_curated_camera_palette.py', 'build_film_luts_reference_review.py',
    'build_lut_selection_review.py', 'build_ricoh_blue_candidate.py',
    'compare_ricoh_blue_candidate.py', 'deploy_curated_cc_card.py',
    'import_local_looks.py', 'import_personal_lut_profiles.py',
    'import_remaining_lumix_luts.py', 'make_all_cxo_selection.py',
    'package_current_58_luts.py', 'refine_classic_chrome_candidate.py',
    'render_camera_overlap_candidates.py', 'render_current_overlap_review.py',
    'render_ektachrome_candidate_comparison.py', 'render_film_luts_reference.py',
    'render_remaining_shortlist.py', 'review_all_luts.py',
    'review_unshortlisted_styles.py',
}
# Offline reverse-engineering evidence and one-off comparison scripts.
INTERNAL_REVERSE_TOOLS = {
    'analyze_capture_color.py', 'analyze_capture_core.py',
    'analyze_capture_geometry.py', 'analyze_ipcm_general.py',
    'analyze_ipcm_preview_fit.py', 'analyze_ricoh_sky_roi.py',
    'analyze_stock_crash.py', 'audit_ipcm_preview.py',
    'build_cxo_full_review.py', 'capture_status.py',
    'compare_capture_raw.py', 'deployment_inventory.py',
    'diagnose_quickshare_private_network.py', 'disassemble_stock.py',
    'inspect_capture_association.py', 'inspect_capture_matrix.py',
    'inspect_edge_abi.py', 'inspect_firmware.py',
    'inspect_ipcm_frame.py', 'inspect_ipcm_pcse.py',
    'inspect_ipcm_tonal.py', 'inspect_ipcs_clients.py',
    'inspect_ipcs_session.py', 'inspect_isp_color_domain.py',
    'inspect_jpeg_decode.py', 'inspect_keymap.py',
    'inspect_lr_table_headers.py', 'inspect_lut.py',
    'inspect_mode_context.py', 'inspect_mode_enums.py',
    'inspect_native_style_pipeline.py', 'inspect_nx500_contrast.py',
    'inspect_nx500_modes.py', 'inspect_nx500_rgb.py',
    'inspect_nx500_sharpness.py', 'inspect_pp_cs_cache.py',
    'inspect_raw_burst.py', 'inspect_rgb_target.py',
    'inspect_runtime_interfaces.py', 'inspect_smartfilter_lut.py',
    'inspect_smartfilter_pipeline.py', 'inspect_stock_ums_source.py',
    'inspect_ycc_abi.py', 'ipcs_trace_preflight.sh',
    'probe_capture_color.py',
}
SKIP_TOOLS = ({
    'inspect_codex_sessions.py', 'parse_transcript.py',
    'filter_prompts.py', 'search_iso_keywords.py',
    'inspect_lr_favorites.py', 'render_botanical_garden_rain.py',
} | RETIRED_QUICKSHARE_TOOLS | ONEOFF_ANDROID_PATCHERS
  | ONEOFF_PHOTO_BATCH_TOOLS | ONEOFF_LIGHTROOM_TOOLS
  | ONEOFF_CURATION_REVIEW_TOOLS | INTERNAL_REVERSE_TOOLS)
PROCESS_DOC_PREFIXES = (
    'ACCEPTANCE_', 'AGENT_HANDOFF_', 'AGENT_WORKLOG_', 'BOOT_CALLER_ANALYSIS_',
    'CARD_DEPLOY_', 'DEPLOY_READY_', 'DEVICE_FEEDBACK_', 'DEVICE_STATUS_',
    'FINAL_SIMULATOR_OPTIMIZATION_CLOSURE_', 'FIXES_', 'IDLE_TASK_', 'ISSUES_',
    'LUT_OFF_INVESTIGATION_', 'NIGHT_', 'NXCONNECT_CONNECTION_STATUS_',
    'OPTIMIZATION_ROADMAP_', 'OVERNIGHT_', 'PI_TASK_', 'PI_WORKLOG_',
    'REVIEW_RESPONSE_', 'SETTINGS_DEPLOYMENT_',
    'SIMULATOR_OPTIMIZATION_TASK_', 'TASK_', 'ZCODE_TASK_', 'ZCODE_WORKLOG_',
)
PUBLIC_DOCS = {
    'ARM_VM.md', 'DELIVERY.md', 'INSTALL.md', 'IPCS_SESSION.md', 'LOOKS.md',
    'LUT_CALIBRATION.md', 'LUT_IN_CAMERA_BLEND.md', 'LUT_MOD.md',
    'LUT_ON_CAMERA_TEST.md', 'LUT_PANEL.md', 'MANUAL_LENSES.md',
    'MFW_SERVICES.md', 'NXCONNECT.md', 'QUICKSHARE.md', 'REMOTE.md',
    'RISKS_AND_RIGHTS.md', 'USER_GUIDE.md', 'WINDOWS_INSTALLER_PUBLIC.md',
}
TEXT_EXTS = {'.py', '.c', '.h', '.inc', '.cc', '.cpp', '.cxx', '.hpp', '.cmake', '.ld', '.sh', '.ps1', '.md', '.txt', '.json',
             '.xml', '.kt', '.java', '.kts', '.properties', '.toml', '.lock',
             '.yaml', '.yml', '.html', '.css', '.js', '.ts', '.proto', '.in',
             '.bat', '.pro', '.nx300m', '.cube', '.d4lut', '.rs'}
BINARY_ASSETS = {
    'mod/metol/assets/lut-reference.png',
    'mod/metol/assets/lut-reference-landscape.png',
    'mod/metol/assets/lut-reference-street.png',
    'mod/metol/assets/lut-reference-night.png',
    'mod/nxconnect/NXConnect/gradle/wrapper/gradle-wrapper.jar',
    'mod/nxconnect/NXConnect/app/src/main/res/drawable-nodpi/home_device_photo.jpg',
    'mod/nxconnect/NXConnect/app/src/main/res/drawable-nodpi/home_device_cutout.png',
    'mod/nxconnect/NXConnect/app/src/main/res/drawable-nodpi/img_empty_gallery.png',
    'looks/nx300-hard-mono/table.d4lut',
    'looks/nx300-hard-mono/table-stock3d.d4lut',
}
SECRETS = re.compile(
    r'-----BEGIN (?:RSA |EC |OPENSSH |DSA )?PRIVATE KEY-----|'
    r'gh[pousr]_[A-Za-z0-9_]{25,}|github_pat_[A-Za-z0-9_]{25,}|'
    r'AIza[A-Za-z0-9_-]{30,}|AKIA[A-Z0-9]{16}|sk-[A-Za-z0-9_-]{25,}')


def allowed(p: Path) -> bool:
    rel = p.relative_to(ROOT)
    # This directory is a generated local probe run (C, shell and ARM output).
    # The reusable entry point is tools/probe_state_exit_acceptance.py.
    if rel.parts[:2] == ('tools', 'state-exit'):
        return False
    if SKIP_DIRS.intersection(rel.parts) or p.name in SKIP_NAMES:
        return False
    if p.is_symlink() or p.suffix.lower() in {'.jks', '.keystore', '.pem', '.key', '.log'}:
        return False
    if rel.as_posix() in BINARY_ASSETS:
        return True
    if rel.parts[0] == 'tools' and (p.suffix not in {'.py', '.c', '.sh', '.ps1'} or p.name in SKIP_TOOLS):
        return False
    if rel.parts[:2] == ('docs', 'releases'):
        return False
    if len(rel.parts) == 2 and rel.parts[0] == 'docs':
        return p.name in PUBLIC_DOCS
    if rel.as_posix() in {'docs/NX300_UPSTREAM_LUT_REVIEW.md',
                          'mod/nxconnect/tools/publish.ps1'}:
        return False
    if p.name in {'README.md', '.gitignore', '.gitattributes'}:
        # Use current integration descriptions instead of the old app landing page.
        if rel.as_posix() == 'mod/nxconnect/README.md':
            return False
    return (p.suffix.lower() in TEXT_EXTS or
            p.name in {'LICENSE', 'LICENSE.CDDL', 'LICENSE.LGPL', 'COPYRIGHT', 'NOTICE', 'jsmn-LICENSE', 'gradlew',
                       '.gitignore', '.gitattributes', 'launch-profile',
                       'nx300m-camera-launch'})


def private_values() -> list[str]:
    # Read identifiers for negative matching only. They are never written to
    # the exported repository, manifest, terminal or report.
    values = [os.environ.get('USERNAME', ''), str(ROOT), str(Path.home())]
    signing = ROOT / 'mod/nxconnect/NXConnect/keystore.properties'
    if signing.exists():
        for line in signing.read_text('utf-8-sig').splitlines():
            if '=' in line and line.split('=', 1)[0].strip() in {'storePassword', 'keyPassword'}:
                values.append(line.split('=', 1)[1].strip())
    docs = '\n'.join(p.read_text('utf-8-sig') for p in (ROOT / 'docs').glob('*.md'))
    values += re.findall(r'card-([0-9A-Fa-f]{8})\b', docs)
    return sorted({v for v in values if len(v) >= 6}, key=len, reverse=True)


def sanitize(text: str, identifiers: list[str], *, preserve_patterns: bool = False) -> str:
    # The public repository owner is also the local Windows username. Keep
    # working documentation/source links while still redacting local paths.
    text = text.replace('https://github.com/YeJianbo/nx300m-mod', 'https://github.com/YeJianbo/nx300m-mod')
    # Keep project-relative examples and remove the developer's directory tree.
    for root in {str(ROOT), ROOT.as_posix(), str(ROOT).replace('\\', '\\\\')}:
        text = text.replace(root, '.')
    # This exporter contains the matching expressions themselves. Keep those
    # expressions intact when exporting it; redact only actual identifiers.
    if not preserve_patterns:
        text = re.sub(r'(?i)&\s*[\"\']?[A-Z]:[/\\]+conda[/\\]+envs[/\\]+nx300m-mod[/\\]+python\.exe[\"\']?',
                      'python', text)
        text = re.sub(r'(?i)[A-Z]:[/\\]+Adobe[/\\]+LR[/\\]+Adobe Lightroom Classic',
                      './local/lightroom', text)
        text = re.sub(r'(?i)[A-Z]:[/\\]+User[/\\]+[^\r\n`\"\']+',
                      './local/private-reference', text)
        text = re.sub(r'(?i)[A-Z]:[/\\]+codex[/\\]+project[/\\]+[0-9-]+[/\\]+[^\s`\"\']+',
                      './local/reference-project', text)
        text = re.sub(r'(?i)(?:[A-Z]:[/\\]+Users[/\\]+|/home/)(?!root(?:[/\\]|\b))[^/\\\s\"\'`]+',
                      './local/developer', text)
    for value in identifiers:
        for variant in {value, value.replace('\\', '/'), value.replace('\\', '\\\\')}:
            text = re.sub(re.escape(variant), lambda _: 'LOCAL_REDACTED', text, flags=re.I)
    # Replace hardware-looking example MACs consistently across docs and tests.
    # Locally administered and broadcast addresses are already synthetic.
    mapping = {
        '02:30:0d:00:00:01': '02:30:0d:00:00:01',
        '02:30:0d:00:00:02': '02:30:0d:00:00:02',
        '02300d000001': '02300d000001', '02300d000002': '02300d000002',
    }
    for value, replacement in mapping.items():
        text = re.sub(re.escape(value), replacement, text, flags=re.I)
    # Uploaded phone screenshots and captures do not belong in the source snapshot.
    if not preserve_patterns:
        text = re.sub(r'<img\b[^>]*>', '', text, flags=re.I)
        text = re.sub(r'!\[[^\]]*\]\([^\n)]*\)', '', text)
        text = re.sub(r'https://github\.com/user-attachments/[^\s)\"<>]+', '[image omitted]', text)
    return text.replace('https://github.com/YeJianbo/nx300m-mod', 'https://github.com/YeJianbo/nx300m-mod')


def image_without_metadata(data: bytes, suffix: str) -> bytes:
    if suffix == '.jpg':
        # Remove EXIF/XMP/IPTC/comments while preserving JPEG scan data exactly.
        out = bytearray(data[:2]); at = 2
        if data[:2] != b'\xff\xd8':
            raise ValueError('Invalid JPEG asset')
        while at < len(data):
            if data[at] != 255:
                raise ValueError('Invalid JPEG marker')
            start = at
            while data[at] == 255:
                at += 1
            marker = data[at]; at += 1
            if marker == 0xda:
                out.extend(data[start:]); return bytes(out)
            size = int.from_bytes(data[at:at+2], 'big')
            if size < 2 or at + size > len(data):
                raise ValueError('Invalid JPEG segment')
            if marker not in {0xe1, 0xed, 0xfe}:
                out.extend(data[start:at+size])
            at += size
        raise ValueError('JPEG has no scan')
    from PIL import Image
    with Image.open(io.BytesIO(data)) as im:
        pixels = im.copy()
        pixels.info.clear()
        output = io.BytesIO()
        pixels.save(output, format='PNG')
        return output.getvalue()


def audit(directory: Path, identifiers: list[str]) -> dict:
    issues = []; count = 0; total = 0; python_count = 0
    for p in sorted(directory.rglob('*')):
        if not p.is_file() or '.git' in p.relative_to(directory).parts:
            continue
        rel = p.relative_to(directory).as_posix(); data = p.read_bytes()
        count += 1; total += len(data)
        if p.name in SKIP_NAMES or p.suffix.lower() in {'.jks', '.keystore', '.pem', '.key', '.log'}:
            issues.append({'file': rel, 'kind': 'excluded-file'})
        if rel in BINARY_ASSETS:
            continue
        try:
            text = data.decode('utf-8-sig')
        except UnicodeError:
            issues.append({'file': rel, 'kind': 'unexpected-binary'}); continue
        if SECRETS.search(text):
            issues.append({'file': rel, 'kind': 'secret-pattern'})
        private_text = text.replace('https://github.com/YeJianbo/nx300m-mod', '')
        if any(v.lower() in private_text.lower() for v in identifiers):
            issues.append({'file': rel, 'kind': 'local-identifier'})
        private_session_pattern = r'\.' + 'codex-' + r'mobile-control|codex[/\\]+sessions'
        if re.search(private_session_pattern, text, re.I):
            issues.append({'file': rel, 'kind': 'private-session-reference'})
        if p.suffix == '.py':
            try:
                compile(data, rel, 'exec'); python_count += 1
            except (SyntaxError, ValueError) as exc:
                issues.append({'file': rel, 'kind': 'python-syntax',
                               'line': getattr(exc, 'lineno', None)})
    return {'files': count, 'bytes': total, 'python_syntax_checked': python_count,
            'issues': issues, 'passed': not issues}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--destination', type=Path, required=True)
    parser.add_argument('--audit-only', action='store_true')
    args = parser.parse_args()
    target = args.destination.resolve()
    identifiers = private_values()
    if not args.audit_only and (target == ROOT or ROOT in target.parents and not target.is_relative_to(ROOT / 'outputs/github-source')):
        parser.error('Use a separate export directory; local source is never rewritten')
    if not args.audit_only:
        if target.exists() and any(target.iterdir()):
            parser.error('Export destination must be empty; existing repositories are never replaced')
        files = [ROOT / 'environment.yml']
        for base in SOURCE_DIRS:
            for folder, dirs, names in os.walk(ROOT / base, followlinks=False):
                dirs[:] = sorted(d for d in dirs if d not in SKIP_DIRS
                                 and not (Path(folder) / d).is_symlink())
                files.extend(p for name in names if (p := Path(folder) / name).is_file() and allowed(p))
        for p in sorted(files):
            rel = p.relative_to(ROOT); output = target / rel
            output.parent.mkdir(parents=True, exist_ok=True)
            data = p.read_bytes()
            if p.suffix.lower() in {'.png', '.jpg'}:
                output.write_bytes(image_without_metadata(data, p.suffix.lower()))
            elif rel.as_posix() in BINARY_ASSETS:
                output.write_bytes(data)
            else:
                text = sanitize(data.decode('utf-8-sig'), identifiers,
                                preserve_patterns=rel.as_posix() == 'tools/export_github_source.py')
                output.write_text(text, encoding='utf-8', newline='\n')
        for source, destination in {
            'docs/repository/README.md': 'README.md',
            'docs/repository/THIRD_PARTY.md': 'THIRD_PARTY.md',
            'docs/repository/SOURCE_SCOPE.md': 'SOURCE_SCOPE.md',
            'docs/repository/gitignore': '.gitignore',
            'docs/repository/gitattributes': '.gitattributes',
            'docs/repository/project.example.json': 'project.example.json',
            'docs/repository/APP_README.md': 'mod/nxconnect/README.md',
            'docs/repository/DELIVERY.md': 'docs/DELIVERY.md',
            'docs/repository/INSTALL.md': 'docs/INSTALL.md',
            'docs/repository/MFW_SERVICES.md': 'docs/MFW_SERVICES.md',
            'docs/repository/NXCONNECT.md': 'docs/NXCONNECT.md',
            'docs/repository/QUICKSHARE.md': 'docs/QUICKSHARE.md',
            'docs/repository/LOOKS.md': 'docs/LOOKS.md',
        }.items():
            (target / destination).write_text(sanitize((ROOT/source).read_text('utf-8'), identifiers), encoding='utf-8', newline='\n')
        # Templates have been placed at their final paths; avoid duplicate copies.
        for p in (target / 'docs/repository').glob('*'):
            p.unlink()
        (target / 'docs/repository').rmdir()
    report = audit(target, identifiers)
    report_path = ROOT / 'outputs/github-source/privacy-audit.json'
    report_path.parent.mkdir(parents=True, exist_ok=True)
    report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2)+'\n', encoding='utf-8')
    print(json.dumps(report, ensure_ascii=False, indent=2))
    return 0 if report['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
