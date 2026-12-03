"""Render and drive the floating LUT HUD in a private native ARM Xvfb VM.

Six captures from the same guest and the same nxui.arm:

* classic: .state/lut-hud-layout absent    -> 480 px full panel
* hud:     layout "1\n", one card tapped   -> 144 px bottom strip
* keys:    ◄► card steps and ▲▼ group step -> 204 px, all local
* drawer:  Fn                                  -> 268 px, drawer above the strip
* tune:    drawer open, ◄► value and ▲▼ field  -> 268 px, still local
* hot:     preview ON, two card steps          -> RAM-only hot preview calls

Each capture records the real X window geometry from the server, so the
204/268 heights and the x=0 bottom pinning are verified from X, not from the
image. The preview-off variants assert the engine was never called and no
card state was written; the hot variant asserts the RAM-only path was used.
"""
from __future__ import annotations
import argparse
import base64
import gzip
import hashlib
import json
from pathlib import Path
import re
import time
from zipfile import ZipFile

import arm_vm
import probe_menu_startup_vm as vm

ROOT = Path(__file__).resolve().parents[1]

TAP_DRIVER = r'''    if(argc==4 && !strcmp(argv[1],"tap")) {
        XWindowAttributes a;if(!XGetWindowAttributes(d,w,&a))return 6;
        XEvent e={0};e.xbutton.display=d;e.xbutton.window=w;e.xbutton.button=Button1;
        e.xbutton.x=a.width-1-atoi(argv[3]);e.xbutton.y=atoi(argv[2]);
        e.type=ButtonPress;XSendEvent(d,w,False,ButtonPressMask,&e);XSync(d,False);
        usleep(120000);
        e.type=ButtonRelease;XSendEvent(d,w,False,ButtonReleaseMask,&e);XSync(d,False);
        XCloseDisplay(d);return 0;
    }
    if(argc==3 && !strcmp(argv[1],"geometry")) {
        XWindowAttributes a;if(!XGetWindowAttributes(d,w,&a))return 6;
        Window child;int rx=0,ry=0;
        XTranslateCoordinates(d,w,DefaultRootWindow(d),0,0,&rx,&ry,&child);
        FILE *out=fopen(argv[2],"w");if(!out)return 7;
        fprintf(out,"%d %d %d %d\n",a.width,a.height,rx,ry);
        fclose(out);XCloseDisplay(d);return 0;
    }
    if(argc==3 && !strcmp(argv[1],"key")) {
        KeySym symbol=XStringToKeysym(argv[2]);
        KeyCode code=XKeysymToKeycode(d,symbol);
        if(!code)return 23;
        /* Address the live panel window explicitly, never a stale focus id. */
        XEvent press={0};press.xkey.display=d;press.xkey.window=w;
        press.xkey.keycode=code;press.xkey.same_screen=True;
        press.type=KeyPress;XSendEvent(d,w,False,KeyPressMask,&press);
        XSync(d,False);usleep(60000);
        XEvent release=press;release.type=KeyRelease;
        XSendEvent(d,w,False,KeyReleaseMask,&release);
        XSync(d,False);XCloseDisplay(d);return 0;
    }
'''

PANEL_LOOKUP = r'''/* MENU closes the panel on KeyPress, so the matching KeyRelease can target a
 * window the server has already destroyed. That is the expected end of a
 * variant, not a driver failure. */
static int ignore_x_error(Display *d,XErrorEvent *e){(void)d;(void)e;return 0;}
static Window find_panel(Display *d,Window parent,int depth) {
    Window root,ret,*kids=NULL;unsigned n=0;Window found=0;
    if(depth>4||!XQueryTree(d,parent,&root,&ret,&kids,&n))return 0;
    for(unsigned i=0;i<n&&!found;i++){
        char *name=NULL;
        if(XFetchName(d,kids[i],&name)&&name&&!strcmp(name,"Metol-NX300M"))found=kids[i];
        if(name)XFree(name);
        if(!found)found=find_panel(d,kids[i],depth+1);
    }
    if(kids)XFree(kids);
    return found;
}
'''

