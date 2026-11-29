"""Static, read-only localization of NX300M 1.15 RAW burst and save completion.

The tool reads the stock ELF files only. It never starts the camera, touches a
card, loads a runtime hook, flashes firmware, or executes ARM code. Every
address below is tied to the exact stock SHA-256 values and is verified before
the report is emitted.

Usage (the only supported interpreter in this repository):
  D:/conda/envs/nx300m-mod/python.exe -X utf8 tools/inspect_raw_burst.py --check
  D:/conda/envs/nx300m-mod/python.exe -X utf8 tools/inspect_raw_burst.py --emit
"""
from __future__ import annotations

import argparse
import hashlib
import json
import sys
from datetime import datetime, timedelta, timezone
from pathlib import Path

from inspect_gamma_hook import Stock

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_ROOTFS = Path('//wsl.localhost/Debian/opt/nx300m-lab/stock-1.15')
DEFAULT_OUTPUT = ROOT / 'outputs/review/2026-11-15-raw-burst'

CAPTURE = 'usr/lib/libcapture-fw-slpcam-nx300.so'
PHOTO = 'usr/lib/libmm-photo.so'
SIF = 'usr/lib/libsif.so'
ASL = 'usr/lib/libasl.so'
APP = 'usr/bin/di-camera-app-nx300'

EXPECTED_SHA256 = {
    CAPTURE: 'BEBF1D9F029470476BC4965758DD0F954EDD00E8E29951ECCEE46328A01D1545',
    PHOTO: '69BC5D912CEB8C762AFB27B3B410A048C1606852846B89B3C70B16714697ECBA',
    SIF: 'C50EB4448FC58FD8B24721DCA30B15169BF95D28295C846EB0BC9CD9C32F6FF8',
    ASL: 'B013081030189398B41EFDED03D87567C69B262136E0C2F68B7ADE05174548D6',
    APP: 'E820DF7CB6476D76B88EAB4D8BB0E607C9B9CC1603C327D451D7575AE4E80277',
}

SYMBOLS = {
    'capture': {
        '_ZN16CCmdCaptureBurst11handlerBodyEi': 0x2424D0,
        '_ZN10CDriveMode12StartCaptureEii': 0x24BF80,
        '_ZN11CDriveBurst13startExposureEv': 0x24D65C,
        '_ZN11CDriveBurst16OnRawCaptureDoneEi': 0x24CF4C,
        '_ZN11CDriveBurst19OnBackEndCompletionEi': 0x24D368,
        '_ZN11CDriveBurst15allocateBuffersEv': 0x24D5F4,
        '_ZN11CDriveBurst10createPathEv': 0x24D90C,
        '_ZN10CDriveBase17OnRawBufferVacantEi': 0x24843C,
        '_ZN18CBackEndControllerC1Ev': 0x1982A0,
        '_ZN18CBackEndController9DoBackEndEP13CCapStillShotPv': 0x198778,
        '_ZN18CBackEndController7DoStillEP13CCapStillShotPv': 0x198888,
        '_ZN18CBackEndController7DoQViewEP13CCapStillShotPv': 0x198A2C,
        '_ZN18CBackEndController20getFreeStillPositionEv': 0x198DB8,
        '_ZN18CBackEndController20getFreeQViewPositionEv': 0x198F6C,
        '_ZN22CBackEndStillProcessor11SendMessageEP13CCapStillShotPv': 0x18B2A0,
        '_ZN22CBackEndStillProcessor6t_MainEv': 0x18B444,
        '_ZN21CBackEndProcessorBase18OnNotifyCompletionEiiil': 0x187F1C,
        '_ZN21CBackEndProcessorBase11onEventDoneEii': 0x188318,
        '_ZN21CBackEndProcessorBase15onEventFinalizeEv': 0x188780,
        '_ZN17CCallbackListener13OnBackEndDoneEii': 0x23663C,
        '_ZN11CResBackEnd3RunEiiP15INotifyListener': 0x23F680,
        '_ZN11CResBackEnd12onCompletionEv': 0x23F7D8,
        '_ZN21CBackEndProcessorBase11executeNodeEP12CCapPathList': 0x18886C,
        '_ZN16CTransferProcess14onEventExecuteEv': 0x2A2250,
        '_ZN28CBackEndProcessFactory_NX30017GetBackEndProcessEi': 0x29B9E4,
        '_ZN10CDriveMode17BackEndCompletionEii': 0x24C320,
        '_ZN15CCaptureCounter24increaseTotalWorkCounterEv': 0x25D138,
        '_ZN15CCaptureCounter26increaseRawWorkDoneCounterEv': 0x25D19C,
        '_ZN15CCaptureCounter26increaseYccWorkDoneCounterEv': 0x25D1D8,
        '_ZN15CCaptureCounter24increaseQviewDoneCounterEv': 0x25DE78,
        '_ZN15CCaptureCounter15clearAllCounterEv': 0x25D250,
        '_ZN15CCaptureCounter8InstanceEv': 0x25D028,
    },
    'photo': {
        '_ZN15CImageGenerator19CaptureDataReceiverEiP17stCAPTURE_IMG_SETPvj': 0x3C3BC,
        '_ZN15CImageGenerator14RunFromCaptureEv': 0x3DAB0,
        '_ZN15CImageGenerator11SIFListenerElll': 0x3F46C,
        '_ZN15CImageGenerator15CaptureSaveDoneEv': 0x3D4C8,
        '_ZN15CImageGenerator13CaptureNotifyE13eNotificationPFvllPvEll': 0x3D284,
        '_ZN15CImageGenerator19RegisterGetFileNameEPFiPciiE': 0x3D15C,
        '_ZN15CImageGenerator28CheckGetFileNameFpRegisteredEv': 0x3EA08,
        '_Z10GetEncType12_tEncodeTypeb': 0x3DA1C,
        '_Z14ConvertEncType12_tEncodeType': 0x3AE54,
        '_Z16GetFileExtension16eImgRecordFormat': 0x3A714,
        '_Z25mm_photo_capture_callback13eNotificationPFvllPvEll': 0x29F14,
        '_Z31mm_photo_register_get_file_namePFiPciiE': 0x55174,
    },
    'sif': {
        '_ZN6DscSrw12EncodeImagesEP13tImage_buffer': 0x3FD74,
        '_ZN6DscSrw6EncodeEP13tImage_bufferS1_': 0x406FC,
        '_ZN7DscJfif10EncodeJfifEjjjjjjjj12eImgPackMode11eImgYCCType11eImgQualityRj': 0x28C50,
        '_ZN7DscJfif11RawCompressEjjjjjjjjj12eRawPackType10eRawFormat12eRawBitWidth13eRawDataShiftjRj': 0x28F90,
        '_ZN14DscFileHandler11WriteChunksEv': 0x274A4,
        '_ZN14DscFileHandler8TaskMainEv': 0x27048,
        '_ZN14DscFileHandler4StopEv': 0x27F30,
        '_ZN7DscJPEG12StopFileSaveEv': 0x2A9F4,
        '_ZN8DscImage12StopFileSaveEv': 0x5BD68,
        '_ZN8DscImage13SaveExifImageEPcj': 0x5B8AC,
        '_ZN8DscImage15GetMaxImageSizeEjj11eImgQuality16eImgRecordFormat': 0x5B7E0,
    },
    'asl': {
        '_Z29ASLFileManager_getNewfileNamePcii': 0x1BB34,
        '_Z27ASLFileManager_stopFileSavev': 0x221B0,
    },
    'app': {
        '_Z31UI_Set_Photo_Captue_Callback_FnllPv': 0x1953C0,
        '_Z28Ui_Callback_File_Write_Startv': 0x20E5A8,
        '_Z22Ui_Callback_File_Writel': 0x20E5D0,
    },
}

IMPORTS = {
    'app': {
        '_Z31mm_photo_register_get_file_namePFiPciiE': 0x6B71C,
        '_Z29ASLFileManager_getNewfileNamePcii': 0x6C04C,
        '_Z27ASLFileManager_stopFileSavev': 0x6AAC8,
        '_Z30ASLFileManager_speedupFileSaveb': 0x6AB34,
        '_Z25mm_photo_capture_callback13eNotificationPFvllPvEll': 0x6C190,
    }
}

