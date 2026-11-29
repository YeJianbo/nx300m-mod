#!/usr/bin/env python3
"""Build an on-device MIT-SHM landing probe for the NX300M LCD.

The camera runs Samsung's X.Org 1.9.3, where a partial XShmPutImage can update
the wire without reaching the LCD. Xvfb cannot reproduce it, so the only honest
gate is the device itself. This creates a tiny ARM binary that:
  1. opens a window the size of the panel,
  2. fills it, uploads a small rectangle with XShmPutImage,
  3. reads the same rectangle back with XGetImage and compares,
  4. repeats with core XPutImage as the control,
and prints one PASS/FAIL line per path. Run it over telnet; nothing is written
to the card and no camera process is touched.
"""
import argparse
import shlex
import subprocess
from pathlib import Path

from wsl_paths import wsl_path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'outputs/deployment/shm-probe'
SOURCE = r'''
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/ipc.h>
#include <sys/shm.h>
extern int usleep(unsigned);

typedef unsigned long XShmSeg;
typedef struct { XShmSeg shmseg; int shmid; char *shmaddr; Bool readOnly; } XShmSegmentInfo;
extern Bool XShmQueryExtension(Display *);
extern XImage *XShmCreateImage(Display *, Visual *, unsigned int, int, char *, XShmSegmentInfo *, unsigned int, unsigned int);
extern Bool XShmAttach(Display *, XShmSegmentInfo *);
extern Bool XShmDetach(Display *, XShmSegmentInfo *);
extern Bool XShmPutImage(Display *, Drawable, GC, XImage *, int, int, int, int, unsigned int, unsigned int, Bool);

#define W 480
#define H 800

static int check_box(Display *d, Window win, XImage *img, GC gc, int x, int y,
                     unsigned w, unsigned h, unsigned expected, const char *label,
                     int shm) {
    /* Fill the box in the client image, then present it with the path under test. */
    for (unsigned row = 0; row < h; row++) {
        unsigned *p = (unsigned *)(img->data + (size_t)(y + row) * img->bytes_per_line) + x;
        for (unsigned col = 0; col < w; col++) p[col] = expected;
    }
    XSync(d, False);
    if (shm) XShmPutImage(d, win, gc, img, x, y, x, y, w, h, False);
    else XPutImage(d, win, gc, img, x, y, x, y, w, h);
    XSync(d, False);
    usleep(80000);
    XImage *got = XGetImage(d, win, x + (int)w / 2, y + (int)h / 2, 1, 1, AllPlanes, ZPixmap);
    if (!got) { printf("PROBE %s result=no-readback\n", label); return 0; }
    unsigned pixel = (unsigned)XGetPixel(got, 0, 0) & 0x00ffffffu;
    XDestroyImage(got);
    unsigned want = expected & 0x00ffffffu;
    int ok = pixel == want;
    printf("PROBE %s result=%s want=%06x got=%06x%s\n", label,
           ok ? "landed" : "LOST", want, pixel, shm ? " path=shm" : " path=put");
    fflush(stdout);
    return ok;
}

int main(void) {
    Display *d = XOpenDisplay(NULL);
    if (!d) { printf("PROBE result=no-display\n"); return 2; }
    printf("PROBE display vendor=%s release=%d raw=%dx%d\n", ServerVendor(d),
           VendorRelease(d), DisplayWidth(d, 0), DisplayHeight(d, 0));
    int screen = DefaultScreen(d);
    Window win = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, W, H, 0, 0, 0);
    XStoreName(d, win, "NX-SHM-PROBE");
    XMapRaised(d, win);
    XSync(d, False);
    usleep(300000);
    GC gc = XCreateGC(d, win, 0, NULL);

    /* Core XPutImage control image: plain client memory. */
    XImage *put = XCreateImage(d, DefaultVisual(d, screen), DefaultDepth(d, screen),
                               ZPixmap, 0, NULL, W, H, 32, 0);
    if (!put) { printf("PROBE result=no-putimage\n"); return 3; }
    put->data = calloc((size_t)H, (size_t)put->bytes_per_line);
    if (!put->data) { printf("PROBE result=no-memory\n"); return 3; }
    int put_ok = check_box(d, win, put, gc, 100, 300, 120, 90, 0x00ff00, "putimage", 0);

    int shm_ok = 0, shm_available = 0;
    if (XShmQueryExtension(d)) {
        shm_available = 1;
        XShmSegmentInfo info;
        memset(&info, 0, sizeof info); info.shmid = -1; info.shmaddr = (char *)-1;
        XImage *img = XShmCreateImage(d, DefaultVisual(d, screen), DefaultDepth(d, screen),
                                      ZPixmap, NULL, &info, W, H);
        if (img) {
            size_t bytes = (size_t)H * (size_t)img->bytes_per_line;
            info.shmid = shmget(IPC_PRIVATE, bytes, IPC_CREAT | 0600);
            if (info.shmid >= 0) {
                info.shmaddr = shmat(info.shmid, NULL, 0);
                if (info.shmaddr != (char *)-1) {
                    img->data = info.shmaddr;
                    info.readOnly = False;
                    XSync(d, False);
                    if (XShmAttach(d, &info)) {
                        XSync(d, False);
                        shm_ok = check_box(d, win, img, gc, 100, 300, 120, 90, 0x00ff00, "shm", 1);
                        XShmDetach(d, &info);
                        XSync(d, False);
                    } else printf("PROBE shm result=attach-failed\n");
                    shmdt(info.shmaddr);
                } else printf("PROBE shm result=shmat-failed\n");
            } else printf("PROBE shm result=shmget-failed\n");
            img->data = NULL;
            XDestroyImage(img);
        } else printf("PROBE shm result=create-failed\n");
    } else printf("PROBE shm result=extension-absent\n");

    printf("PROBE SUMMARY putimage=%s shm=%s available=%d\n",
           put_ok ? "landed" : "LOST", shm_ok ? "landed" : "LOST", shm_available);
    printf("PROBE VERDICT %s\n",
           (put_ok && shm_ok) ? "SHM-SAFE" : (shm_available ? "SHM-UNSAFE" : "SHM-ABSENT"));
    XFreeGC(d, gc);
    XDestroyImage(put);
    XDestroyWindow(d, win);
    XCloseDisplay(d);
    return (put_ok && shm_ok) ? 0 : 1;
}
'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output-dir', type=Path, default=OUT)
    args = parser.parse_args()
    out = args.output_dir.resolve()
    out.mkdir(parents=True, exist_ok=True)
    (out / 'shm_probe.c').write_text(SOURCE, encoding='utf-8', newline='\n')
    target = out / 'shm_probe.arm'
    script = f'''set -eu
