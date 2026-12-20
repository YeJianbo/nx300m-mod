"""Build the standalone texture-JPEG re-save module and its ARM fixture.

Independent of the deployment packaging: produces only
outputs/firmware-runtime/texture-jpeg/{nx-texture-jpeg.so,texture-jpeg-probe.arm}
plus logs/report there. Does not deploy, restart a simulator, or write a card.

nx_texture.h is owned by the parent task. When runtime/nx_texture.h exists
it is used as-is; until then a clearly marked fixture-only stub with the
same packed-bit contract is generated under the output directory so the
glue can be built and exercised offline. The stub is never shipped.
"""
from __future__ import annotations
from wsl_paths import wsl_path

import argparse
import io
import json
import shutil
import shlex
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'outputs/firmware-runtime/texture-jpeg'

STUB_TEXTURE = r'''/* Generated fixture-only stub: runtime/nx_texture.h did not exist at
 * build time. Implements the documented packed-bit contract minimally
 * (deterministic per-pixel delta, padding untouched) so the JPEG glue in
 * runtime/nx_texture_jpeg.c can be exercised offline. Not for shipping. */
#ifndef NX_TEXTURE_H
#define NX_TEXTURE_H
struct nx_tex_work { unsigned state; unsigned char scratch[8192]; };
static inline int nx_tex_valid(unsigned fx) {
    return (fx>>16)==0 && (fx&3u)<=2u && ((fx>>2)&15u)<=10u &&
           ((fx>>8)&3u)<=2u && ((fx>>12)&15u)<=10u;
}
static inline int nx_tex_active(unsigned fx) { return nx_tex_valid(fx) && fx!=0; }
static inline int nx_tex_yuv(unsigned fx,unsigned char *y,unsigned char *uv,
        unsigned w,unsigned h,unsigned stride,unsigned subsample_y,
        unsigned seed,struct nx_tex_work *work) {
    if(!nx_tex_valid(fx) || !y || !uv || !work || !w || !h ||
            (w&1u) || (h&1u) || stride<w ||
            (subsample_y!=1u && subsample_y!=2u)) return -1;
    work->state=seed;
    unsigned grain=((fx>>6)&3u)+1u;
    for(unsigned row=0;row<h;row++) {
        for(unsigned x=0;x<w;x++) {
            unsigned hash=seed^(x*374761393u)^(row*668265263u);
            hash^=hash>>13;hash*=1274126177u;hash^=hash>>16;
            int delta=((int)(hash%7u)-3)*(int)grain;
            int v=(int)y[row*stride+x]+delta;
            y[row*stride+x]=(unsigned char)(v<0?0:v>255?255:v);
        }
    }
    unsigned uvrows=h/subsample_y;
    for(unsigned row=0;row<uvrows;row++)
        for(unsigned x=0;x<w;x++) {
            unsigned hash=seed^0x9e3779b9u^(x*2246822519u)^(row*3266489917u);
            hash^=hash>>15;
            int delta=((int)(hash%5u)-2)*(int)grain;
            int v=(int)uv[row*stride+x]+delta;
            uv[row*stride+x]=(unsigned char)(v<0?0:v>255?255:v);
        }
    return 0;
}
#endif
'''


def stock_headers() -> None:
    # Same vendor-extended decompress header as tools/build_jpeg_decode.py:
    # the stock libjpeg.so.8.3.0 adds 16 reserved bytes after scale_denom,
    # giving a 504-byte jpeg_decompress_struct. The compress struct used by
    # jpeg_cpu_adapter.c is unchanged by this patch.
    source = ROOT / 'work/reference/jpeg8-headers'
    target = OUT / 'jpeg8-stock'
    target.mkdir(parents=True, exist_ok=True)
    for name in ('jconfig.h', 'jmorecfg.h', 'jerror.h'):
        shutil.copyfile(source / name, target / name)
    header = (source / 'jpeglib.h').read_text(encoding='utf-8')
    before, after = header.split('struct jpeg_decompress_struct {', 1)
    needle = '  unsigned int scale_num, scale_denom; /* fraction by which to scale image */'
    if after.count(needle) != 1:
        raise RuntimeError('Unexpected IJG decompressor header')
    after = after.replace(needle, needle + '\n\n  /* Stock ARM vendor extension, zeroed by jpeg_CreateDecompress. */\n'
                          '  unsigned int nx_stock_vendor_reserved[4];', 1)
    (target / 'jpeglib.h').write_text(
        before + 'struct jpeg_decompress_struct {' + after,
        encoding='utf-8', newline='\n')