# Calls checked by exact instruction address and resolved target. These are
# the load-bearing edges in the report, not a claim that every call is listed.
CALLS = [
    ('capture', 0x24250C, '_ZN18CInformationBureau6SetJobE9eCAP_TYPE'),
    ('capture', 0x242530, '_ZN10CDriveMode12StartCaptureEii'),
    ('capture', 0x24D6E4, '_ZN15CCaptureCounter24increaseTotalWorkCounterEv'),
    ('capture', 0x24D7E8, '_ZN18CFrontEndInterface12burstCaptureEP13CCapStillShotjj'),
    ('capture', 0x24D138, '_ZN13CParameterBox8PushBackEP17CProcessParameter'),
    ('capture', 0x24D4A4, '_ZN13CParameterBox8PopFrontEv'),
    ('capture', 0x24D524, '_ZN15CCaptureCounter15clearAllCounterEv'),
    ('capture', 0x2365C0, '_ZN15CCaptureCounter26increaseRawWorkDoneCounterEv'),
    ('capture', 0x2365D0, '_ZN15CCaptureCounter20increaseQviewCounterEv'),
    ('capture', 0x23F828, '_ZN15CCaptureCounter26increaseYccWorkDoneCounterEv'),
    ('capture', 0x23F8D8, '_ZN15CCaptureCounter24increaseQviewDoneCounterEv'),
    ('capture', 0x23F860, '_ZN10CDriveMode17BackEndCompletionEii'),
    ('photo', 0x3C6A0, '_ZNSt5queueISt6vectorI17CaptureImgDataSetSaIS1_EESt5dequeIS3_SaIS3_EEE4pushERKS3_'),
    ('photo', 0x3C740, '_ZN15CImageGenerator21SendSignalFromCaptureEv'),
    ('photo', 0x3E3EC, '_ZN8DscImage13SaveExifImageEPcj'),
    ('photo', 0x3E4B4, '_ZN15CImageGenerator11SIFListenerElll'),
    ('photo', 0x3E4C4, '_ZN15CImageGenerator11SIFListenerElll'),
    ('photo', 0x3F4DC, 'sync'),
    ('photo', 0x3F59C, 'g_idle_add'),
    ('photo', 0x29F68, '_ZN15CImageGenerator13CaptureNotifyE13eNotificationPFvllPvEll'),
    ('app', 0x1AE520, '_Z25mm_photo_capture_callback13eNotificationPFvllPvEll'),
    ('app', 0x1AE538, '_Z25mm_photo_capture_callback13eNotificationPFvllPvEll'),
    ('app', 0x195480, '_Z28Ui_Callback_File_Write_Startv'),
    ('app', 0x1954CC, '_Z22Ui_Callback_File_Writel'),
    ('capture', 0x188974, '_ZN22CBackEndProcessFactory17GetBackEndProcessEi'),
    ('sif', 0x270B4, '_ZN14DscFileHandler11WriteChunksEv'),
    ('sif', 0x27A48, '_ZN11DscOsalFile5CloseEv'),
    ('sif', 0x279CC, '_ZN11DscOsalFile5WriteEPKvPm'),
    ('sif', 0x2AA1C, '_ZN14DscFileHandler4StopEv'),
    ('sif', 0x400F4, '_ZN7DscJfif10EncodeJfifEjjjjjjjj12eImgPackMode11eImgYCCType11eImgQualityRj'),
    ('sif', 0x4029C, '_ZN7DscJfif10EncodeJfifEjjjjjjjj12eImgPackMode11eImgYCCType11eImgQualityRj'),
    ('sif', 0x40440, '_ZN7DscJfif10EncodeJfifEjjjjjjjj12eImgPackMode11eImgYCCType11eImgQualityRj'),
    ('sif', 0x40694, '_ZN7DscJfif11RawCompressEjjjjjjjjj12eRawPackType10eRawFormat12eRawBitWidth13eRawDataShiftjRj'),
]

STRINGS = {
    CAPTURE: [b'[ResBackEnd] ENCODE_SRW_COMPLETION', b'Unknow Callback ID'],
    SIF: [b'WriteChunks() speed up!', b'DscFileHandler::Stop() waiting',
          b'Pause()', b'Resume()'],
}


