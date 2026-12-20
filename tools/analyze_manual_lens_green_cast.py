"""Measure centre/corner G/R and G/B for manual-lens green-cast diagnosis.

Read-only host analysis for P0 L01: same-shot SRW (RAW mosaic, no demosaic or
white balance) and camera JPEG pairs taken on a uniform grey target, plus the
optional read-only ``manual-lens-probe.arm`` sample logs from the debug card.
It writes no camera data, loads no patch and enables no stock write; the CS
RAM candidate stays disabled (see docs/MANUAL_LENS_CS_RAM.md).

RAW ratios use black-subtracted per-channel medians of the visible mosaic.
The headline metric is corner-vs-centre within the same shot
((G/R)corner/(G/R)centre - 1), which removes the illuminant; absolute ratios
are reported too. JPEG ratios use the stored 8-bit RGB values (encoded
domain, no linearization) and are judged separately from RAW.

Pairs are verified against SRW/JPEG metadata (stem, model and exposure
fields). An unverified pair is still measured but flagged and excluded from
group medians. Pixel registration between RAW and JPEG is *not* claimed:
regions are the same fractions of each frame, which is sufficient for a
uniform target but not a substitute for a registered comparison.

L01 conditions (docs/FEATURE_ROADMAP.md): the same manual lens, 2 shots each
under manual-cold (true cold boot, battery removed), manual-swap (electronic
lens used in between, then swapped back powered off) and manual-again (true
cold boot again). The electronic lens is only that intermediate step and
optional extra data; it is never the default reference, because a cross-lens
comparison mixes in each lens's inherent optics. The default reference is
manual-cold; pass --reference explicitly for any other comparison.

Examples:
  python tools/analyze_manual_lens_green_cast.py \
      --pair manual-cold#1=DIR/SAM_1001.SRW,DIR/SAM_1001.JPG \
      --pair manual-swap#1=DIR/SAM_1002.SRW,DIR/SAM_1002.JPG \
      --probe-dir CARD/nx300m-lens-debug/logs \
      --output outputs/controls/manual-lens/green-cast/l01.json

  python tools/analyze_manual_lens_green_cast.py --dir COPIES_BY_CONDITION \
      --output outputs/controls/manual-lens/green-cast/l01.json
  (in --dir mode the group is the folder each pair sits in, e.g.
  manual-cold/, manual-swap/, manual-again/; keep original SAM_ names;
  an electronic lens folder such as electronic-use/ is optional extra data)
"""
from __future__ import annotations

import argparse
import json
import os
import statistics
import sys
from collections import defaultdict
from datetime import datetime
from pathlib import Path

import numpy as np
import rawpy
from PIL import Image, ImageOps

sys.path.insert(0, str(Path(__file__).resolve().parent))
from photo_pairs import jpeg_metadata, srw_metadata

ROOT = Path(__file__).resolve().parents[1]
REGION_NAMES = ('center', 'top_left', 'top_right', 'bottom_left', 'bottom_right')
L01_REQUIRED_GROUPS = ('manual-cold', 'manual-swap', 'manual-again')
L01_SHOTS_PER_GROUP = 2
DEFAULT_REFERENCE_GROUP = 'manual-cold'
CHANNEL_OF_PATTERN_ID = {0: 'R', 1: 'G', 2: 'B', 3: 'G'}


