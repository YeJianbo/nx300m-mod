"""Cross-build the adapted upstream Metol UI against NX300M's own libraries."""
from wsl_paths import wsl_path
import json
import argparse
from pathlib import Path
import shlex
import subprocess
import lut_build_contract

PROJECT = Path(__file__).resolve().parents[1]
GUEST = '/opt/nx300m-lab/stock-1.15'

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ui-only', action='store_true', help='保留已有配方目录，重编界面及后端程序')
    parser.add_argument('--menu-only', action='store_true', help='只编译 nxui，保留 LUT、配方引擎及字体产物')
    args = parser.parse_args()
    if not args.menu_only:
        lut_build_contract.identity()
    reference = PROJECT / 'work/reference/metol'
    vendored = PROJECT / 'mod/metol/recipes.json'
    recipe_path = vendored if vendored.is_file() else reference / 'scripts/filmlab/recipes.json'
    source = json.loads(recipe_path.read_text(encoding='utf-8'))['recipes']
    output = PROJECT / 'outputs/metol'
    output.mkdir(parents=True, exist_ok=True)
    fields = ('R_COLOR', 'G_COLOR', 'B_COLOR', 'HUE', 'SATURATION', 'SHARPNESS', 'CONTRAST')
    if not args.ui_only and not args.menu_only:
        (output / 'recipes.txt').write_text(''.join('|'.join([key, recipe['label'], *[str(recipe[f]) for f in fields]])+'\n' for key, recipe in source.items()), encoding='utf-8')
    from build_jpeg_encode import extract_tables, OUT as jpeg_out
    if not (jpeg_out / 'stock_quant_tables.h').is_file():
        jpeg_out.mkdir(parents=True, exist_ok=True)
        extract_tables()
    project = wsl_path(PROJECT)
    script = f'''set -eu
cd {shlex.quote(project)}
tc=/opt/nx300m-toolchain/usr
export LD_LIBRARY_PATH="$tc/lib/x86_64-linux-gnu"
rf={shlex.quote(GUEST)}
ref=mod/metol
if [ ! -f "$ref/nxui_model.c" ]; then ref=work/reference/metol/test_server/nxui; fi
crt0=mod/metol/crt0_arm.S
if [ ! -f "$crt0" ]; then crt0=work/reference/metol/test_server/filmlab/src/crt0_arm.S; fi
# SRW develop layer (raw/srw*.c) as its own TUs: -Werror like
# scratch/opt/srw/build_develop_arm.sh, plus the nxui stock-libc
# adaptations: softfp to match the nxui ABI (no float by value across
# the boundary), 32-bit time/file-offset bits (stock glibc 2.13 has no
# *_time64 symbols), compat.h (no __isoc23_strtol), and libm/libdl at
# link (floor/lrint, dlopen of the factory libjpeg.so.8). plain
# stat/lstat come from the shim in nxui_srw.h over __xstat64.
mkdir -p outputs/metol/srw_obj
for src in srw srw_develop srw_jpeg_libjpeg nx_texture_jpeg jpeg_cpu_adapter; do
  case "$src" in nx_texture_jpeg|jpeg_cpu_adapter) srcdir=runtime ;; *) srcdir=mod/metol/raw ;; esac
  "$tc/bin/arm-linux-gnueabi-gcc" -B"$tc/lib/gcc-cross/arm-linux-gnueabi/14/" \
   -O2 -Wall -Wextra -Werror -std=c99 -D_GNU_SOURCE -include mod/metol/remote/compat.h \
   -U_TIME_BITS -D_TIME_BITS=32 -U_FILE_OFFSET_BITS -D_FILE_OFFSET_BITS=32 \
   -march=armv7-a -mtune=cortex-a9 -mfpu=vfpv3-d16 -mfloat-abi=softfp \
   -ffunction-sections -fdata-sections -Ioutputs/firmware-runtime/jpeg-encode -Imod/metol/remote/jpeg8 -Imod/metol \
   -c "$srcdir/$src.c" -o "outputs/metol/srw_obj/$src.o"
done
"$tc/bin/arm-linux-gnueabi-gcc" -B"$tc/lib/gcc-cross/arm-linux-gnueabi/14/" \
 -std=c99 -O2 -Wall -Wextra -Wno-unused-function -Wno-unused-parameter \
 -I"$tc/include" -I"$tc/include/freetype2" -I"$ref" \
 -U_TIME_BITS -D_TIME_BITS=32 -U_FILE_OFFSET_BITS -D_FILE_OFFSET_BITS=32 \
 -march=armv7-a -mtune=cortex-a9 -mfpu=vfpv3-d16 -mfloat-abi=softfp -fno-pic -no-pie -fno-stack-protector \
 -ffunction-sections -fdata-sections -Wl,--gc-sections \
 -nostdlib -nostartfiles -Wl,-e,_start -Wl,--dynamic-linker=/lib/ld-linux.so.3 \
 -Wl,--allow-shlib-undefined -Wl,-rpath-link,"$rf/usr/lib" -Wl,-rpath-link,"$rf/lib" \
 mod/metol/nxui.c "$ref/nxui_model.c" "$ref/nxui_services.c" \
 outputs/metol/srw_obj/srw.o outputs/metol/srw_obj/srw_develop.o outputs/metol/srw_obj/srw_jpeg_libjpeg.o \
 outputs/metol/srw_obj/nx_texture_jpeg.o outputs/metol/srw_obj/jpeg_cpu_adapter.o \
 "$crt0" \
 "$rf/usr/lib/libX11.so.6" "$rf/usr/lib/libXext.so.6" "$rf/usr/lib/libXtst.so.6" "$rf/usr/lib/libfreetype.so.6" \
 "$rf/lib/libc-2.13.so" "$rf/lib/libm-2.13.so" "$rf/lib/librt.so.1" "$rf/lib/libdl.so.2" -lgcc -o outputs/metol/nxui.arm
"$tc/bin/arm-linux-gnueabi-readelf" -V outputs/metol/nxui.arm > outputs/metol/versions.txt
"$tc/bin/arm-linux-gnueabi-readelf" -d outputs/metol/nxui.arm > outputs/metol/needed.txt
# Body-status helper for the in-camera panel (H04): read-only, one manual
# run per refresh via panel-actions.sh body-status. Built unconditionally
# so --menu-only still links the pair the panel expects together.
"$tc/bin/arm-linux-gnueabi-gcc" -B"$tc/lib/gcc-cross/arm-linux-gnueabi/14/" \
 -std=gnu99 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -include mod/metol/remote/compat.h \
 -U_TIME_BITS -D_TIME_BITS=32 -U_FILE_OFFSET_BITS -D_FILE_OFFSET_BITS=64 \
 -mfloat-abi=soft -fno-pic -no-pie -fno-stack-protector \
 -nostdlib -nostartfiles -Wl,-e,_start -Wl,--dynamic-linker=/lib/ld-linux.so.3 \
 -Wl,--allow-shlib-undefined -Wl,-rpath-link,"$rf/usr/lib" -Wl,-rpath-link,"$rf/lib" \
 mod/metol/remote/body_status_probe.c mod/metol/remote/compat.c "$crt0" \
 "$rf/lib/libc-2.13.so" "$rf/lib/librt.so.1" -lgcc -o outputs/metol/body_status_probe.arm
"$tc/bin/arm-linux-gnueabi-readelf" -V outputs/metol/body_status_probe.arm > outputs/metol/body-status-versions.txt
"$tc/bin/arm-linux-gnueabi-readelf" -d outputs/metol/body_status_probe.arm > outputs/metol/body-status-needed.txt
'''
    if not args.menu_only:
        script += f'''
"$tc/bin/arm-linux-gnueabi-gcc" -B"$tc/lib/gcc-cross/arm-linux-gnueabi/14/" \
 -std=c99 -O2 -Wall -Wextra -Werror -I"$tc/include" -I"$tc/include/freetype2" \
 -U_TIME_BITS -D_TIME_BITS=32 -U_FILE_OFFSET_BITS -D_FILE_OFFSET_BITS=32 \
 -mfloat-abi=soft -fno-pic -no-pie -fno-stack-protector \
 -nostdlib -nostartfiles -Wl,-e,_start -Wl,--dynamic-linker=/lib/ld-linux.so.3 \
 -Wl,--allow-shlib-undefined -Wl,-rpath-link,"$rf/usr/lib" -Wl,-rpath-link,"$rf/lib" \
 tools/panel_font_metadata.c "$crt0" \
 "$rf/usr/lib/libfontconfig.so.1" "$rf/lib/libc-2.13.so" -lgcc -o outputs/metol/panel-font-metadata.arm
work/qemu/qemu-arm-static -L "$rf" outputs/metol/panel-font-metadata.arm \
 "$rf/usr/share/fonts/SDIC_GP_US_20120720.ttf" outputs/metol/mfw-font.charset
"$tc/bin/arm-linux-gnueabi-gcc" -B"$tc/lib/gcc-cross/arm-linux-gnueabi/14/" \
 -std=c99 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -include mod/metol/remote/compat.h \
 -U_TIME_BITS -D_TIME_BITS=32 -U_FILE_OFFSET_BITS -D_FILE_OFFSET_BITS=64 \
 -march=armv7-a -mtune=cortex-a9 -mfpu=vfpv3-d16 -mfloat-abi=softfp -ffp-contract=off \
 -fno-pic -no-pie -fno-stack-protector \
 -nostdlib -nostartfiles -Wl,-e,_start -Wl,--dynamic-linker=/lib/ld-linux.so.3 \
 -Wl,-rpath-link,"$rf/lib" \
 mod/metol/lut_engine.c mod/metol/remote/compat.c "$crt0" \
 "$rf/lib/libc-2.13.so" -lgcc -o outputs/metol/lut_engine.arm
"$tc/bin/arm-linux-gnueabi-readelf" -V outputs/metol/lut_engine.arm > outputs/metol/lut-engine-versions.txt
"$tc/bin/arm-linux-gnueabi-readelf" -d outputs/metol/lut_engine.arm > outputs/metol/lut-engine-needed.txt
"$tc/bin/arm-linux-gnueabi-gcc" -B"$tc/lib/gcc-cross/arm-linux-gnueabi/14/" \\
 -std=c99 -O1 -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L -include mod/metol/remote/compat.h \\
 -I"$ref" \\
 -U_TIME_BITS -D_TIME_BITS=32 -U_FILE_OFFSET_BITS -D_FILE_OFFSET_BITS=32 \\
 -mfloat-abi=soft -fno-pic -no-pie -fno-stack-protector \\
 -nostdlib -nostartfiles -Wl,-e,_start -Wl,--dynamic-linker=/lib/ld-linux.so.3 \\
 -Wl,-rpath-link,"$rf/lib" \\
 mod/metol/recipe_engine.c "$ref/nxui_model.c" "$crt0" \\
 "$rf/lib/libc-2.13.so" "$rf/lib/librt.so.1" -lgcc -o outputs/metol/recipe_engine.arm
"$tc/bin/arm-linux-gnueabi-readelf" -V outputs/metol/recipe_engine.arm > outputs/metol/recipe-engine-versions.txt
"$tc/bin/arm-linux-gnueabi-readelf" -d outputs/metol/recipe_engine.arm > outputs/metol/recipe-engine-needed.txt
'''
    subprocess.run(['wsl.exe', '-d', 'Debian', '-u', 'root', '-e', 'sh', '-c', script], check=True)
    if not args.menu_only:
        lut_build_contract.record(output/'lut_engine.arm', output/'lut-build-report.json')
    print('NX300M ARM menu built; engines unchanged' if args.menu_only else
          f'Metol NX300M ARM UI, LUT and recipe engines built; {len(source)} upstream recipes')

if __name__ == '__main__': main()