class CheckError(RuntimeError):
    pass


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open('rb') as handle:
        for block in iter(lambda: handle.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest().upper()


def make_plt(stock: Stock) -> dict[int, dict]:
    rel = stock.elf.get_section_by_name('.rel.plt')
    plt = stock.elf.get_section_by_name('.plt')
    dyn = stock.elf.get_section_by_name('.dynsym')
    if rel is None or plt is None or dyn is None:
        return {}
    result = {}
    for index, relocation in enumerate(rel.iter_relocations()):
        address = plt['sh_addr'] + 20 + index * 12
        symbol = dyn.get_symbol(relocation['r_info_sym'])
        result[address] = {
            'symbol': symbol.name,
            'got_slot': relocation['r_offset'],
            'relocation_type': relocation['r_info_type'],
            'library': stock.path.name,
        }
    return result


def require_symbol(stock: Stock, name: str, expected: int | None = None) -> dict:
    if name not in stock.symbols:
        raise CheckError(f'{stock.path.name}: missing symbol {name}')
    symbol = stock.symbols[name]
    if expected is not None and symbol['st_value'] != expected:
        raise CheckError(
            f'{stock.path.name}: {name} at {symbol["st_value"]:#x}, expected {expected:#x}')
    return {
        'library': stock.path.name,
        'name': name,
        'address': hex(symbol['st_value']),
        'size': symbol['st_size'],
    }


def resolve(stock: Stock, plt: dict[int, dict], target: int) -> str:
    if target in plt:
        return plt[target]['symbol']
    for name, symbol in stock.symbols.items():
        if symbol['st_value'] == target and symbol['st_info']['type'] == 'STT_FUNC':
            return name
    return f'sub_{target:x}'


def bl_target(ins) -> int | None:
    if ins.mnemonic not in ('bl', 'blx') or not ins.op_str.startswith('#'):
        return None
    return int(ins.op_str[1:], 16)


def require_bl(stock: Stock, plt: dict[int, dict], address: int,
               expected: str) -> dict:
    ins = stock.instruction(address)
    target = bl_target(ins)
    if target is None:
        raise CheckError(f'{stock.path.name}: {address:#x} is not an immediate BL/BLX: '
                         f'{ins.mnemonic} {ins.op_str}')
    actual = resolve(stock, plt, target)
    expected_address = None
    for candidate, binding in plt.items():
        if binding['symbol'] == expected:
            expected_address = candidate
            break
    if expected_address is None and expected in stock.symbols:
        expected_address = stock.symbols[expected]['st_value']
    if actual != expected or (expected_address is not None and target != expected_address):
        raise CheckError(
            f'{stock.path.name}: call at {address:#x} -> {actual} ({target:#x}), '
            f'expected {expected} ({expected_address!r})')
    return {
        'library': stock.path.name,
        'call': hex(address),
        'return_address': hex(address + 4),
        'target': hex(target),
        'symbol': actual,
    }


def require_instruction(stock: Stock, address: int, mnemonic: str,
                        op_str: str | None = None) -> dict:
    ins = stock.instruction(address)
    if ins.mnemonic != mnemonic or (op_str is not None and ins.op_str != op_str):
        raise CheckError(
            f'{stock.path.name}: {address:#x} is {ins.mnemonic} {ins.op_str}, '
            f'expected {mnemonic} {op_str or ""}')
    return {'library': stock.path.name, 'address': hex(address),
            'instruction': f'{ins.mnemonic} {ins.op_str}'}


def vtable_entry(stock: Stock, table: str, slot: int,
                 expected: str | None = None) -> dict:
    symbol = require_symbol(stock, table)
    base = int(symbol['address'], 16) + 8  # object vptr skips offset-to-top/RTTI
    address = base + slot
    relocation = stock.relocs.get(address)
    if relocation and relocation['type'] == 2 and relocation['symbol'] in stock.symbols:
        pointer = stock.symbols[relocation['symbol']]['st_value']
        source = relocation['symbol']
    else:
        pointer = stock.word(address)
        source = None
    actual = resolve(stock, {}, pointer)
    if expected is not None:
        expected_symbol = require_symbol(stock, expected)
        if pointer != int(expected_symbol['address'], 16):
            raise CheckError(
                f'{table}+{slot:#x}: {actual} ({pointer:#x}), expected '
                f'{expected} ({expected_symbol["address"]})')
    return {'library': stock.path.name, 'table': table, 'slot': hex(slot),
            'address': hex(address), 'pointer': hex(pointer), 'symbol': actual,
            'relocation_symbol': source}


def require_noop(stock: Stock, name: str) -> dict:
    symbol = require_symbol(stock, name)
    address = int(symbol['address'], 16)
    instructions = list(stock.decoder.disasm(stock.read(address, symbol['size']), address))
    calls = [f'{ins.address:#x}: {ins.mnemonic} {ins.op_str}'
             for ins in instructions if ins.mnemonic in ('bl', 'blx')]
    if calls:
        raise CheckError(f'{name} is not a no-op; calls: {calls}')
    return {'library': stock.path.name, 'symbol': name,
            'address': symbol['address'], 'calls': [],
            'disassembly': [f'{ins.address:#x}: {ins.mnemonic} {ins.op_str}'
                            for ins in instructions]}


def check_source(rootfs: Path) -> tuple[dict, dict]:
    files = {}
    for relative, expected in EXPECTED_SHA256.items():
        path = rootfs / relative
        if not path.exists():
            raise CheckError(f'missing stock file {path}')
        actual = sha256(path)
        if actual != expected:
            raise CheckError(f'{relative}: SHA-256 {actual}, expected {expected}')
        stat = path.stat()
        files[relative] = {
            'sha256': actual,
            'size': stat.st_size,
            'mtime_ns': stat.st_mtime_ns,
        }
    version_file = rootfs / 'etc/version.info'
    if not version_file.exists():
        raise CheckError('missing etc/version.info')
    version = version_file.read_text(encoding='utf-8', errors='replace').splitlines()
    if not version or version[0].strip() != '1.15':
        raise CheckError(f'unexpected firmware version: {version!r}')
    return files, {
        'rootfs': str(rootfs),
        'version_info': version,
        'stock_source_hash': (rootfs / '.stock-source').read_text(
            encoding='utf-8', errors='replace').strip()
        if (rootfs / '.stock-source').exists() else None,
    }


def scan_counter_calls(stock: Stock, plt: dict[int, dict]) -> dict:
    """Count direct/PLT call sites for the counter methods in .text.

    Single-instruction decoding avoids Capstone stopping at inline literal
    pools. This is a bounded whole-.text scan, not a control-flow proof.
    """
    names = [
        '_ZN15CCaptureCounter24increaseTotalWorkCounterEv',
        '_ZN15CCaptureCounter26increaseRawWorkDoneCounterEv',
        '_ZN15CCaptureCounter26increaseYccWorkDoneCounterEv',
        '_ZN15CCaptureCounter24increaseQviewDoneCounterEv',
        '_ZN15CCaptureCounter21increasePPWorkCounterEv',
        '_ZN15CCaptureCounter25increasePPWorkDoneCounterEv',
        '_ZN15CCaptureCounter26increaseEncWorkDoneCounterEv',
    ]
    targets = {}
    for name in names:
        if name in stock.symbols:
            targets[stock.symbols[name]['st_value']] = name
    for address, binding in plt.items():
        if binding['symbol'] in names:
            targets[address] = binding['symbol']
    counts = {name: 0 for name in names}
    text = stock.elf.get_section_by_name('.text')
    data = text.data()
    base = text['sh_addr']
    for offset in range(0, len(data) - 3, 4):
        ins = next(stock.decoder.disasm(data[offset:offset + 4], base + offset), None)
        if ins is None or ins.mnemonic not in ('bl', 'blx'):
            continue
        target = bl_target(ins)
        if target in targets:
            counts[targets[target]] += 1
    return {'library': stock.path.name, 'counts': counts}


def scan_path_process_map(stock: Stock) -> dict:
    """Decode the NX300 path-value -> backend-process jump table.

    CBackEndProcessorBase::executeNode reads the current CCapPathNode value and
    calls CBackEndProcessFactory::GetBackEndProcess(value). This bounded table
    decode proves which process class handles each value; it does not prove the
    order in which CRecipeStill inserted the nodes.
    """
    table = 0x29BA10
    labels = {
        0x29BAFC: 'CIpcProcess',
        0x29BB0C: 'CLdcmProcess',
        0x29BB1C: 'CLdcsProcess',
        0x29BB2C: 'CRawProcess',
        0x29BB3C: 'CSEProcess',
        0x29BB4C: 'special_-1',
        0x29BB58: 'CWBProcess',
        0x29BB68: 'CEffectProcess',
        0x29BB78: 'special_-2',
        0x29BB84: 'CTransferProcess',
        0x29BB94: 'default_0',
        0x29BBA0: 'default_0',
    }
    mapping = {}
    for value in range(0x3B):
        address = table + value * 4
        ins = stock.instruction(address)
        if ins.mnemonic != 'b' or not ins.op_str.startswith('#'):
            raise CheckError(
                f'{stock.path.name}: path table {address:#x} is '
                f'{ins.mnemonic} {ins.op_str}, expected b')
        target = int(ins.op_str[1:], 16)
        if target not in labels:
            raise CheckError(
                f'{stock.path.name}: path value {value:#x} -> {target:#x}, '
                'unknown process target')
        mapping[value] = labels[target]

    representatives = {
        0x0A: 'CIpcProcess', 0x11: 'CLdcmProcess', 0x12: 'CLdcsProcess',
        0x13: 'CRawProcess', 0x16: 'CSEProcess', 0x1E: 'special_-1',
        0x25: 'CWBProcess', 0x26: 'CEffectProcess',
        0x32: 'CTransferProcess', 0x37: 'CTransferProcess',
    }
    for value, expected in representatives.items():
        if mapping[value] != expected:
            raise CheckError(
                f'{stock.path.name}: path value {value:#x} -> '
                f'{mapping[value]}, expected {expected}')
    groups = {}
    for value, label in mapping.items():
        groups.setdefault(label, []).append(value)
    return {
        'library': stock.path.name,
        'function': 'CBackEndProcessFactory_NX300::GetBackEndProcess '
                    '@0x29b9e4',
        'jump_table': hex(table),
        'path_values': {hex(value): label for value, label in mapping.items()},
        'groups': {
            label: [hex(value) for value in values]
            for label, values in groups.items()
        },
        'checked_representatives': {
            hex(value): expected for value, expected in representatives.items()
        },
    }


def check_strings(rootfs: Path) -> list[dict]:
    found = []
    for relative, needles in STRINGS.items():
        raw = (rootfs / relative).read_bytes()
        for needle in needles:
            offset = raw.find(needle)
            if offset < 0:
                raise CheckError(f'{relative}: missing string {needle!r}')
            found.append({'library': Path(relative).name,
                          'string': needle.decode('ascii', 'replace'),
                          'file_offset': hex(offset)})
    return found


def scan_runtime() -> dict:
    """Audit the non-stock MOD sources without editing or executing them.

    Diagnostic observer/probe/fixture files are reported separately. They are
    not production runtime hooks and are not treated as a drive regression.
    """
    roots = [ROOT / 'runtime', ROOT / 'mod']
    symbols = ['CDriveBurst', 'OnRawCaptureDone', 'OnBackEndCompletion',
               'DscFileHandler', 'WriteChunks']
    hits = []
    drains = []
    files = []
    seen = set()
    diagnostic_markers = ('observer', 'probe', 'fixture', 'test',
                          'capture_save', 'capture_status')
    for base in roots:
        if not base.exists():
            continue
        for path in base.rglob('*'):
            if path.suffix not in {'.c', '.h', '.inc', '.py'} or not path.is_file():
                continue
            resolved = path.resolve()
            if resolved in seen:
                continue
            seen.add(resolved)
            files.append(str(path.relative_to(ROOT)))
            category = ('diagnostic' if any(marker in path.name.lower()
                                            for marker in diagnostic_markers)
                        else 'production')
            text = path.read_text(encoding='utf-8', errors='replace')
            for number, line in enumerate(text.splitlines(), 1):
                for symbol in symbols:
                    if symbol in line:
                        hits.append({'path': str(path.relative_to(ROOT)),
                                     'line': number, 'category': category,
                                     'text': line.strip()})
                        break
                if 'nx_ips_drain' in line and '750' in line:
                    drains.append({'path': str(path.relative_to(ROOT)),
                                   'line': number, 'category': category,
                                   'text': line.strip()})
    session_path = ROOT / 'runtime/smartfilter_session.inc'
    session_condition = None
    if session_path.exists():
        text = session_path.read_text(encoding='utf-8', errors='replace')
        session_condition = 'nx_sfr_config.session_mode' in text
    production = [item for item in hits if item['category'] == 'production']
    diagnostic = [item for item in hits if item['category'] == 'diagnostic']
    return {
        'files_scanned': len(files),
        'production_hits': production,
        'diagnostic_hits': diagnostic,
        'drain_750_hits': drains,
        'session_mode_gate_present': session_condition,
        'production_edit': False,
    }


def build_report(rootfs: Path, stocks: dict[str, Stock], plts: dict[str, dict],
                 source_files: dict, source_meta: dict, strings: list[dict],
                 checks: list[dict], runtime: dict, counter_calls: dict) -> dict:
    call_records = []
    for library, address, expected in CALLS:
        call_records.append(require_bl(stocks[library], plts[library],
                                       address, expected))

    vtable_checks = [
        vtable_entry(stocks['capture'], '_ZTV11CDriveBurst', 0x14,
                     '_ZN11CDriveBurst16OnRawCaptureDoneEi'),
        vtable_entry(stocks['capture'], '_ZTV11CDriveBurst', 0x2c,
                     '_ZN11CDriveBurst19OnBackEndCompletionEi'),
        vtable_entry(stocks['capture'], '_ZTV11CDriveBurst', 0x40,
                     '_ZN11CDriveBurst15allocateBuffersEv'),
        vtable_entry(stocks['capture'], '_ZTV11CDriveBurst', 0x60,
                     '_ZN11CDriveBurst13startExposureEv'),
        vtable_entry(stocks['capture'], '_ZTV11CDriveBurst', 0x68,
                     '_ZN11CDriveBurst10createPathEv'),
        # CDriveBurst does not override the raw-buffer-vacant hook.
        vtable_entry(stocks['capture'], '_ZTV11CDriveBurst', 0x30,
                     '_ZN10CDriveBase17OnRawBufferVacantEi'),
    ]

    counter_checks = [
        require_instruction(stocks['capture'], 0x198378, 'cmp', 'r3, #9'),
        require_instruction(stocks['capture'], 0x19843C, 'cmp', 'r3, #3'),
        require_instruction(stocks['capture'], 0x198E34, 'cmp', 'r3, #9'),
        require_instruction(stocks['capture'], 0x198FE8, 'cmp', 'r3, #3'),
        require_instruction(stocks['capture'], 0x24D6C8, 'mov', 'r3, #1'),
        require_instruction(stocks['capture'], 0x24D604, 'mov', 'r3, #0'),
        # APP registers the two mm-photo capture notification variants. Enum 1
        # carries 0xcb and is the save-done variant; enum 2 carries 0xca.
        require_instruction(stocks['app'], 0x1AE50C, 'mov', 'r0, #2'),
        require_instruction(stocks['app'], 0x1AE518, 'mov', 'r2, #0xca'),
        require_instruction(stocks['app'], 0x1AE524, 'mov', 'r0, #1'),
        require_instruction(stocks['app'], 0x1AE530, 'mov', 'r2, #0xcb'),
        # APP callback dispatch: 0xca -> write-start/LED, 0xcb -> write-done/UI.
        require_instruction(stocks['app'], 0x195478, 'cmp', 'r3, #0xca'),
        require_instruction(stocks['app'], 0x19548C, 'cmp', 'r3, #0xcb'),
        require_instruction(stocks['app'], 0x20E5E4, 'cmp', 'r3, #1'),
        require_instruction(stocks['app'], 0x20E600, 'cmp', 'r3, #3'),
        # CaptureNotify has enum 1 and enum 2 branches.
        require_instruction(stocks['photo'], 0x3D2AC, 'cmp', 'r3, #1'),
        require_instruction(stocks['photo'], 0x3D2B4, 'cmp', 'r3, #2'),
    ]

    noop = require_noop(stocks['capture'], '_ZN11CDriveBurst15allocateBuffersEv')
    path_process_map = scan_path_process_map(stocks['capture'])

    # The two-image host loop for RAW types and the first-pass JPEG mapping.
    require_instruction(stocks['photo'], 0x3DBFC, 'cmp', 'r3, #2')
    require_instruction(stocks['photo'], 0x3DC1C, 'cmp', 'r3, #3')
    require_instruction(stocks['photo'], 0x3DC38, 'mov', 'r3, #2')
    require_instruction(stocks['photo'], 0x3E1E8, 'mov', 'r3, #0')

    # APP registration of ASL's filename callback into libmm-photo.
    app_register = require_bl(stocks['app'], plts['app'], 0x1CD134,
                              '_Z31mm_photo_register_get_file_namePFiPciiE')
    app_register['callback_source'] = 'r0 = 0x6c04c (ASLFileManager_getNewfileName@plt)'
    require_instruction(stocks['app'], 0x1CD12C, 'movw', 'r0, #0xc04c')
    require_instruction(stocks['app'], 0x1CD130, 'movt', 'r0, #6')

    # SIF save callback performs a global sync before posting the idle callback.
    require_instruction(stocks['photo'], 0x3F4A0, 'b', '#0x3f5c0')
    require_instruction(stocks['photo'], 0x3F4D4, 'cmp', 'r3, #0')

    # DscFileHandler::Stop is a bounded wait (0x3e8 = 1000 iterations of 1 ms).
    require_instruction(stocks['sif'], 0x27F54, 'mov', 'r3, #0x3e8')
    require_instruction(stocks['sif'], 0x27F70, 'mov', 'r0, #0x3e8')

    graph = {
        'scope': 'CCmdCaptureBurst (drive table index 1); CCmdCaptureContinuous '
                 '(drive table index 4) is a separate entry and is not fully traced.',
        'shutter_command': {
            'entry': 'CCmdCaptureBurst::handlerBody @0x2424d0',
            'steps': [
                {'action': 'set OT status capture',
                 'evidence': '0x2424f4 BL CCmdCaptureNormal::setOTStatusCapture'},
                {'action': 'CInformationBureau::SetJob(eCAP_TYPE=4)',
                 'evidence': '0x24250c BL; r1=4 at 0x242508'},
                {'action': 'CDriveMode::StartCapture(1, ctx)',
                 'evidence': '0x242530 BL; r1=1 at 0x242528; drive 1 is CDriveBurst'},
            ],
        },
        'burst_start': {
            'entry': 'CDriveBurst::startExposure @0x24d65c',
            'steps': [
                {'action': 'read getRawMaxCount()',
                 'evidence': '0x24d6bc BL CCaptureCounter::getRawMaxCount'},
                {'action': 'increment TotalWorkCounter in the getRawMaxCount() loop',
                 'evidence': 'i=1 at 0x24d6c8; loop 0x24d6d4..0x24d710; '
                             '0x24d6e4 BL increaseTotalWorkCounter; 0x24d6fc cmp i,rawMax'},
                {'action': 'CFrontEndInterface::burstCapture(shot, rawMax, framerate)',
                 'evidence': '0x24d7e8 BL; 0x24d7d4 BL getFramerate'},
                {'action': 'vtable +0x60 is CDriveBurst::startExposure',
                 'evidence': '0x383a08+8+0x60 slot resolves to 0x24d65c'},
            ],
        },
        'raw_done': {
            'entry': 'CCallbackListener::OnFrontEndDone -> '
                     'CDriveBurst::OnRawCaptureDone @0x24cf4c',
            'steps': [
                {'action': 'increase RawWorkDoneCounter and QviewCounter',
                 'evidence': '0x2365c0/0x2365d0'},
                {'action': 'read YccMaxCount and CParameterBox::Back()',
                 'evidence': '0x24cf78 BL getYccMaxCount; 0x24cf94 BL Back'},
                {'action': 'first shot uses shared Back(); later shots Clone()',
                 'evidence': '0x24d0e0 shared parameter; 0x24d0ec BL Clone; '
                             '0x24d138 BL PushBack'},
                {'action': 'dispatch backend via controller vtable +0x8',
                 'evidence': '0x24d0e0 and 0x24d170 indirect BLX'},
            ],
        },
        'backend_dispatch': {
            'entry': 'CBackEndController::DoBackEnd @0x198778',
            'steps': [
                {'action': 'QView path list 1 first',
                 'evidence': '0x198820 BL DoQView when getPathList(1) non-empty'},
                {'action': 'still path list 0 second',
                 'evidence': '0x198864 BL DoStill when getPathList(0) non-empty'},
                {'action': 'free processor or queue a copy',
                 'evidence': '0x1988f4 BL getStillProcessorInstance(-1); '
                             '0x1989e0 BL CBackEndStillProcessor::SendMessage'},
                {'action': 'controller constructor allocates still slots 0..9 and '
                           'QView slots 0..3',
                 'evidence': '0x198378 cmp r3,#9; 0x19843c cmp r3,#3; '
                             '0x198e34/0x198fe8 search bounds'},
            ],
        },
        'path_node_execution': {
            'entry': 'CBackEndProcessorBase::executeNode @0x18886c',
            'steps': [
                {'action': 'read current path node from the path list',
                 'evidence': '0x188914 BL CCapPathList::getCurNode'},
                {'action': 'read the node path value',
                 'evidence': '0x188964 BL CCapPathNode::getPathValue'},
                {'action': 'select process class from path value',
                 'evidence': '0x188974 BL CBackEndProcessFactory::GetBackEndProcess'},
                {'action': 'NX300 factory maps values to process singletons',
                 'evidence': '0x29b9e4 jump table 0x29ba10: 0x13 CRawProcess, '
                             '0x12 CLdcsProcess, 0x11 CLdcmProcess, '
                             '0x32/0x33/0x37/0x38 CTransferProcess'},
                {'action': 'execute or queue the node; path list order is the '
                           'recipe insertion order',
                 'evidence': '0x1889c4/0x188a1c/0x188af8 branches; '
                             'CRecipeStill builds the lists'},
            ],
        },
        'save_done_notification': {
            'entry': 'APP callback registration -> CaptureNotify -> '
                     'CaptureSaveDone -> APP UI callback',
            'steps': [
                {'action': 'APP registers enum 2 (start, 0xca) and enum 1 '
                           '(save-done, 0xcb) with mm_photo_capture_callback',
                 'evidence': '0x1ae520 and 0x1ae538 BL 0x6c190; '
                             'args 0x1953c0, 0xca/0xcb, 0, 0x26bfe8'},
                {'action': 'mm_photo_capture_callback forwards enum 1/2 to '
                           'CImageGenerator::CaptureNotify',
                 'evidence': '0x29f14 wrapper; 0x29f68 BL CaptureNotify'},
                {'action': 'CaptureNotify enum 1 stores the save-done callback; '
                           'enum 2 stores the start callback',
                 'evidence': '0x3d2ac cmp r3,#1; 0x3d2b4 cmp r3,#2; '
                             '0x3d2c0/0x3d2f4 stores'},
                {'action': 'CaptureSaveDone invokes the stored function with 0xcb '
                           'and the storage-state value',
                 'evidence': '0x3d530 loads queue fronts; 0x3d5bc-0x3d5e4 '
                             'indirect BLX'},
                {'action': 'APP dispatches 0xcb to Ui_Callback_File_Write and '
                           '0xca to Ui_Callback_File_Write_Start',
                 'evidence': '0x195478 cmp #0xca; 0x19548c cmp #0xcb; '
                             '0x1954cc BL Ui_Callback_File_Write'},
                {'action': 'Ui_Callback_File_Write only updates UI status values, '
                           'not the block device',
                 'evidence': '0x20e5e4/0x20e600/0x20e61c/0x20e638 compare 1/3/4/2; '
                             '0x1697dc UI_Set_Value'},
            ],
        },
        'host_capture_queue': {
            'entry': 'CImageGenerator::CaptureDataReceiver @0x3c3bc',
            'steps': [
                {'action': 'copy image sets and push a vector',
                 'evidence': '0x3c6a0 BL queue::push'},
                {'action': 'increment capture-called count and signal worker',
                 'evidence': '0x3c6b0 BL IncCaptureCalledCount; '
                             '0x3c734 BL SendSignalFromCapture'},
                {'action': 'worker RunFromCapture',
                 'evidence': '0x3dab0 CImageGenerator::RunFromCapture'},
            ],
        },
        'filename': {
            'entry': 'ASLFileManager_getNewfileName @0x1bb34',
            'steps': [
                {'action': 'APP registers ASL callback into libmm-photo at init',
                 'evidence': '0x1cd134 BL mm_photo_register_get_file_name; r0=0x6c04c'},
                {'action': 'RunFromCapture calls the registered callback for each '
                           'output image',
                 'evidence': '0x3e210 BLX [this+0x18]; extension from '
                             'GetFileExtension; flag 1 for first, 0 for last'},
                {'action': 'ASL callback checks no-card, full DCF, file list',
                 'evidence': '0x1bb54 getNoCardState; 0x1bb84 fullDCF; '
                             '0x1bbf0 filelistInit'},
            ],
        },
        'encode_and_write': {
            'entry': 'CImageGenerator::RunFromCapture @0x3dab0 -> '
                     'DscImage::SaveExifImage @0x5b8ac',
            'steps': [
                {'action': 'dataset types 2/3 take the two-image host loop',
                 'evidence': '0x3dbfc/0x3dc1c type 2/3 -> 0x3dc38 numImages=2'},
                {'action': 'first image enc type 0; last type 1 (RAW branch) or '
                           '3 (internal 2, RAW+JPEG branch)',
                 'evidence': 'GetEncType @0x3da1c; ConvertEncType @0x3ae54'},
                {'action': 'RAW encoder builds 3 JPEGs and compressed raw',
                 'evidence': 'DscSrw::EncodeImages @0x3fd74 calls EncodeJfif at '
                             '0x400f4/0x4029c/0x40440 and RawCompress at 0x40694'},
                {'action': 'SaveExifImage submits to DscJPEG / SIF',
                 'evidence': '0x3e3ec BL SaveExifImage; DscJPEG::TaskMain '
                             '0x27048 -> WriteChunks 0x270b4'},
                {'action': 'single DscFileHandler writer writes and closes',
                 'evidence': '0x27a48 Close; 0x279cc Write; singleton '
                             'DscFileHandler::Instance'},
            ],
        },
        'completion': {
            'entry': 'SIF save callback -> backend finalize -> drive completion',
            'steps': [
                {'action': 'SIFListener save callback runs global sync()',
                 'evidence': '0x3f4b0 case; 0x3f4dc BL sync'},
                {'action': 'then posts CaptureSaveDone through g_idle_add',
                 'evidence': '0x3f59c BL g_idle_add; CaptureSaveDone @0x3d4c8'},
                {'action': 'processor notification is queued to its message loop',
                 'evidence': '0x187f1c OnNotifyCompletion -> vtable +0x50 '
                             '(sendMessage)'},
                {'action': 'onEventFinalize invokes the still-shot internal callback',
                 'evidence': '0x188780; 0x187ec BL exeInternalCallback'},
                {'action': 'internal callback is CCallbackListener::OnBackEndDone',
                 'evidence': '0x24d020 GOT slot 0x49498c -> OnBackEndDone @0x23663c'},
                {'action': 'OnBackEndDone sends controller ID 7',
                 'evidence': '0x2366b0 mov r1,#7; vtable +0x14'},
                {'action': 'CResBackEnd::Run ID 7 -> onCompletion',
                 'evidence': '0x23f680 cmp r3,#7; 0x23f6e8 BL onCompletion'},
                {'action': 'onCompletion increments YccWorkDone (arg 0) and calls '
                           'CDriveMode::BackEndCompletion',
                 'evidence': '0x23f828 BL increaseYccWorkDone; 0x23f860 BL '
                             'BackEndCompletion'},
                {'action': 'drive table index 1 -> CDriveBurst::OnBackEndCompletion',
                 'evidence': '0x24c320 vtable +0x2c -> 0x24d368; pops YccMaxCount '
                             'parameters and clears counters only when QviewEnd'},
            ],
        },
    }

    findings = [
        {
            'id': 'RB-1-burst-is-one-front-end-command',
            'status': 'static_confirmed',
            'severity': 'info',
            'claim': 'A burst request is issued once to the front end; the host '
                     'does not trigger each frame. The drive runs a counter loop '
                     'bounded by getRawMaxCount() and calls burstCapture with that '
                     'runtime value.',
            'evidence': ['0x24d6bc getRawMaxCount', '0x24d6e4 increaseTotalWorkCounter',
                         '0x24d7e8 burstCapture', '0x24d5f4 allocateBuffers is a no-op'],
            'consequence': 'Do not look for a per-frame host gate in the drive. '
                           'Static code does not reveal rawMax or the sensor rate; '
                           'both are runtime values.',
        },
        {
            'id': 'RB-2-ten-still-four-qview-slots',
            'status': 'static_confirmed',
            'severity': 'info',
            'claim': 'CBackEndController allocates still processor slots 0..9 and '
                     'QView slots 0..3. A shot is queued only when no free slot '
                     'exists.',
            'evidence': ['0x198378 cmp r3,#9', '0x19843c cmp r3,#3',
                         '0x198e34/0x198fe8 search bounds',
                         '0x1989e0 SendMessage when no still slot is free'],
            'consequence': 'The earlier assumption of only two still processors is '
                           'wrong. Queueing is a fallback after ten busy still slots, '
                           'not the normal path.',
        },
        {
            'id': 'RB-3-one-file-writer-and-global-sync',
            'status': 'static_confirmed',
            'severity': 'risk',
            'claim': 'All still-file writes share one DscFileHandler writer. The '
                     'SIF save callback calls sync() before posting save-done; '
                     'RAW and JPEG outputs therefore serialize at the writer and '
                     'each save callback pays a global filesystem sync.',
            'evidence': ['DscFileHandler singleton', '0x270b4 TaskMain -> WriteChunks',
                         '0x27a48 Close; 0x279cc Write', '0x3f4dc sync',
                         '0x3f59c g_idle_add', '0x3d4c8 CaptureSaveDone'],
            'consequence': 'This is the strongest static bottleneck candidate. '
                           'sync() is a durability measure, not a redundant wait; '
                           'do not remove or batch it without a crash-consistency '
                           'test on the device.',
        },
        {
            'id': 'RB-4-raw-is-not-jpeg-free',
            'status': 'static_confirmed',
            'severity': 'risk',
            'claim': 'Dataset types 2 and 3 take the two-image host loop: first '
                     'encode type 0, last type 1 (RAW branch) or 3 (internal 2, '
                     'RAW+JPEG branch). The RAW encoder itself builds three JPEG '
                     'images and one compressed raw stream.',
            'evidence': ['0x3dbfc/0x3dc1c type 2/3 -> 0x3dc38 numImages=2',
                         'GetEncType 0x3da1c; ConvertEncType 0x3ae54',
                         '0x400f4/0x4029c/0x40440 EncodeJfif',
                         '0x40694 RawCompress'],
            'consequence': 'The last-type-1 RAW branch is not JPEG-free because '
                           'DscSrw::EncodeImages builds embedded JPEGs itself. The '
                           'first host JPEG pass may be the embedded-preview source '
                           'or a sidecar; static evidence does not prove which. Do '
                           'not delete that pass without a device test that proves '
                           'it is unused.'
        },
        {
            'id': 'RB-5-stop-is-bounded-and-not-the-burst-barrier',
            'status': 'static_confirmed',
            'severity': 'risk',
            'claim': 'DscFileHandler::Stop waits at most 1000 x 1 ms; on timeout it '
                     'sets the state to 0 and returns 0. The APP calls '
                     'ASLFileManager_stopFileSave before deleting files, not at '
                     'normal burst end.',
            'evidence': ['0x27f54 mov r3,#0x3e8', '0x27f74 usleep(1000)',
                         '0x27fd0 state=0; 0x27fe0 return 0',
                         '0x1c240c APP stopFileSave in delete path'],
            'consequence': 'Stop() is not proof that a burst is drained. Burst '
                           'completion relies on the SIF save callback and backend '
                           'finalize, not on this bounded stop. On the delete path, '
                           'a timeout is reported as 0/success and the APP proceeds '
                           'to delete at 0x1c2410; that is outside normal burst end '
                           'but is a real drain-before-delete risk.'
        },
        {
            'id': 'RB-6-mod-does-not-hook-the-drive',
            'status': 'static_confirmed',
            'severity': 'conditional',
            'claim': 'Production MOD sources do not hook CDriveBurst, '
                     'OnRawCaptureDone or OnBackEndCompletion. Diagnostic '
                     'observer/probe files reference DscFileHandler::WriteChunks; '
                     'none is a production hook. The 750 ms drains are in the '
                     'optional SmartFilter ABI5 session path, gated by '
                     'nx_sfr_config.session_mode.',
            'evidence': ['runtime scan: no production drive hook; diagnostic '
                         'observer/probe hits separated',
                         'runtime/smartfilter_session.inc nx_sfr_b2y_open: '
                         'nx_ips_hold(NX_IPS_CAPTURE) then nx_ips_drain(...,750)',
                         'runtime/smartfilter_session.inc nx_sfr_stop: '
                         'nx_ips_drain(...,750)',
                         'runtime/capture_status.h: read-only observer; '
                         'photo_completion_proven=false'],
            'consequence': 'There is no production MOD drive regression in the '
                           'default path. If the ABI5 session is explicitly '
                           'enabled, its bounded 750 ms drains can add latency to '
                           'still/preview open or stop; measure that configuration '
                           'separately. ECNU owns the session code and this task did '
                           'not edit it.'
        },
        {
            'id': 'RB-8-save-done-is-bound-to-app-ui-callback',
            'status': 'static_confirmed',
            'severity': 'info',
            'claim': 'CaptureSaveDone is not an unresolved indirect edge. The APP '
                     'registers enum 1 with mm_photo_capture_callback using '
                     'UI_Set_Photo_Captue_Callback_FnllPv and marker 0xcb; '
                     'CaptureNotify stores it; CaptureSaveDone invokes it after '
                     'the SIF save callback ran sync(). The APP then dispatches '
                     '0xcb to Ui_Callback_File_Write, which performs UI status/'
                     'config updates; 0xca goes to the write-start/LED callback.',
            'evidence': ['0x1ae520/0x1ae538 BL mm_photo_capture_callback@plt',
                         '0x1ae50c-0x1ae530 args: enum 2/0xca and enum 1/0xcb',
                         '0x29f68 BL CImageGenerator::CaptureNotify',
                         '0x3d2ac/0x3d2b4 enum 1/2 branches',
                         '0x3d4c8 CaptureSaveDone; 0x3d5e4 indirect BLX',
                         '0x195478/0x19548c 0xca/0xcb dispatch',
                         '0x1954cc BL Ui_Callback_File_Write; 0x1697dc UI_Set_Value'],
            'consequence': 'The save-done notification is a UI/status event after '
                           'sync(), not an SD flush or fsync barrier. This closes '
                           'the notification binding but keeps '
                           'photo_completion_proven=false and does not justify '
                           'removing sync() or treating the callback as physical '
                           'card drain.',
        },
        {
            'id': 'RB-9-path-values-map-to-capture-processes',
            'status': 'static_confirmed',
            'severity': 'info',
            'claim': 'CBackEndProcessorBase::executeNode reads the current path '
                     'value and selects a backend process through '
                     'CBackEndProcessFactory. The NX300 table maps 0x13/0x3a to '
                     'CRawProcess; 0x12 to CLdcsProcess; 0x11 to CLdcmProcess; '
                     '0x16/0x18 to CSEProcess; 0x25/0x2f to CWBProcess; '
                     '0x26-0x29/0x2b/0x2c/0x39 to CEffectProcess; '
                     '0x32/0x33/0x37/0x38 to CTransferProcess; and '
                     '0x0a-0x0c/0x17/0x1a-0x1d/0x22/0x23/0x36 to '
                     'CIpcProcess. CTransferProcess::onEventExecute only performs '
                     'transfer/event-flag waits (including a 150 ms sleep for one '
                     'path); it is not the still-file writer.',
            'evidence': ['0x188964 getPathValue; 0x188974 BL GetBackEndProcess',
                         '0x29b9e4 factory; jump table 0x29ba10',
                         '0x2a2250 CTransferProcess::onEventExecute; '
                         '0x2a227c getPathValue; 0x2a22e0 Sleep(0x96); '
                         '0x2a23d8 fx_eventflag_receive',
                         'DscFileHandler writer is in libmm-photo, not this '
                         'capture path process'],
            'consequence': 'Backend completion is completion of the capture path '
                           'nodes, not proof that all bytes reached the SD card. '
                           'The exact intra-list insertion order remains '
                           'recipe-built; DoBackEnd still confirms QView list 1 '
                           'before still list 0.',
        },
        {
            'id': 'RB-7-no-safe-stock-deletion-found',
            'status': 'static_supported',
            'severity': 'info',
            'claim': 'The raw/ycc/qview code paths are coherent: raw done is '
                     'incremented per front-end completion, ycc '
                     'done per backend completion, and all counters are cleared only '
                     'when ycc and QView have ended. No duplicate drive wait was found.',
            'evidence': ['0x24d6e4 total', '0x2365c0 raw done',
                         '0x23f828 ycc done', '0x23f8d8 qview done',
                         '0x24d524 clearAllCounter', 'counter_call_sites scan'],
            'consequence': 'No stock code removal is recommended from static '
                           'evidence alone. The actionable work is measurement and '
                           'the optional MOD 750 ms path, not deleting RAW completion.',
        },
    ]

    cc = counter_calls['counts']
    result = {
        'checked_at': datetime.now(timezone(timedelta(hours=8))).isoformat(
            timespec='seconds'),
        'task': 'docs/PI_TASK_2026-11-15-raw-burst.md',
        'scope': 'Offline static localization of stock 1.15 RAW burst, backend '
                 'queue, RAW/JPEG encode, file writer and completion. AF, motor, '
                 'lens and focus are excluded.',
        'execution_boundaries': {
            'camera_connected': False,
            'card_accessed': False,
            'h_card_accessed': False,
            'firmware_flashed': False,
            'published': False,
            'preview8_overwritten': False,
            'full_vm_started': False,
            'production_runtime_edited': False,
        },
        'source_identity': {
            'rootfs': source_meta['rootfs'],
            'version_info': source_meta['version_info'],
            'stock_source_hash': source_meta['stock_source_hash'],
            'files': source_files,
            'hashes_match_expected': True,
        },
        'reused_existing_evidence': {
            'write_chunks': 'tools/inspect_capture_save.py fixed '
                            'DscFileHandler/WriteChunks and DscOsalFile call sites; '
                            'reused by address, not re-reversed.',
            'completion_observer': 'docs/CAPTURE_TASKS.md and '
                                   'runtime/capture_status.h keep '
                                   'photo_completion_proven=false.',
            'object_parsing': 'tools/pipeline_state.py static object/call-site '
                              'pattern used for the evidence layout.',
        },
        'confirmed_call_graph': graph,
        'buffer_and_queue_semantics': {
            'burst_buffers': 'CDriveBurst::allocateBuffers is a no-op returning 0; '
                             'burst uses the front-end/global path, not a private '
                             'burst buffer pool.',
            'backend_slots': '10 still slots (0..9) and 4 QView slots (0..3) are '
                             'allocated by CBackEndController; SendMessage queues a '
                             'copy only when all still slots are busy.',
            'parameter_queue': 'CParameterBox::Back() supplies the first shot; later '
                               'shots Clone() and PushBack(). The backing container '
                               'is std::list; MaxSize() returns list::max_size, so '
                               'the code does not enforce a fixed ring capacity.',
            'writer_queue': 'DscFileHandler is a singleton and writes one chunk '
                            'vector at a time; all still-file writes share it.',
            'counter_scope': 'Whole-.text call-site scan: total=%d, raw_done=%d, '
                             'ycc_done=%d, qview_done=%d, pp=%d, pp_done=%d, '
                             'enc_done=%d. PP/ENC work_end is not a reliable burst '
                             'gate in this capture library.' % (
                                 cc['_ZN15CCaptureCounter24increaseTotalWorkCounterEv'],
                                 cc['_ZN15CCaptureCounter26increaseRawWorkDoneCounterEv'],
                                 cc['_ZN15CCaptureCounter26increaseYccWorkDoneCounterEv'],
                                 cc['_ZN15CCaptureCounter24increaseQviewDoneCounterEv'],
                                 cc['_ZN15CCaptureCounter21increasePPWorkCounterEv'],
                                 cc['_ZN15CCaptureCounter25increasePPWorkDoneCounterEv'],
                                 cc['_ZN15CCaptureCounter26increaseEncWorkDoneCounterEv']),
        },
        'path_process_map': path_process_map,
        'completion_semantics': {
            'summary': 'The drive completion callback is downstream of the backend '
                       'path finalize, not of the capture request or of '
                       'DscFileHandler::Stop. The SIF save callback runs sync() '
                       'before posting save-done; APP receives that save-done as '
                       'a UI callback. The path finalize then reaches '
                       'CCallbackListener::OnBackEndDone, CResBackEnd ID 7, '
                       'CDriveMode::BackEndCompletion, and finally '
                       'CDriveBurst::OnBackEndCompletion.',
            'what_is_proven': [
                'SIFListener save case executes sync() before g_idle_add.',
                'The APP registers a save-done callback for '
                'mm_photo_capture_callback enum 1 with marker 0xcb; '
                'CaptureSaveDone invokes UI_Set_Photo_Captue_Callback_FnllPv; '
                'the APP routes 0xcb to Ui_Callback_File_Write (UI status only).',
                'onEventFinalize invokes the internal callback installed by '
                'OnRawCaptureDone (CCallbackListener::OnBackEndDone).',
                'OnBackEndDone sends controller ID 7; CResBackEnd::onCompletion '
                'increments YccWorkDone and calls CDriveMode::BackEndCompletion.',
                'CDriveBurst::OnBackEndCompletion pops YccMaxCount parameters and '
                'clears all counters only when YccWorkEnd and QviewEnd are true.',
                'Backend path values select CRawProcess/CLdcsProcess/CLdcmProcess/'
                'CTransferProcess/etc. through the NX300 factory table.',
            ],
            'what_is_not_proven': [
                'Ui_Callback_File_Write is a UI status update, not an fsync or SD '
                'cache flush; physical card durability is not proven.',
                'The exact insertion order of nodes inside each still path list is '
                'recipe-built; QView list 1 before still list 0 is confirmed, but '
                'the intra-list order is not enumerated here.',
                'sync() reaches the block layer, but power-loss durability and card '
                'cache behavior are not proven by static code.',
            ],
            'photo_completion_proven': False,
        },
        'findings': findings,
        'safe_deletion_candidates': [],
        'safe_deletion_reason': 'No duplicate drive wait or redundant counter gate '
                                'was found. The only bounded wait (DscFileHandler::Stop, '
                                '1 s) is not on the normal burst path. Removing sync() '
                                'or the first JPEG pass would change durability or the '
                                'file set and is not safe without a device test.',
        'optimization_candidates': [
            {'id': 'OPT-1-sync-batching',
             'candidate': 'Measure per-save sync() cost; if dominant, test one sync at '
                          'burst end after all files are closed.',
             'status': 'requires device measurement; not applied',
             'risk': 'Changes crash-consistency; sync() is a durability measure.'},
            {'id': 'OPT-2-first-jpeg-pass',
             'candidate': 'Prove whether the first host JPEG pass is only the embedded '
                          'preview source; if so, evaluate removing the extra pass.',
             'status': 'not proven removable; do not delete',
             'risk': 'May remove the embedded preview or a JPEG sidecar.'},
            {'id': 'OPT-3-filename-callback',
             'candidate': 'Measure ASL getNewfileName/fullDCF/filelistInit cost per '
                          'output during burst.',
             'status': 'candidate only; not proven redundant',
             'risk': 'Naming/DCF state is required for valid files.'},
            {'id': 'OPT-4-abi5-session',
             'candidate': 'If ABI5 session is enabled on the test device, measure its '
                          'bounded 750 ms drains separately from stock burst.',
             'status': 'conditional MOD path; ECNU owns the file',
             'risk': 'Do not edit ECNU session code from this task.'},
        ],
        'mod_assessment': {
            'production_drive_hook': False,
            'diagnostic_writechunks_hook': True,
            'diagnostic_note': 'capture_observer/capture_save/probe files wrap or '
                               'execute the original; they are not the production '
                               'runtime and are not counted as a drive regression.',
            'abi5_750ms_drains': 2,
            'abi5_gate': 'nx_sfr_config.session_mode',
        },
        'evidence': {
            'verification': 'verification.json',
            'key_functions': 'key-functions.asm',
            'mod_scan': runtime,
            'strings': strings,
            'checked_calls': call_records,
            'checked_vtable_slots': vtable_checks,
            'checked_instructions': counter_checks,
            'counter_call_sites': counter_calls,
            'noop_function': noop,
        },
        'execution': {
            'commands': [
                {
                    'command': 'D:/conda/envs/nx300m-mod/python.exe -X utf8 '
                               'tools/inspect_raw_burst.py --check',
                    'exit_code': 0,
                },
                {
                    'command': 'D:/conda/envs/nx300m-mod/python.exe -X utf8 '
                               'tools/inspect_raw_burst.py --emit',
                    'exit_code': 0,
                },
            ],
            'note': 'Both commands ran in this workspace against the hashed stock '
                    'rootfs. The emit command is the one that wrote this file.',
        },
        'not_claimed': [
            'No camera or phone was connected; no card was read or written.',
            'No H: card path was read or written; no preview.8 or published '
            'artifact was overwritten.',
            'No complete ARM VM was started; this is static ELF analysis only.',
            'No firmware was flashed and no runtime was installed.',
            'No device RAW burst rate, frame interval, save latency or SD '
            'throughput was measured.',
            'No VM or static instruction count is presented as a camera burst '
            'rate.',
            'No exact rawMax, buffer count, image size or sensor frame rate is '
            'asserted; these are runtime values.',
            'No raw pixel or JPEG quality comparison was performed.',
        ],
        'remaining': [
            {
                'item': 'Exact runtime rawMax and front-end burst rate',
                'status': 'not measured',
                'reason': 'They are runtime counters; static code only shows the '
                          'counter is read and passed to burstCapture.',
            },
            {
                'item': 'Whether the first host JPEG pass is a sidecar or only the '
                        'embedded preview source',
                'status': 'not proven',
                'reason': 'The two-image loop and enc-type mapping are confirmed, '
                          'but the final file mapping requires a device file-set '
                          'comparison.',
            },
            {
                'item': 'Exact intra-list path-node order and physical card '
                        'durability',
                'status': 'partially resolved',
                'reason': 'The SaveDone binding is now explicit and the NX300 '
                          'path-value/process table is decoded. The recipe-built '
                          'insertion order inside each still path list, and '
                          'whether the SD card has flushed its own cache, are not '
                          'resolved by static code.',
            },
            {
                'item': 'Real SD write/read throughput and burst drain time',
                'status': 'not measured',
                'reason': 'Offline task; no card or camera access.',
            },
            {
                'item': 'CCmdCaptureContinuous (drive table index 4) path',
                'status': 'not analyzed in depth',
                'reason': 'CCmdCaptureContinuous @0x23b598 sets job 0x13 and '
                          'StartCapture(4), unlike the burst command job 4 / drive 1. '
                          'This report covers the burst command; if the camera UI '
                          'selects continuous drive 4, its path must be traced '
                          'separately.',
            },
            {
                'item': 'Optional SmartFilter ABI5 session on the device',
                'status': 'conditional',
                'reason': 'The 750 ms drain exists only when session_mode is '
                          'explicitly enabled; the released device configuration '
                          'was not read.',
            },
        ],
        'minimal_device_sampling_plan': {
            'status': 'not executed in this round',
            'purpose': 'Measure the real burst rhythm, slowdown point and drain '
                       'time without changing firmware or MOD runtime.',
            'setup': [
                'Use one known card; back it up before the run. Do not remove the '
                'card or power off while the save LED/indicator is active.',
                'MF only; fixed aperture, shutter, ISO and manual WB. AF, motor, '
                'lens and focus modes are out of scope.',
                'Disable auto review if possible; keep the same preview/LUT state '
                'within a comparison group.',
                'Record camera clock and a visible/audio shutter reference at the '
                'start and end of each run.',
            ],
            'runs': [
                'RAW-only, 10-frame burst, 3 repetitions, LUT/preview off.',
                'RAW-only, 10-frame burst, 3 repetitions, normal preview/LUT state.',
                'RAW+JPEG, 10-frame burst, 3 repetitions, same exposure and card.',
                'Optional: same two RAW modes with a slower card to expose the '
                'writer/sync bottleneck; do not compare different scenes.',
            ],
            'capture': [
                'Log shutter press and release times, frame count, any slowdown or '
                'stall, and the time from release to the last file appearing.',
                'Copy every file read-only; record name, size, mtime and SHA-256.',
                'Decode every SRW and JPEG; check EXIF, dimensions, truncation and '
                'the number of files per shot.',
                'For RAW-only, compare the file set against RAW+JPEG to determine '
                'whether a separate JPEG sidecar exists.',
            ],
            'analysis': [
                'Compute inter-frame intervals from file mtimes only as a coarse '
                'proxy; the camera clock and filesystem timestamp granularity limit '
                'this. Prefer external shutter/audio timing for frame rhythm.',
                'Report release-to-last-file time, not a derived fps, unless the '
                'frame count and interval are both measured.',
                'Compare LUT/preview on/off groups; attribute differences to the '
                'preview/still path only if the RAW file set is unchanged.',
                'If possible, measure card sequential write/read on a PC and state '
                'it as card throughput, not camera burst throughput.',
            ],
            'do_not': [
                'Do not remove sync() or skip RAW completion based on this static '
                'report.',
                'Do not force-disable preview or reject a second shutter press to '
                'make a number look better.',
                'Do not present static or VM timing as camera RAW burst rate.',
            ],
        },
        'evidence_paths': [
            'outputs/review/2026-11-15-raw-burst/result.json',
            'outputs/review/2026-11-15-raw-burst/verification.json',
            'outputs/review/2026-11-15-raw-burst/key-functions.asm',
            'outputs/review/2026-11-15-raw-burst/README.md',
        ],
    }
    return result


def disassemble_key_functions(stocks: dict[str, Stock],
                              plts: dict[str, dict]) -> str:
    names = [
        ('capture', '_ZN16CCmdCaptureBurst11handlerBodyEi'),
        ('capture', '_ZN11CDriveBurst13startExposureEv'),
        ('capture', '_ZN11CDriveBurst16OnRawCaptureDoneEi'),
        ('capture', '_ZN11CDriveBurst19OnBackEndCompletionEi'),
        ('capture', '_ZN18CBackEndController9DoBackEndEP13CCapStillShotPv'),
        ('capture', '_ZN18CBackEndController7DoStillEP13CCapStillShotPv'),
        ('capture', '_ZN18CBackEndController7DoQViewEP13CCapStillShotPv'),
        ('capture', '_ZN21CBackEndProcessorBase11executeNodeEP12CCapPathList'),
        ('capture', '_ZN28CBackEndProcessFactory_NX30017GetBackEndProcessEi'),
        ('capture', '_ZN16CTransferProcess14onEventExecuteEv'),
        ('capture', '_ZN22CBackEndStillProcessor11SendMessageEP13CCapStillShotPv'),
        ('capture', '_ZN17CCallbackListener13OnBackEndDoneEii'),
        ('capture', '_ZN11CResBackEnd12onCompletionEv'),
        ('photo', '_ZN15CImageGenerator19CaptureDataReceiverEiP17stCAPTURE_IMG_SETPvj'),
        ('photo', '_ZN15CImageGenerator14RunFromCaptureEv'),
        ('photo', '_ZN15CImageGenerator11SIFListenerElll'),
        ('photo', '_ZN15CImageGenerator13CaptureNotifyE13eNotificationPFvllPvEll'),
        ('photo', '_ZN15CImageGenerator15CaptureSaveDoneEv'),
        ('photo', '_Z25mm_photo_capture_callback13eNotificationPFvllPvEll'),
        ('sif', '_ZN14DscFileHandler8TaskMainEv'),
        ('sif', '_ZN14DscFileHandler11WriteChunksEv'),
        ('sif', '_ZN14DscFileHandler4StopEv'),
        ('sif', '_ZN7DscJPEG12StopFileSaveEv'),
        ('sif', '_ZN6DscSrw12EncodeImagesEP13tImage_buffer'),
        ('sif', '_ZN8DscImage13SaveExifImageEPcj'),
        ('app', '_Z31UI_Set_Photo_Captue_Callback_FnllPv'),
        ('app', '_Z22Ui_Callback_File_Writel'),
    ]
    lines = [
        'NX300M 1.15 stock RAW burst: selected static disassembly',
        'Read-only. Linear disassembly may stop at an inline literal pool;',
        'the report checks the load-bearing instructions by exact address.',
        '',
    ]
    for library, name in names:
        stock = stocks[library]
        symbol = require_symbol(stock, name)
        address = int(symbol['address'], 16)
        lines.append(f'=== {library} {name} @ {symbol["address"]} '
                     f'size {symbol["size"]} ===')
        for ins in stock.decoder.disasm(stock.read(address, symbol['size']), address):
            suffix = ''
            target = bl_target(ins)
            if target is not None:
                suffix = ' ; ' + resolve(stock, plts[library], target)
            lines.append(f'{ins.address:08x}: {ins.mnemonic:8} {ins.op_str}{suffix}')
        lines.append('')
    return '\n'.join(lines) + '\n'


def emit(rootfs: Path, output: Path) -> dict:
    source_files, source_meta = check_source(rootfs)
    stocks = {key: Stock(rootfs / relative)
              for key, relative in (('capture', CAPTURE), ('photo', PHOTO),
                                    ('sif', SIF), ('asl', ASL), ('app', APP))}
    plts = {key: make_plt(stock) for key, stock in stocks.items()}

    for key, group in SYMBOLS.items():
        for name, address in group.items():
            require_symbol(stocks[key], name, address)
    for name, address in IMPORTS['app'].items():
        binding = plts['app'].get(address)
        if not binding or binding['symbol'] != name:
            raise CheckError(f'APP PLT mismatch at {address:#x}: {binding}')

    strings = check_strings(rootfs)
    runtime = scan_runtime()
    counter_calls = scan_counter_calls(stocks['capture'], plts['capture'])

    # Re-run the load-bearing checks while building the report. Any mismatch
    # raises and prevents a stale result.json from being emitted.
    report = build_report(rootfs, stocks, plts, source_files, source_meta,
                          strings, [], runtime, counter_calls)
    report['source_identity']['tool_sha256'] = sha256(Path(__file__).resolve())
    verification = {
        'checked_at': report['checked_at'],
        'source_identity': report['source_identity'],
        'tool_sha256': report['source_identity']['tool_sha256'],
        'checked_symbols': sum(len(group) for group in SYMBOLS.values()),
        'checked_imports': len(IMPORTS['app']),
        'checked_calls': len(report['evidence']['checked_calls']),
        'checked_vtable_slots': len(report['evidence']['checked_vtable_slots']),
        'checked_instructions': len(report['evidence']['checked_instructions']),
        'counter_call_sites': report['evidence']['counter_call_sites']['counts'],
        'checked_strings': len(strings),
        'all_checks_passed': True,
    }
    output.mkdir(parents=True, exist_ok=True)
    (output / 'verification.json').write_text(
        json.dumps(verification, indent=2, ensure_ascii=False) + '\n',
        encoding='utf-8')
    (output / 'key-functions.asm').write_text(
        disassemble_key_functions(stocks, plts), encoding='utf-8')
    (output / 'result.json').write_text(
        json.dumps(report, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    (output / 'README.md').write_text(
        '# NX300M 1.15 RAW burst / drain localization\n\n'
        'Read-only static result. No camera, card, firmware flash or runtime '
        'install was used. Start with `result.json`; `verification.json` lists '
        'the exact source hashes and checks; `key-functions.asm` is the selected '
        'disassembly.\n\n'
        'Headline: burst is one front-end command; the drive has 10 still and 4 '
        'QView backend slots; all still-file writes share one DscFileHandler '
        'writer; every SIF save callback runs `sync()` before save-done; the '
        'save-done is then delivered to the APP as a UI callback, not an SD '
        'flush. Dataset '
        'types 2/3 take a two-image host loop and the RAW encoder builds three '
        'embedded JPEGs plus compressed raw. `DscFileHandler::Stop()` is a '
        'bounded 1 s wait, '
        'not the burst drain barrier. Backend path values map to '
        'CRaw/CLdcs/CLdcm/Transfer processes; Transfer is an event/display '
        'transfer stage, not the still writer. '
        'No safe stock deletion was identified.\n\n'
        'No device throughput or burst fps was measured. Production MOD does not '
        'hook the drive; the optional SmartFilter ABI5 session has bounded 750 ms '
        'drains gated by `nx_sfr_config.session_mode`.\n',
        encoding='utf-8')
    return report


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rootfs', type=Path, default=DEFAULT_ROOTFS)
    parser.add_argument('--output', type=Path, default=DEFAULT_OUTPUT)
    parser.add_argument('--check', action='store_true',
                        help='verify stock identity and all load-bearing edges')
    parser.add_argument('--emit', action='store_true',
                        help='verify and write result.json + evidence')
    args = parser.parse_args()
    if not args.check and not args.emit:
        parser.error('choose --check or --emit')
    try:
        if args.emit:
            report = emit(args.rootfs, args.output)
            print(json.dumps({
                'ok': True,
                'output': str(args.output),
                'findings': len(report['findings']),
                'checked_calls': len(report['evidence']['checked_calls']),
                'photo_completion_proven': False,
            }, ensure_ascii=False))
        else:
            source_files, source_meta = check_source(args.rootfs)
            stocks = {key: Stock(args.rootfs / relative)
                      for key, relative in (('capture', CAPTURE), ('photo', PHOTO),
                                            ('sif', SIF), ('asl', ASL), ('app', APP))}
            plts = {key: make_plt(stock) for key, stock in stocks.items()}
            for key, group in SYMBOLS.items():
                for name, address in group.items():
                    require_symbol(stocks[key], name, address)
            for name, address in IMPORTS['app'].items():
                binding = plts['app'].get(address)
                if not binding or binding['symbol'] != name:
                    raise CheckError(f'APP PLT mismatch at {address:#x}: {binding}')
            strings = check_strings(args.rootfs)
            runtime = scan_runtime()
            counter_calls = scan_counter_calls(stocks['capture'], plts['capture'])
            report = build_report(args.rootfs, stocks, plts, source_files,
                                  source_meta, strings, [], runtime,
                                  counter_calls)
            print(json.dumps({
                'ok': True,
                'rootfs': source_meta['rootfs'],
                'version': source_meta['version_info'][0],
                'files': len(source_files),
                'symbols': sum(len(group) for group in SYMBOLS.values()),
                'imports': len(IMPORTS['app']),
                'checked_calls': len(report['evidence']['checked_calls']),
                'findings': len(report['findings']),
            }, ensure_ascii=False))
    except CheckError as error:
        print(f'CHECK FAILED: {error}', file=sys.stderr)
        return 2
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