def inspect_artifact(path: Path) -> dict:
    record = {'file': path.name, 'bytes': path.stat().st_size}
    try:
        from elftools.elf.elffile import ELFFile
    except ImportError:
        return record
    elf = ELFFile(io.BytesIO(path.read_bytes()))
    record['machine'] = elf['e_machine']
    symbols = elf.get_section_by_name('.dynsym')
    names = {symbols.get_symbol(i).name for i in range(symbols.num_symbols())} if symbols else set()
    record['exports'] = sorted(n for n in names if n.startswith('nx_texture_jpeg'))
    needed_section = elf.get_section_by_name('.dynamic')
    if needed_section is not None:
        record['needed'] = [t.needed for t in needed_section.iter_tags() if t.entry.d_tag == 'DT_NEEDED']
    return record


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--probe', action='store_true', help='Run the bounded standalone ARM fixture under qemu-arm-static')
    args = parser.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    if not (ROOT / 'outputs/firmware-runtime/jpeg-encode/stock_quant_tables.h').is_file():
        # jpeg_cpu_adapter.c needs the HAL tables extracted by the existing
        # encoder build; run it once instead of duplicating the extractor.
        built = subprocess.run([sys.executable, str(ROOT / 'tools/build_jpeg_encode.py')])
        if built.returncode:
            return built.returncode
    stock_headers()
    # Modern toolchain headers redirect strtol to glibc 2.38 C23 ABI under
    # _GNU_SOURCE; the target uses the pre-C23 glibc 2.13 decimal parser
    # (same compat shim as tools/build_jpeg_encode.py).
    (OUT / 'stock_libc_compat.h').write_text(
        '#ifndef _GNU_SOURCE\n#define _GNU_SOURCE\n#endif\n#include <features.h>\n'
        '#undef __GLIBC_USE_C23_STRTOL\n#define __GLIBC_USE_C23_STRTOL 0\n', encoding='utf-8')
    texture_header = ROOT / 'runtime/nx_texture.h'
    stub_include = ''
    if texture_header.is_file():
        header_source = 'runtime/nx_texture.h'
    else:
        stub_dir = OUT / 'stub'
        stub_dir.mkdir(parents=True, exist_ok=True)
        (stub_dir / 'nx_texture.h').write_text(STUB_TEXTURE, encoding='utf-8', newline='\n')
        stub_include = f" -I{shlex.quote(wsl_path(stub_dir))}"
        header_source = 'generated fixture stub (runtime/nx_texture.h absent)'
    script = f'''set -eu
cd {shlex.quote(wsl_path(ROOT))}
tc=/opt/nx300m-toolchain/usr
rf=/opt/nx300m-lab/stock-1.15
export LD_LIBRARY_PATH="$tc/lib/x86_64-linux-gnu"
cc="$tc/bin/arm-linux-gnueabi-gcc"
base="-B$tc/lib/gcc-cross/arm-linux-gnueabi/14/ -std=gnu99 -O2 -Wall -Wextra -march=armv7-a -mfloat-abi=soft -fno-stack-protector -D_TIME_BITS=32 -D_FILE_OFFSET_BITS=64 -Ioutputs/firmware-runtime/texture-jpeg/jpeg8-stock -Ioutputs/firmware-runtime/jpeg-encode -Iruntime{stub_include} -include outputs/firmware-runtime/texture-jpeg/stock_libc_compat.h"
link="-nostdlib -Wl,--allow-shlib-undefined -Wl,-rpath-link,$rf/usr/lib -Wl,-rpath-link,$rf/lib"
out=outputs/firmware-runtime/texture-jpeg
"$cc" $base $link -shared -fPIC -Wl,-soname,nx-texture-jpeg.so \\
 runtime/nx_texture_jpeg.c runtime/jpeg_cpu_adapter.c \\
 "$rf/usr/lib/libjpeg.so.8" "$rf/lib/libdl.so.2" "$rf/lib/libc-2.13.so" -lgcc -o "$out/nx-texture-jpeg.so"
"$cc" $base $link -no-pie -fno-pic -nostartfiles -Wl,-e,_start -Wl,--dynamic-linker=/lib/ld-linux.so.3 \\
 runtime/nx_texture_jpeg_fixture.c runtime/nx_texture_jpeg.c runtime/jpeg_cpu_adapter.c \\
 work/reference/metol/test_server/filmlab/src/crt0_arm.S \\
 "$rf/usr/lib/libjpeg.so.8" "$rf/lib/libdl.so.2" "$rf/lib/libc-2.13.so" -lgcc -o "$out/texture-jpeg-probe.arm"
for artifact in "$out/nx-texture-jpeg.so" "$out/texture-jpeg-probe.arm"; do
  "$tc/bin/arm-linux-gnueabi-readelf" -V "$artifact" > "$artifact.versions.txt"
  if grep -Eq 'GLIBC_2\\.(1[4-9]|[2-9][0-9]|[1-9][0-9]+)' "$artifact.versions.txt"; then
    echo "non-2.13 glibc ABI in $artifact" >&2
    exit 1
  fi
done
'''
    build = subprocess.run(['wsl.exe', '-d', 'Debian', '-u', 'root', '-e', 'sh', '-s'],
                           input=script.encode(), capture_output=True)
    (OUT / 'build.stdout.log').write_bytes(build.stdout)
    (OUT / 'build.stderr.log').write_bytes(build.stderr)
    if build.returncode:
        print(build.stderr.decode('utf-8', 'replace'))
        return build.returncode
    report = {
        'artifacts': [inspect_artifact(OUT / n) for n in ('nx-texture-jpeg.so', 'texture-jpeg-probe.arm')],
        'texture_header_source': header_source,
        'probe_run': False,
        'deployed': False,
        'simulator_restarted': False,
        'production_capture_hook': False,
    }
    if args.probe:
        command = ['/opt/nx300m-lab/stock-1.15/qemu-arm-static', '-cpu', 'cortex-a9',
                   '-L', '/opt/nx300m-lab/stock-1.15',
                   wsl_path(OUT / 'texture-jpeg-probe.arm'), wsl_path(OUT)]
        probe = subprocess.run(['wsl.exe', '-d', 'Debian', '-u', 'root', '-e', 'env', '-u', 'LD_PRELOAD',
                                '-u', 'LD_AUDIT', *command],
                               capture_output=True, timeout=180)
        (OUT / 'probe.stdout.log').write_bytes(probe.stdout)
        (OUT / 'probe.stderr.log').write_bytes(probe.stderr)
        report.update(probe_run=True, probe_exit=probe.returncode)
        if probe.returncode == 0:
            report['probe'] = json.loads(probe.stdout.decode('utf-8', 'replace'))
        else:
            print(probe.stderr.decode('utf-8', 'replace'))
    (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(report, indent=2))
    return 0 if (not args.probe or report.get('probe_exit') == 0) else 1


if __name__ == '__main__':
    raise SystemExit(main())