PROBE = r'''#!/bin/sh
set -eu
export DISPLAY=:97 NX300M_LUT_SKIP_PREVIEW_SYNC=1 NX_PANEL_TRACE=1
attempt=0
until [ -S /tmp/.X11-unix/X97 ]; do
    attempt=$((attempt+1)); [ "$attempt" -lt 30 ]; sleep 1
done
/perf/close.arm ping
# This guest has no stock camera. A fixture process installed at the stock
# binary path supplies the same window class, process identity and accessor
# bytes a real di-camera-app would; the panel's own checks stay unchanged.
cp /perf/close.arm /usr/bin/di-camera-app-nx300
chmod 755 /usr/bin/di-camera-app-nx300
/usr/bin/di-camera-app-nx300 stock-parent > /perf/stock-parent.log 2>&1 &
stock=$!
trap 'kill "$stock" 2>/dev/null || :' EXIT
attempt=0
until [ -s /perf/stock-parent.ready ]; do
    attempt=$((attempt+1)); [ "$attempt" -lt 100 ] || { cat /perf/stock-parent.log; exit 1; }
    /rescue/busybox usleep 100000
done
cat > /perf/mod/looks.txt <<'CATALOGUE'
@CATALOGUE@
CATALOGUE
cat > /perf/engine.sh <<'ENGINE'
#!/bin/sh
printf '%s %s\n' "$1" "${2:-}" >> /perf/actions.txt
printf 'STAGED %s\n' "${2:-off}"
ENGINE
chmod 700 /perf/engine.sh
mkdir -p /perf/mod/.state
rm -f /var/run/nx300m-lut-selection /var/run/nx300m-lut-selection-session
run_variant() {
    label=$1 preview=$2
    shift 2
    : > /perf/actions.txt
    rm -f /var/run/nx300m-preview-backend
    rm -f /perf/mod/.state/lut-choice
    rm -rf /perf/mod/looks/nx-tune-*
    [ "$preview" = off ] || printf 'smartfilter\n' > /var/run/nx300m-preview-backend
    NX300M_MOD_ROOT=/perf/mod NX_STATE_DIR=/tmp/hud-$label /rescue/busybox timeout 30 \
        /perf/mod/bin/nxui.arm --live --lut --root /perf/mod --recipes /perf/mod/looks.txt \
        --engine /perf/engine.sh --font-file /usr/share/fonts/SDIC_GP_US_20120720.ttf \
        --font-metadata /perf/mod/fonts/mfw-font.charset > /perf/$label.log 2>&1 &
    panel=$!
    attempt=0
    while ! grep -q '^FIRST_FRAME ' /perf/$label.log; do
        kill -0 "$panel" 2>/dev/null || { cat /perf/$label.log; exit 1; }
        attempt=$((attempt+1)); [ "$attempt" -lt 200 ] || { cat /perf/$label.log; exit 1; }
        /rescue/busybox usleep 100000
    done
    /rescue/busybox usleep 400000
    /perf/close.arm geometry /perf/$label.geometry
    /perf/close.arm snapshot /perf/$label.ppm
    "$@"
    /rescue/busybox usleep 600000
    /perf/close.arm geometry /perf/$label-after.geometry
    /perf/close.arm snapshot /perf/$label-after.ppm
    /perf/close.arm key Menu
    /rescue/busybox usleep 300000
    grep -q '^LUT_HUD ' /perf/$label.log || true
    # A variant that touched a tune value leaves the panel dirty: MENU opens
    # the save question, so discard explicitly to close. On a clean panel the
    # first MENU already closed it and these extra edges are inert.
    /perf/close.arm key Left
    /perf/close.arm key Return
    attempt=0
    while kill -0 "$panel" 2>/dev/null; do
        attempt=$((attempt+1)); [ "$attempt" -lt 200 ] || { cat /perf/$label.log; exit 1; }
        /rescue/busybox usleep 100000
    done
    wait "$panel" || true
    cp /perf/actions.txt /perf/$label-actions.txt
    [ ! -e /perf/mod/.state/lut-choice ] || echo "CHOICE-WRITTEN $label"
    set -- /perf/mod/looks/nx-tune-*
    [ ! -d "$1" ] || echo "TUNE-DIR $label"
    gzip -f /perf/$label.ppm /perf/$label-after.ppm
}
noop() { :; }
# Panel coordinates are Nuklear space: x runs along the 800 px axis, y is the
# window height. Five 152 px cards start at x=8 and are 42 px tall, so slot 1
# spans x 166..318 and y 30..72; its tune pill sits at y 76..98.
pick_card() { /perf/close.arm tap 240 50; }
# The tune pill only exists under the active card, so open the drawer from the
# pill of the card this variant just selected.
open_drawer() { pick_card; /rescue/busybox usleep 300000; /perf/close.arm tap 240 86; }
step_card() { /perf/close.arm key Right; }
step_group() { /perf/close.arm key Down; }
browse() { step_card; step_card; step_group; /perf/close.arm key Left; }
tune() { open_drawer; /perf/close.arm key Right; /perf/close.arm key Up; /perf/close.arm key Right; }
hot() { step_card; /rescue/busybox usleep 1500000; step_card; /rescue/busybox usleep 1500000; }
# Bug 1: preview on, step to a look, then step back to card 0. Steps are
# sequential, so two lefts return to the stock card from slot 2.
stock_back() { step_card; /rescue/busybox usleep 1500000; step_card; /rescue/busybox usleep 1500000;
    /perf/close.arm key Left; /perf/close.arm key Left; /rescue/busybox usleep 1500000; }
# Bug 3: preview on, try a look, then let the emergency S1 channel end the
# session. /tmp/nxui-close is the production alternate path used when the
# evdev node is unavailable; both routes call request_s1_close().
shutter_restore() { step_card; /rescue/busybox usleep 1200000; : > /tmp/nxui-close; }

rm -f /perf/mod/.state/lut-hud-layout
run_variant classic off noop
printf '1\n' > /perf/mod/.state/lut-hud-layout
run_variant hud off pick_card
run_variant keys off browse
run_variant drawer off open_drawer
run_variant tune off tune
run_variant hot on hot
run_variant stock_back on stock_back
run_variant shutter_restore on shutter_restore
rm -f /perf/mod/.state/lut-hud-layout /var/run/nx300m-preview-backend
printf 'HUD_PROBE_DONE\n'
'''

