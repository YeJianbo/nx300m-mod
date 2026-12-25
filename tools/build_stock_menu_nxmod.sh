#!/bin/sh
# Build the NXMOD stock-menu preload against the verified 1.15 libc.
set -eu
tc=/opt/nx300m-toolchain/usr
rf=/opt/nx300m-lab/stock-1.15
export LD_LIBRARY_PATH="$tc/lib/x86_64-linux-gnu"
cc="$tc/bin/arm-linux-gnueabi-gcc"
base="-B$tc/lib/gcc-cross/arm-linux-gnueabi/14/ -std=gnu99 -O2 -Wall -Wextra -march=armv7-a -mfloat-abi=soft -fno-stack-protector -D_GNU_SOURCE -D_TIME_BITS=32 -D_FILE_OFFSET_BITS=64"
link="-nostdlib -Wl,--allow-shlib-undefined -Wl,-rpath-link,$rf/usr/lib -Wl,-rpath-link,$rf/lib"
mkdir -p outputs/controls/stock-menu-nxmod
"$cc" $base $link -shared -fPIC -Wl,-soname,stock_menu_nxmod.so \
  runtime/stock_menu_nxmod.c "$rf/lib/libdl-2.13.so" "$rf/lib/libc-2.13.so" -lgcc \
  -o outputs/controls/stock-menu-nxmod/stock_menu_nxmod.so
file outputs/controls/stock-menu-nxmod/stock_menu_nxmod.so
ls -l outputs/controls/stock-menu-nxmod/stock_menu_nxmod.so