def region_boxes(width, height, *, center_frac=0.20, corner_frac=0.15,
                 inset_frac=0.03, align_even=False):
    """Fractional centre/corner boxes as [x0, y0, x1, y1) pixel ranges."""
    if width < 16 or height < 16:
        raise ValueError('frame too small for centre/corner regions')
    for name, value in (('center_frac', center_frac), ('corner_frac', corner_frac),
                        ('inset_frac', inset_frac)):
        if not 0 < value < 0.5:
            raise ValueError(f'{name} must be in (0, 0.5), got {value}')
    if 2 * inset_frac + corner_frac >= 1 or center_frac >= 1:
        raise ValueError('corner regions overlap: inset/corner fractions too large')
    cw, ch = round(width * center_frac), round(height * center_frac)
    boxes = {'center': [(width - cw) // 2, (height - ch) // 2,
                         (width - cw) // 2 + cw, (height - ch) // 2 + ch]}
    kw, kh = round(width * corner_frac), round(height * corner_frac)
    ix, iy = round(width * inset_frac), round(height * inset_frac)
    boxes['top_left'] = [ix, iy, ix + kw, iy + kh]
    boxes['top_right'] = [width - ix - kw, iy, width - ix, iy + kh]
    boxes['bottom_left'] = [ix, height - iy - kh, ix + kw, height - iy]
    boxes['bottom_right'] = [width - ix - kw, height - iy - kh, width - ix, height - iy]
    if align_even:
        boxes = {name: [x0 & ~1, y0 & ~1, min(width, (x1 + 1) & ~1),
                         min(height, (y1 + 1) & ~1)]
                 for name, (x0, y0, x1, y1) in boxes.items()}
    for name, (x0, y0, x1, y1) in boxes.items():
        if not (0 <= x0 < x1 <= width and 0 <= y0 < y1 <= height):
            raise ValueError(f'invalid {name} region {[x0, y0, x1, y1]} for {width}x{height}')
    return boxes


def _ratios(medians):
    green = medians.get('G')
    out = {}
    for channel, key in (('R', 'g_r'), ('B', 'g_b')):
        denom = medians.get(channel)
        out[key] = (green / denom) if green is not None and denom else None
    return out


def raw_region_stats(mosaic, pattern, black_levels, white_level, box):
    """Per-channel medians of one mosaic box. Pattern ids: 0=R, 1=G, 2=B, 3=G.

    Black levels are indexed by pattern id (LibRaw order R, G1, B, G2), the
    same convention as tools/bayer_dcp.py. Returns medians with the black
    level subtracted; raw medians are kept for audit.
    """
    x0, y0, x1, y1 = box
    sub = np.asarray(mosaic[y0:y1, x0:x1], dtype=np.float64)
    if sub.ndim != 2 or min(sub.shape) < 4:
        raise ValueError('RAW region too small')
    black = [float(v) for v in black_levels] if black_levels is not None else []
    by_channel, raw_by_channel = {}, defaultdict(list)
    saturated = 0
    values_by_channel = defaultdict(list)
    for row in range(2):
        for col in range(2):
            pattern_id = int(pattern[row][col])
            channel = CHANNEL_OF_PATTERN_ID.get(pattern_id)
            if channel is None:
                raise ValueError(f'unsupported CFA pattern id {pattern_id}')
            level = black[pattern_id] if pattern_id < len(black) else 0.0
            start_r = (row - y0) % 2
            start_c = (col - x0) % 2
            values = sub[start_r::2, start_c::2]
            if values.size:
                values_by_channel[channel].append(values - level)
                raw_by_channel[channel].append(values)
                saturated += int(np.count_nonzero(values >= white_level)) if white_level else 0
    flags = []
    for channel, chunks in values_by_channel.items():
        joined = np.concatenate([c.ravel() for c in chunks])
        by_channel[channel] = float(np.median(joined))
        raw_by_channel[channel] = float(np.median(
            np.concatenate([c.ravel() for c in raw_by_channel[channel]])))
    if white_level:
        if saturated / sub.size > 0.01 or any(
                v >= 0.95 * white_level for v in by_channel.values()):
            flags.append('clipped_or_near_white')
        if by_channel.get('G', 0) <= max(20.0, 0.02 * white_level):
            flags.append('too_dark')
    if any(v is None or v <= 0 for v in by_channel.values()):
        flags.append('non_positive_median')
    result = {'box': [x0, y0, x1, y1], 'pixels': int(sub.size),
              'median_black_subtracted': by_channel,
              'median_raw': dict(raw_by_channel),
              'saturated_fraction': (saturated / sub.size) if white_level else None,
              'flags': flags}
    result.update(_ratios(by_channel))
    return result


def jpeg_region_stats(rgb, box):
    """Per-channel medians of one JPEG box (stored 8-bit values, encoded domain)."""
    x0, y0, x1, y1 = box
    sub = np.asarray(rgb[y0:y1, x0:x1], dtype=np.float64)
    if sub.ndim != 3 or sub.shape[2] != 3 or min(sub.shape[:2]) < 4:
        raise ValueError('JPEG region too small')
    medians = {channel: float(np.median(sub[:, :, i]))
               for i, channel in enumerate(('R', 'G', 'B'))}
    flags = []
    if float(np.mean(np.any(sub >= 250, axis=2))) > 0.01:
        flags.append('clipped_or_near_white')
    if medians['G'] <= 5:
        flags.append('too_dark')
    if any(v <= 0 for v in medians.values()):
        flags.append('non_positive_median')
    result = {'box': [x0, y0, x1, y1], 'pixels': int(sub.shape[0] * sub.shape[1]),
              'median_rgb': medians, 'flags': flags}
    result.update(_ratios(medians))
    return result


def _vs_center(regions):
    center = regions['center']
    for name, region in regions.items():
        delta = {}
        for key in ('g_r', 'g_b'):
            value, base = region.get(key), center.get(key)
            delta[key] = ((value / base - 1) * 100.0
                          if value is not None and base else None)
        region['vs_center_percent'] = delta
    return regions


def _capture_seconds(metadata):
    try:
        moment = datetime.strptime(metadata['captured'], '%Y:%m:%d %H:%M:%S')
    except (KeyError, TypeError, ValueError):
        return None
    return moment


def _positive_float(value):
    try:
        number = float(value)
    except (TypeError, ValueError):
        return None
    return number if number > 0 else None


def pairing_check(raw_path, jpeg_path, raw_meta, jpeg_meta):
    """Metadata verification for one SRW/JPEG pair.

    Verified only when both sides' metadata were actually read and the core
    fields (stem, model, ISO, exposure, capture time) are present and agree.
    Aperture/focal length are checked only when both sides carry a positive
    value: a manual lens reports neither reliably, so a missing/zero
    aperture or focal length never blocks verification, but a present
    mismatch does. A matching filename alone never verifies a pair whose
    metadata could not be read.
    """
    checks = {}
    checks['stem_match'] = (raw_path.stem.upper() == jpeg_path.stem.upper()
                            if raw_path and jpeg_path else None)
    checks['raw_metadata_present'] = bool(raw_meta)
    checks['jpeg_metadata_present'] = bool(jpeg_meta)
    raw_model = (raw_meta or {}).get('model')
    jpeg_model = (jpeg_meta or {}).get('model')
    checks['model_match'] = (raw_model == jpeg_model
                             if raw_model and jpeg_model else None)
    for field in ('iso', 'exposure'):
        a = _positive_float((raw_meta or {}).get(field))
        b = _positive_float((jpeg_meta or {}).get(field))
        checks[f'{field}_match'] = (None if a is None or b is None else
                                    abs(a - b) <= max(1e-6, abs(a) * 1e-4))
    for field in ('aperture', 'focal_length'):
        a = _positive_float((raw_meta or {}).get(field))
        b = _positive_float((jpeg_meta or {}).get(field))
        checks[f'{field}_match'] = (None if a is None or b is None else
                                    abs(a - b) <= max(1e-6, abs(a) * 1e-4))
    delta = None
    raw_time, jpeg_time = _capture_seconds(raw_meta or {}), _capture_seconds(jpeg_meta or {})
    if raw_time and jpeg_time:
        delta = abs((raw_time - jpeg_time).total_seconds())
    checks['captured_delta_seconds'] = delta
    mismatches = [k for k, v in checks.items() if k.endswith('_match') and v is False]
    reasons = []
    if not raw_meta:
        reasons.append('raw_metadata_unavailable')
    if not jpeg_meta:
        reasons.append('jpeg_metadata_unavailable')
    if checks['stem_match'] is not True:
        reasons.append('stem_mismatch_or_missing')
    if checks['model_match'] is not True:
        reasons.append('model_missing_or_mismatch')
    if checks['iso_match'] is not True:
        reasons.append('iso_missing_or_mismatch')
    if checks['exposure_match'] is not True:
        reasons.append('exposure_missing_or_mismatch')
    if delta is None:
        reasons.append('captured_time_missing')
    elif delta > 120:
        # The SRW timestamp is written when the large RAW finishes (about
        # 4 s after the JPEG on NX300M), so a few seconds is expected; the
        # generous window accommodates that without pairing different shots.
        reasons.append('captured_time_mismatch')
    for field in ('aperture', 'focal_length'):
        if checks[f'{field}_match'] is False:
            reasons.append(f'{field}_mismatch')
    return {'verified': not reasons, 'checks': checks,
            'mismatches': mismatches, 'reasons': reasons,
            'note': 'verified requires readable metadata on both sides with '
                    'matching stem/model/ISO/exposure and capture time; '
                    'aperture/focal length only checked when both sides '
                    'report a positive value. Unverified pairs are measured '
                    'but excluded from group medians and L01 counts'}


def measure_pair(label, group, raw_path, jpeg_path, region_opts):
    raw_path, jpeg_path = Path(raw_path), Path(jpeg_path)
    record = {'label': label, 'group': group,
              'raw': str(raw_path), 'jpeg': str(jpeg_path), 'errors': []}
    raw_meta = jpeg_meta = None
    try:
        raw_meta = srw_metadata(raw_path)
    except Exception as exc:  # keep measuring; pairing will say unverified
        record['errors'].append(f'srw_metadata: {exc}')
    try:
        jpeg_meta = jpeg_metadata(jpeg_path)
    except Exception as exc:
        record['errors'].append(f'jpeg_metadata: {exc}')
    record['pairing'] = pairing_check(raw_path, jpeg_path, raw_meta, jpeg_meta)
    record['exposure'] = {k: (jpeg_meta or {}).get(k) for k in
                          ('captured', 'iso', 'exposure', 'aperture', 'focal_length')}
    try:
        with rawpy.imread(str(raw_path)) as raw:
            mosaic = raw.raw_image_visible
            pattern = raw.raw_pattern.tolist()
            boxes = region_boxes(mosaic.shape[1], mosaic.shape[0],
                                 align_even=True, **region_opts)
            record['raw_info'] = {
                'width': int(mosaic.shape[1]), 'height': int(mosaic.shape[0]),
                'pattern': pattern, 'black_level_per_channel': list(raw.black_level_per_channel),
                'white_level': int(raw.white_level),
                'camera_whitebalance': list(raw.camera_whitebalance),
                'sizes': {'raw_width': raw.sizes.raw_width, 'raw_height': raw.sizes.raw_height,
                          'width': raw.sizes.width, 'height': raw.sizes.height,
                          'top_margin': raw.sizes.top_margin,
                          'left_margin': raw.sizes.left_margin}}
            record['raw_regions'] = _vs_center({
                name: raw_region_stats(mosaic, pattern, raw.black_level_per_channel,
                                       raw.white_level, box)
                for name, box in boxes.items()})
    except Exception as exc:
        record['errors'].append(f'raw_measure: {exc}')
    try:
        with Image.open(jpeg_path) as image:
            orientation = image.getexif().get(274, 1)
            rgb = np.asarray(ImageOps.exif_transpose(image).convert('RGB'))
        boxes = region_boxes(rgb.shape[1], rgb.shape[0], **region_opts)
        record['jpeg_info'] = {'width': int(rgb.shape[1]), 'height': int(rgb.shape[0]),
                               'orientation': orientation,
                               'note': 'stored 8-bit RGB after EXIF transpose; encoded-domain ratios'}
        if orientation != 1:
            record['jpeg_info']['warning'] = (
                'EXIF orientation != 1: corner labels are frame fractions per '
                'image, not pixel-registered to the RAW mosaic')
        record['jpeg_regions'] = _vs_center({
            name: jpeg_region_stats(rgb, box) for name, box in boxes.items()})
    except Exception as exc:
        record['errors'].append(f'jpeg_measure: {exc}')
    return record


def _median_or_none(values):
    values = [v for v in values if v is not None]
    return float(statistics.median(values)) if values else None


def _path_key(value):
    if not value:
        return None
    try:
        resolved = Path(value).expanduser().resolve()
    except Exception:
        resolved = Path(value).absolute()
    return os.path.normcase(str(resolved))


def _source_usable(regions):
    """True only when centre and all four corners carry comparable ratios."""
    if not regions:
        return False, ['missing']
    reasons = []
    for name in REGION_NAMES:
        region = regions.get(name)
        if not region:
            reasons.append(f'{name}:missing')
            continue
        if region.get('flags'):
            reasons.append(f"{name}:flags={','.join(str(f) for f in region['flags'])}")
        for metric in ('g_r', 'g_b'):
            if region.get(metric) is None:
                reasons.append(f'{name}:{metric}=None')
        if name != 'center':
            versus = region.get('vs_center_percent') or {}
            for metric in ('g_r', 'g_b'):
                if versus.get(metric) is None:
                    reasons.append(f'{name}:vs_center_percent.{metric}=None')
    return not reasons, reasons


def assess_pairs(pairs):
    """Per-pair usability for L01 counting, in input order.

    A pair is usable only when its metadata verified, both RAW and JPEG
    decoded with unflagged centre/corner G/R and G/B ratios, and neither
    file was already used by an earlier pair (the same shot entered twice,
    or reused across groups, counts once, for its first occurrence). The
    assessment is attached to each pair record as ``usability``; pair
    measurements themselves are always retained for diagnosis.
    """
    seen_raw, seen_jpeg, seen_shot, assessments = {}, {}, {}, []
    for pair in pairs:
        label = pair.get('label')
        reasons = []
        pairing = pair.get('pairing') or {}
        metadata_verified = bool(pairing.get('verified'))
        if not metadata_verified:
            detail = pairing.get('reasons') or pairing.get('mismatches') or ['metadata_unverified']
            reasons.append('metadata_unverified:' + ','.join(str(d) for d in detail))
        errors = pair.get('errors') or []
        raw_usable, raw_reasons = _source_usable(pair.get('raw_regions'))
        jpeg_usable, jpeg_reasons = _source_usable(pair.get('jpeg_regions'))
        raw_decode_failed = any(str(e).startswith('raw_measure') for e in errors)
        jpeg_decode_failed = any(str(e).startswith('jpeg_measure') for e in errors)
        if raw_decode_failed:
            reasons.append('raw_decode_failed')
        if jpeg_decode_failed:
            reasons.append('jpeg_decode_failed')
        if not raw_usable:
            reasons.append('raw_unusable:' + ','.join(raw_reasons))
        if not jpeg_usable:
            reasons.append('jpeg_unusable:' + ','.join(jpeg_reasons))
        raw_key, jpeg_key = _path_key(pair.get('raw')), _path_key(pair.get('jpeg'))
        duplicate_of = None
        if raw_key is not None and raw_key in seen_raw:
            duplicate_of = seen_raw[raw_key]
            reasons.append(f'duplicate_raw_input:same_as={duplicate_of}')
        if jpeg_key is not None and jpeg_key in seen_jpeg:
            duplicate_of = duplicate_of or seen_jpeg[jpeg_key]
            reasons.append(f'duplicate_jpeg_input:same_as={seen_jpeg[jpeg_key]}')
        # Same shot copied to another folder/path keeps its stem and
        # capture metadata; treat that as the same input too. Distinct
        # shots differ in stem and/or captured time, so this cannot merge
        # genuinely independent pairs.
        exposure = pair.get('exposure') or {}
        stem_source = pair.get('raw') or pair.get('jpeg')
        shot_key = None
        if stem_source and exposure.get('captured'):
            shot_key = (Path(stem_source).stem.upper(), str(exposure.get('captured')),
                        str(exposure.get('iso')), str(exposure.get('exposure')))
        if shot_key is not None and shot_key in seen_shot:
            duplicate_of = duplicate_of or seen_shot[shot_key]
            reasons.append(f'duplicate_shot_metadata:same_as={seen_shot[shot_key]}')
        if raw_key is not None:
            seen_raw.setdefault(raw_key, label)
        if jpeg_key is not None:
            seen_jpeg.setdefault(jpeg_key, label)
        if shot_key is not None:
            seen_shot.setdefault(shot_key, label)
        assessment = {'metadata_verified': metadata_verified,
                      'raw_usable': raw_usable, 'jpeg_usable': jpeg_usable,
                      'duplicate_of': duplicate_of,
                      'usable_for_l01': bool(metadata_verified and raw_usable
                                             and jpeg_usable and not raw_decode_failed
                                             and not jpeg_decode_failed
                                             and duplicate_of is None),
                      'reasons': reasons}
        pair['usability'] = assessment
        assessments.append(assessment)
    return assessments


def aggregate_groups(pairs):
    assessments = assess_pairs(pairs)
    by_group = defaultdict(list)
    for pair, assessment in zip(pairs, assessments):
        by_group[pair['group']].append((pair, assessment))
    groups = {}
    for group, members in sorted(by_group.items()):
        verified = sum(1 for _, a in members if a['metadata_verified'])
        independent = sum(1 for _, a in members if a['duplicate_of'] is None)
        usable = sum(1 for _, a in members if a['usable_for_l01'])
        excluded = [{'label': m.get('label'), 'reasons': list(a['reasons'])}
                    for m, a in members if not a['usable_for_l01']]
        entry = {'shots': [m.get('label') for m, _ in members],
                 'n': len(members), 'verified_pairs': verified,
                 'independent_pairs': independent, 'usable_pairs': usable,
                 'duplicate_pairs': len(members) - independent,
                 'excluded_pairs': excluded,
                 'pair_assessments': [
                     {'label': m.get('label'), **a} for m, a in members],
                 'sources': {}}
        warnings = []
        if entry['n'] < 2:
            warnings.append('L01 needs 2 shots per condition; repeatability cannot be assessed')
        if verified < entry['n']:
            warnings.append('metadata-unverified pair(s) excluded from medians and L01 counts')
        if entry['duplicate_pairs']:
            warnings.append('duplicate input pair(s) counted once (first occurrence only)')
        if usable < L01_SHOTS_PER_GROUP:
            detail = '; '.join(
                f"{ex['label']} ({', '.join(ex['reasons']) or 'not usable'})"
                for ex in excluded) or 'no pairs supplied'
            warnings.append(f'only {usable}/{L01_SHOTS_PER_GROUP} independent usable pairs; '
                            f'excluded: {detail}')
        # Group medians pool metadata-verified, non-duplicate pairs and,
        # per region, pairs whose region and centre are unflagged; L01
        # completeness (see l01_completeness) is stricter and requires a
        # pair usable in every region of both sources.
        median_pool = [(m, a) for m, a in members
                       if a['metadata_verified'] and a['duplicate_of'] is None]
        for source, regions_key in (('raw', 'raw_regions'), ('jpeg', 'jpeg_regions')):
            entry['sources'][source] = {}
            for region_name in REGION_NAMES:
                stats = {'absolute': {}, 'vs_center_percent': {}, 'n_used': 0, 'n_total': 0}
                decode_failed = 'raw_decode_failed' if regions_key == 'raw_regions' else 'jpeg_decode_failed'
                present = [(m, a) for m, a in median_pool
                           if decode_failed not in a['reasons']
                           and (m.get(regions_key) or {}).get(region_name)]
                stats['n_total'] = len(present)
                for metric in ('g_r', 'g_b'):
                    absolute, versus = [], []
                    for member, _assessment in present:
                        regions = member.get(regions_key) or {}
                        region = regions.get(region_name) or {}
                        center = regions.get('center') or {}
                        if region.get('flags') or center.get('flags'):
                            continue
                        absolute.append(region.get(metric))
                        versus.append((region.get('vs_center_percent') or {}).get(metric))
                    stats['absolute'][metric] = _median_or_none(absolute)
                    stats['vs_center_percent'][metric] = _median_or_none(versus)
                    stats['n_used'] = max(stats['n_used'], len(
                        [v for v in versus if v is not None]))
                entry['sources'][source][region_name] = stats
        entry['warnings'] = warnings
        groups[group] = entry
    return groups


def l01_completeness(groups):
    conditions = {}
    for name in L01_REQUIRED_GROUPS:
        entry = groups.get(name)
        shots = entry.get('n', 0) if entry else 0
        verified = entry.get('verified_pairs', 0) if entry else 0
        usable = entry.get('usable_pairs', 0) if entry else 0
        independent = entry.get('independent_pairs', 0) if entry else 0
        reasons = []
        if entry is None:
            reasons.append('group missing')
        else:
            if usable < L01_SHOTS_PER_GROUP:
                reasons.append(f'only {usable}/{L01_SHOTS_PER_GROUP} independent usable pairs')
            for ex in entry.get('excluded_pairs', []):
                reasons.append(f"{ex.get('label')}: {', '.join(ex.get('reasons') or ['not usable'])}")
        conditions[name] = {
            'present': entry is not None, 'shots': shots,
            'verified_pairs': verified, 'independent_pairs': independent,
            'usable_pairs': usable, 'complete': usable >= L01_SHOTS_PER_GROUP,
            'reasons': reasons}
    incomplete = [name for name in L01_REQUIRED_GROUPS if not conditions[name]['complete']]
    return {'required_groups': list(L01_REQUIRED_GROUPS),
            'shots_per_group': L01_SHOTS_PER_GROUP,
            'conditions': conditions,
            'complete': not incomplete,
            'incomplete_groups': incomplete,
            'boot_id_verification': 'manual_only: compare probe session.txt '
                                    'boot_id values against the battery-removal '
                                    'record; photo-data completeness does not '
                                    'assess cold-boot or session continuity',
            'note': 'photo-data complete only when manual-cold, manual-swap and '
                    'manual-again (the same manual lens) each have at least 2 '
                    'independent pairs that are metadata-verified and usable in '
                    'RAW and JPEG centre/corners; the same files entered twice '
                    'or reused across groups count once. An electronic lens '
                    'group is optional extra data and never substitutes for a '
                    'missing manual condition'}


def compare_groups(groups, reference, targets):
    comparisons = {}
    if reference not in groups:
        return comparisons
    for target in targets:
        if target == reference or target not in groups:
            continue
        entry = {}
        for source in ('raw', 'jpeg'):
            entry[source] = {}
            for region_name in REGION_NAMES:
                if region_name == 'center':
                    continue
                row = {}
                for metric in ('g_r', 'g_b'):
                    a = groups[target]['sources'][source][region_name]['vs_center_percent'].get(metric)
                    b = groups[reference]['sources'][source][region_name]['vs_center_percent'].get(metric)
                    row[metric] = (a - b) if a is not None and b is not None else None
                entry[source][region_name] = row
        comparisons[target] = {
            'vs_reference': reference,
            'excess_vs_center_percent_points': entry,
            'note': 'target corner-vs-centre deviation minus reference deviation, '
                    'in percentage points; descriptive only, not a causal CS diagnosis'}
    return comparisons


def summarize_probe_sample(data):
    lens = data.get('lens_operation') or {}
    iq = data.get('iq') or {}
    pp = data.get('pp') or {}
    cs = data.get('cs') or {}
    verification = data.get('verification') or {}
    return {
        'exit_code': data.get('exit_code'), 'ok': data.get('ok'),
        'reason': data.get('reason'), 'stage': data.get('stage'),
        'pid': data.get('pid'),
        'identity_rechecked': data.get('identity_rechecked'),
        'singleton_pointers_rechecked': data.get('singleton_pointers_rechecked'),
        'lens_state_signed': lens.get('state_signed'),
        'lens_state_raw': lens.get('state_raw'),
        'electronic_ready': lens.get('electronic_ready'),
        'iq_ready': iq.get('ready'), 'iq_shading': iq.get('shading'),
        'iq_counts': iq.get('counts'),
        'pp_mode': pp.get('mode'), 'pp_flags': pp.get('flags'),
        'pp_three_dimensional': pp.get('three_dimensional'),
        'pp_geometry': pp.get('geometry'),
        'cs_sampled': cs.get('sampled'), 'cs_device_mapping': cs.get('device_mapping'),
        'cs_columns': cs.get('columns'), 'cs_rows': cs.get('rows'),
        'cs_nodes': cs.get('nodes'),
        'gpio_physical_attached': (data.get('gpio') or {}).get('physical_attached'),
        'wifi_lens_cache': data.get('wifi_lens_cache'),
        'verification_checked': verification.get('checked_symbols'),
        'verification_mismatched': verification.get('mismatched_symbols'),
        'scope': 'unlocked read-only observation; not atomic; hardware LUT '
                 'and physical colour are not verified by the probe',
    }


def parse_probe_run(directory):
    directory = Path(directory)
    samples = []
    for path in sorted(directory.glob('sample-*.json')):
        try:
            samples.append(summarize_probe_sample(
                json.loads(path.read_text(encoding='utf-8-sig'))))
        except Exception as exc:
            samples.append({'file': path.name, 'error': str(exc)})
    session = {}
    session_path = directory / 'session.txt'
    if session_path.exists():
        for line in session_path.read_text(encoding='utf-8', errors='replace').splitlines():
            if '=' in line and any(line.startswith(prefix) for prefix in
                                   ('no_lens_release', 'sample=', 'stage=', 'failure=', 'boot_id=')):
                key, _, value = line.partition('=')
                session[key] = value
    def unique(key):
        out = []
        for sample in samples:
            if key in sample and sample[key] not in out:
                out.append(sample[key])
        return out
    summary = {key: unique(key) for key in (
        'electronic_ready', 'iq_ready', 'iq_shading', 'pp_mode', 'pp_flags',
        'cs_sampled', 'cs_device_mapping', 'reason')}
    if session.get('boot_id'):
        summary['boot_id'] = [session['boot_id']]
    return {'directory': str(directory), 'session': session, 'samples': samples,
            'summary': summary}


def discover_probe_runs(root):
    runs = {}
    for path in sorted(Path(root).rglob('sample-*.json')):
        runs.setdefault(path.parent, None)
    return {path.name: parse_probe_run(path)
            for path in sorted(runs, key=lambda p: str(p))}


def collect_pairs_from_dir(root):
    root = Path(root)
    pairs = []
    by_stem = defaultdict(dict)
    for path in sorted(root.rglob('*')):
        if path.is_file() and path.suffix.lower() in ('.srw', '.jpg', '.jpeg'):
            by_stem[(str(path.parent), path.stem.upper())][path.suffix.lower()] = path
    for (parent, stem), found in sorted(by_stem.items()):
        raw = found.get('.srw')
        jpeg = found.get('.jpg') or found.get('.jpeg')
        if raw and jpeg:
            group = Path(parent).name or stem
            pairs.append((f'{group}#{stem}', group, raw, jpeg))
    return pairs


def parse_pair_spec(spec):
    label, _, rest = spec.partition('=')
    raw, _, jpeg = rest.partition(',')
    if not label or not raw or not jpeg:
        raise ValueError(f'pair must be LABEL#shot=RAW,JPEG: {spec!r}')
    group = label.split('#', 1)[0]
    return label, group, Path(raw.strip()), Path(jpeg.strip())


def print_summary(report, output_path):
    print('Manual-lens green-cast comparison (read-only: photos + probe logs)')
    print('Regions: ' + ', '.join(
        f"{k}={v:g}" for k, v in report['region_definition'].items()
        if k.endswith('_frac')) + '; RAW boxes even-aligned')
    pairs = report['pairs']
    if pairs:
        verified = sum(1 for p in pairs if p['pairing']['verified'])
        usable = sum(1 for p in pairs
                       if (p.get('usability') or {}).get('usable_for_l01'))
        print(f"Pairs: {len(pairs)} ({verified} metadata-verified, {usable} usable)")
    for group, entry in report['groups'].items():
        print(f"\n[{group}] shots={entry['n']} verified={entry['verified_pairs']} "
              f"independent={entry.get('independent_pairs', 0)} "
              f"usable={entry.get('usable_pairs', 0)}")
        for warning in entry['warnings']:
            print(f'  warning: {warning}')
        print('  corner vs centre, median % (RAW G/R, G/B | JPEG G/R, G/B):')
        for region in REGION_NAMES[1:]:
            raw = entry['sources']['raw'][region]['vs_center_percent']
            jpeg = entry['sources']['jpeg'][region]['vs_center_percent']
            def fmt(value):
                return '  n/a' if value is None else f'{value:+.2f}'
            print(f"    {region:<14} RAW {fmt(raw['g_r'])} / {fmt(raw['g_b'])}"
                  f" | JPEG {fmt(jpeg['g_r'])} / {fmt(jpeg['g_b'])}")
    completeness = report.get('l01_completeness') or {}
    if completeness:
        state = 'complete' if completeness['complete'] else (
            'INCOMPLETE (' + ', '.join(completeness['incomplete_groups']) + ')')
        print(f"L01 photo-data completeness: {state} "
              f"(manual-cold/manual-swap/manual-again, "
              f"{completeness['shots_per_group']} independent usable pairs each; "
              f"boot_id cold-boot/session check remains manual)")
    reference = report['reference_group']
    if reference is None and report['groups']:
        print(f'\nReference group: none (default {DEFAULT_REFERENCE_GROUP} missing; '
              'pass --reference explicitly for a comparison)')
    if reference:
        print(f'\nReference group: {reference}')
        for target, comparison in report['comparisons'].items():
            print(f'  excess vs reference [{target}]:')
            for source in ('raw', 'jpeg'):
                for region, row in comparison['excess_vs_center_percent_points'][source].items():
                    def fmt(value):
                        return 'n/a' if value is None else f'{value:+.2f} pp'
                    print(f"    {source} {region:<14} G/R {fmt(row['g_r'])}  G/B {fmt(row['g_b'])}")
    if report['probe_runs']:
        print('\nProbe runs (read-only samples):')
        for label, run in report['probe_runs'].items():
            summary = run['summary']
            print(f"  {label}: samples={len(run['samples'])} "
                  f"boot_id={summary.get('boot_id')} "
                  f"electronic_ready={summary['electronic_ready']} "
                  f"iq_ready={summary['iq_ready']} iq_shading={summary['iq_shading']} "
                  f"pp_mode={summary['pp_mode']} pp_flags={summary['pp_flags']} "
                  f"cs_sampled={summary['cs_sampled']} device={summary['cs_device_mapping']} "
                  f"reason={summary['reason']}")
    for warning in report['warnings']:
        print(f'warning: {warning}')
    print(f"Report: {output_path}")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--pair', action='append', default=[],
                        metavar='LABEL#shot=RAW,JPEG',
                        help='one same-shot SRW/JPEG pair; repeat per shot')
    parser.add_argument('--dir', action='append', default=[], type=Path,
                        help='recursively pair SAM_*.SRW with same-stem JPEG; '
                             'group = containing folder name')
    parser.add_argument('--probe', action='append', default=[],
                        metavar='LABEL=RUN_DIR',
                        help='one probe run directory (sample-*.json); repeatable')
    parser.add_argument('--probe-dir', type=Path,
                        help='card nx300m-lens-debug/logs directory to discover')
    parser.add_argument('--reference', help='reference group for excess comparison '
                        f'(default: {DEFAULT_REFERENCE_GROUP} when present, otherwise none; '
                        'an electronic lens group is never the default reference)')
    parser.add_argument('--target', action='append', default=[],
                        help='group to compare against the reference (default: all others)')
    parser.add_argument('--center-frac', type=float, default=0.20)
    parser.add_argument('--corner-frac', type=float, default=0.15)
    parser.add_argument('--inset-frac', type=float, default=0.03)
    parser.add_argument('--output', type=Path,
                        default=ROOT / 'outputs/controls/manual-lens/green-cast/report.json')
    parser.add_argument('--overwrite', action='store_true')
    parser.add_argument('--strict-pairs', action='store_true',
                        help='exit 3 if any pair is not metadata-verified')
    parser.add_argument('--require-l01-complete', action='store_true',
                        help='exit 4 unless manual-cold, manual-swap and manual-again '
                             'each have at least 2 independent, metadata-verified, fully '
                             'usable pairs (report is still written)')
    args = parser.parse_args(argv)

    region_opts = {'center_frac': args.center_frac, 'corner_frac': args.corner_frac,
                   'inset_frac': args.inset_frac}
    specs = []
    for spec in args.pair:
        specs.append(parse_pair_spec(spec))
    for directory in args.dir:
        specs.extend(collect_pairs_from_dir(directory))
    if not specs and not args.probe and not args.probe_dir:
        parser.error('give at least one --pair/--dir or --probe/--probe-dir')

    pairs = []
    for label, group, raw_path, jpeg_path in specs:
        if not raw_path.is_file() or not jpeg_path.is_file():
            pairs.append({'label': label, 'group': group, 'raw': str(raw_path),
                          'jpeg': str(jpeg_path),
                          'errors': ['input file missing'],
                          'pairing': {'verified': False, 'checks': {}, 'mismatches': [],
                                      'reasons': ['input_file_missing']}})
            continue
        pairs.append(measure_pair(label, group, raw_path, jpeg_path, region_opts))

    probe_runs = {}
    for spec in args.probe:
        label, _, path = spec.partition('=')
        if not label or not path:
            parser.error(f'probe must be LABEL=RUN_DIR: {spec!r}')
        probe_runs[label] = parse_probe_run(Path(path))
    if args.probe_dir:
        probe_runs.update(discover_probe_runs(args.probe_dir))

    groups = aggregate_groups(pairs)
    completeness = l01_completeness(groups)
    if args.reference:
        reference = args.reference
    elif DEFAULT_REFERENCE_GROUP in groups:
        reference = DEFAULT_REFERENCE_GROUP
    else:
        reference = None
    targets = args.target or sorted(groups)
    comparisons = compare_groups(groups, reference, targets) if groups else {}

    warnings = []
    if args.reference and args.reference not in groups:
        warnings.append(f'reference group not present: {args.reference}; '
                        'no comparison computed')
    if not args.reference and groups and reference is None:
        warnings.append(f'default reference {DEFAULT_REFERENCE_GROUP} missing; no '
                        'reference selected (pass --reference explicitly); an '
                        'electronic lens group is not substituted as reference')
    if pairs and not completeness['complete']:
        warnings.append('L01 incomplete: ' + ', '.join(
            f"{name} has {completeness['conditions'][name]['usable_pairs']}/"
            f"{L01_SHOTS_PER_GROUP} independent usable pairs"
            for name in completeness['incomplete_groups'])
            + '; do not describe the three manual conditions as complete')
    if not pairs:
        warnings.append('no photo pairs measured; probe-only report')
    if pairs and not probe_runs:
        warnings.append('no probe logs supplied; photo patterns alone do not '
                        'prove a CS-table cause')
    if not groups:
        warnings.append('no groups; nothing to compare')
    for pair in pairs:
        if pair.get('errors'):
            warnings.append(f"{pair['label']}: {'; '.join(pair['errors'])}")

    report = {
        'schema': 1,
        'tool': 'tools/analyze_manual_lens_green_cast.py',
        'scope': 'Read-only L01 measurement: per-shot centre/corner RAW mosaic '
                 'and JPEG G/R, G/B medians, corner-vs-centre deviations, group '
                 'medians and probe-log summaries. No camera write, patch load '
                 'or stock CS submission is performed or enabled; physical '
                 'colour causation requires the three-condition real-camera '
                 'sampling described in docs/MANUAL_LENS_DEBUG_CARD.md. '
                 'Default reference is manual-cold (the same manual lens cold '
                 'booted); an electronic lens group is optional intermediate/'
                 'extra data and is used as reference only when --reference '
                 'names it explicitly. L01 photo-data completeness counts only '
                 'independent pairs with verified metadata and usable RAW+JPEG '
                 'centre/corner ratios; boot_id cold-boot/session continuity is '
                 'checked manually from probe session.txt and is not assessed '
                 'by photo completeness.',
        'l01_completeness': completeness,
        'l01_complete': completeness['complete'],
        'region_definition': {**region_opts, 'names': list(REGION_NAMES),
                              'raw_boxes_even_aligned': True},
        'reference_group': reference,
        'pairs': pairs, 'groups': groups, 'comparisons': comparisons,
        'probe_runs': probe_runs, 'warnings': warnings,
        'production_cs_mutations_enabled': False,
    }
    output = args.output
    if output.exists() and not args.overwrite:
        print(f'refusing to overwrite existing report: {output} (use --overwrite)',
              file=sys.stderr)
        return 2
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(report, ensure_ascii=False, indent=2) + '\n',
                      encoding='utf-8')
    print_summary(report, output)
    if args.require_l01_complete and not completeness['complete']:
        return 4
    if args.strict_pairs and any(not p['pairing']['verified'] for p in pairs):
        return 3
    if pairs and all(p.get('errors') and 'raw_regions' not in p and 'jpeg_regions' not in p
                     for p in pairs):
        return 2
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