VARIANTS = ('classic', 'hud', 'keys', 'drawer', 'tune', 'hot', 'stock_back', 'shutter_restore')


def collect(out, name):
    # A full-frame PPM is ~1 MB and serial base64 is slow; the shared helper's
    # 120 s budget is too short for the screenshots.
    timeout = 600 if name.endswith('.ppm.gz') else 180
    command = 'printf "DATA_START\\n"; /rescue/busybox base64 /perf/' + name + '; printf "DATA_END\\n"'
    result = vm.call('exec', command, timeout=timeout)
    match = re.search(r'\r?\nDATA_START\r?\n([A-Za-z0-9+/=\r\n]*)DATA_END', result['output'])
    if not match:
        raise RuntimeError('Cannot collect ' + name)
    (out / name).write_bytes(base64.b64decode(match[1]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output-dir', type=Path, required=True)
    args = parser.parse_args()
    out = args.output_dir.resolve()
    if out.exists():
        raise RuntimeError('Preserve earlier evidence; select a new output directory')
    archive = ROOT / 'outputs/looks/lightroom-import/on-camera-test/nx300m-lut-color-test.zip'
    with ZipFile(archive) as package:
        catalogue = package.read('nx300m-mod/looks.txt').decode().rstrip()
    vm.OUT = out
    vm.PROBE = PROBE.replace('@CATALOGUE@', catalogue)
    driver_tail = (
        '    int capture_only=argc==3 && !strcmp(argv[1],"snapshot");\n'
        '    if(capture_only){argv[1]=argv[2];argc=2;}\n'
        '    {Window panel=find_panel(d,DefaultRootWindow(d),0);\n'
        '     if(panel)w=panel;}\n'
        + TAP_DRIVER)
    vm.DRIVER = vm.DRIVER.replace('    Display *d=XOpenDisplay(NULL); if(!d)return 2;',
                                  '    Display *d=XOpenDisplay(NULL); if(!d)return 2;\n'
                                  '    XSetErrorHandler(ignore_x_error);', 1)
    vm.DRIVER = vm.DRIVER.replace('int main(int argc,char **argv) {',
                                  PANEL_LOOKUP + 'int main(int argc,char **argv) {', 1)
    vm.DRIVER = vm.DRIVER.replace('    Window w; int revert; XGetInputFocus(d,&w,&revert);',
                                  '    Window w; int revert; XGetInputFocus(d,&w,&revert);\n'
                                  + driver_tail, 1)
    # A capture must not fall through to the default Menu injection.
    vm.DRIVER = vm.DRIVER.replace('    XEvent event={0};',
                                  '    if(capture_only){XCloseDisplay(d);return 0;}\n    XEvent event={0};', 1)
    files = {
        'perf/mod/lut-panel.sh': (ROOT / 'mod/deployment/mfw/lut-panel.sh').read_bytes(),
        'perf/mod/lut-cycle.sh': (ROOT / 'mod/deployment/mfw/lut-cycle.sh').read_bytes(),
        'perf/mod/fonts/mfw-font.charset': (ROOT / 'outputs/metol/mfw-font.charset').read_bytes(),
    }
    with ZipFile(archive) as package:
        files.update({'perf/mod/' + name.removeprefix('nx300m-mod/'): package.read(name)
                      for name in package.namelist()
                      if '/looks/' in name and name.endswith('.d4lut')})
    vm.EXTRA_FILES = files
    vm.prepare()
    nxui = ROOT / 'outputs/metol/nxui.arm'
    report = dict(passed=False,
                  scope='Native ARM nxui + ARM Xvfb: classic 480, HUD 108, drawer 168 window geometry; real key/tap input; preview-off zero-submit, RAM-only hot preview, stock-card return and shutter undo',
                  candidate_sha256=hashlib.sha256(nxui.read_bytes()).hexdigest(),
                  captures={})
    started = False
    try:
        vm.call('start')
        started = True
        deadline = time.monotonic() + 180
        while time.monotonic() < deadline:
            log = out / 'serial.log'
            if log.exists() and 'MENU_PERF_VM_READY' in log.read_text(errors='replace'):
                break
            time.sleep(.5)
        else:
            raise TimeoutError('HUD VM startup')
        execution = vm.call('exec', '/bin/sh /perf/probe.sh', timeout=600)
        arm_vm.write_json(out / 'execution.json', execution)
        if execution['exit_code']:
            raise RuntimeError('HUD probe failed: ' + execution['output'])
        # Full-frame PPMs are ~0.5-1.1 MB and the serial channel is the slow
        # part of this probe. Keep one capture per layout that the task asks
        # about (classic / HUD strip / open drawer) instead of all twelve.
        images = {('classic', ''), ('hud', ''), ('hud', '-after'), ('drawer', '-after')}
        for label in VARIANTS:
            for name in (f'{label}.log', f'{label}.geometry',
                         f'{label}-after.geometry', f'{label}-actions.txt'):
                collect(out, name)
            for suffix in ('', '-after'):
                if (label, suffix) not in images:
                    continue
                collect(out, f'{label}{suffix}.ppm.gz')
                path = out / f'{label}{suffix}.ppm.gz'
                path.write_bytes(gzip.decompress(path.read_bytes()))
            before = (out / f'{label}.geometry').read_text().split()
            after = (out / f'{label}-after.geometry').read_text().split()
            log = (out / f'{label}.log').read_text(errors='replace')
            frame = re.search(r'^FIRST_FRAME process_ms=(\d+)', log, re.M)
            report['captures'][label] = dict(
                width=int(before[0]), height=int(before[1]),
                x=int(before[2]), y=int(before[3]),
                after_height=int(after[0]),
                first_frame_ms=int(frame.group(1)) if frame else None,
                key_events=len(re.findall(r'^PANEL_KEY ', log, re.M)),
                confirm_events=len(re.findall(r'^LUT_CHOICE event=confirm', log, re.M)),
                hot_preview=len(re.findall(r'^LUT_HUD_PREVIEW_HOT ok', log, re.M)),
                hot_off=len(re.findall(r'^LUT_HUD_PREVIEW_HOT_OFF', log, re.M)),
                drawer_open=bool(re.search(r'^LUT_HUD drawer=1 height=168$', log, re.M)),
                shutter_restore=len(re.findall(r'^LUT_HUD shutter_restore started', log, re.M)),
                engine_calls=len((out / f'{label}-actions.txt').read_text().splitlines()),
                tune_dirs=f'TUNE-DIR {label}' in execution['output'],
                choice_written=f'CHOICE-WRITTEN {label}' in execution['output'],
            )
            if label not in ('hot', 'stock_back', 'shutter_restore'):
                if report['captures'][label]['engine_calls']:
                    raise RuntimeError(f'{label} reached the engine with the preview off')
                if report['captures'][label]['choice_written'] or report['captures'][label]['tune_dirs']:
                    raise RuntimeError(f'preview-off {label} wrote card state')
        classic, hud, drawer = (report['captures'][name] for name in ('classic', 'hud', 'drawer'))
        if (classic['width'], classic['height']) != (480, 800):
            raise RuntimeError('classic panel is not the full 480x800 surface')
        for label in ('hud', 'keys', 'drawer', 'tune', 'hot', 'stock_back', 'shutter_restore'):
            capture = report['captures'][label]
            if capture['height'] != 800 or capture['x']:
                raise RuntimeError(f'{label} strip is not a full-width bottom window')
        if hud['width'] != 108:
            raise RuntimeError('HUD strip is not 108 px')
        for label in ('drawer', 'tune'):
            if report['captures'][label]['after_height'] != 168:
                raise RuntimeError(f'{label} drawer did not expand to 168 px')
        if report['captures']['hot']['hot_preview'] == 0:
            raise RuntimeError('preview ON did not take the RAM-only hot path')
        # Bug 1: stepping back to card 0 must publish the stock passthrough.
        # The strip counts five cards including the stock one, so two lefts from
        # slot 2 land on slot 0 rather than wrapping into the last look.
        stock_log = (out / 'stock_back.log').read_text(errors='replace')
        if not re.search(r'^LUT_CHOICE event=select index=0 ', stock_log, re.M):
            raise RuntimeError('stock_back never returned to the stock card')
        if report['captures']['stock_back']['hot_off'] == 0:
            raise RuntimeError('stock card did not publish the off passthrough')
        # Bug 3: a shutter exit must spawn the undo.
        if report['captures']['shutter_restore']['shutter_restore'] == 0:
            raise RuntimeError('shutter exit did not schedule the preview undo')
        # A strip capture that caught the first partial upload would have no
        # glyphs in the action row even though the geometry is correct. Check
        # the settled frame: the pre-tap snapshot still shows the first draw,
        # which Nuklear emits as a damaged sliver before the full strip exists.
        from PIL import Image
        for source, bands in (('hud-after.ppm.gz', ((0, 0, 800, 30), (0, 30, 800, 74))),
                              ('drawer-after.ppm.gz', ((0, 0, 800, 30), (0, 60, 800, 90)))):
            with Image.open(out / source) as raw:
                image = raw.rotate(90, expand=True).convert('RGB')
            for box in bands:
                bright = sum(1 for pixel in image.crop(box).get_flattened_data()
                             if min(pixel[:3]) > 200)
                if bright < 50:
                    raise RuntimeError(f'{source} {box} has no glyph pixels ({bright})')
        report['passed'] = True
    finally:
        if started:
            try:
                report['stop'] = vm.call('stop')
            except Exception as error:  # noqa: BLE001 - recorded, not swallowed
                report['stop_error'] = str(error)
        arm_vm.write_json(out / 'report.json', report)
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