cd {shlex.quote(wsl_path(ROOT))}
tc=/opt/nx300m-toolchain/usr
rf=/opt/nx300m-lab/stock-1.15
export LD_LIBRARY_PATH="$tc/lib/x86_64-linux-gnu"
"$tc/bin/arm-linux-gnueabi-gcc" -B"$tc/lib/gcc-cross/arm-linux-gnueabi/14/" \\
 -std=c99 -O2 -Wall -Wextra -I"$tc/include" -march=armv7-a -mfloat-abi=soft -fno-pic -no-pie \\
 -nostdlib -nostartfiles -Wl,-e,_start -Wl,--dynamic-linker=/lib/ld-linux.so.3 \\
 -Wl,--allow-shlib-undefined -Wl,-rpath-link,"$rf/usr/lib" -Wl,-rpath-link,"$rf/lib" \\
 {shlex.quote(wsl_path(out / 'shm_probe.c'))} \\
 work/reference/metol/test_server/filmlab/src/crt0_arm.S \\
 "$rf/usr/lib/libX11.so.6" "$rf/usr/lib/libXext.so.6" "$rf/lib/libc-2.13.so" -lgcc \\
 -o {shlex.quote(wsl_path(target))}
'''
    result = subprocess.run(['wsl.exe', '-d', 'Debian', '-u', 'root', '-e', 'sh', '-s'],
                            input=script.encode(), capture_output=True)
    (out / 'build.log').write_bytes(result.stdout + result.stderr)
    if result.returncode:
        raise SystemExit('probe build failed: ' + result.stderr.decode(errors='replace')[-800:])
    print(f'built {target} ({target.stat().st_size} bytes)')


if __name__ == '__main__':
    main()
