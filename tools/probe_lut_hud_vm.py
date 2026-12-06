"""Render and drive the floating LUT HUD in a private native ARM Xvfb VM.

Captures from the same guest and the same nxui.arm:

* classic: .state/lut-hud-layout absent    -> 480 px full panel
* wide:    film carousel, arrow tapped      -> 240 px strip
* hud:     slim carousel, one look tapped   -> 160 px strip
* keys:    ◄► card steps and ▲▼ group step -> 160 px, all local
* drawer:  Fn in the strip footer           -> 344 px tune window
* tune:    tune open, ◄► value and ▲▼ field -> 344 px, still local
* peek:    fold, adjust, re-expand and fold  -> 58 px, still local
* hot:     preview ON, two card steps          -> RAM-only hot preview calls
* stock_back: preview ON, step out and back to card 0 -> off passthrough
* quick_off: preview ON, tap 关 LUT from a look -> card 0 without committing
* shutter_restore: preview ON, S1 close        -> preview undo scheduled

Each capture records the real X window geometry from the server, so the
240/160/344/58/86 heights and the x=0 bottom pinning are verified from X, not from the
image. The preview-off variants assert the engine was never called and no
card state was written; the hot variant asserts the RAM-only path was used.
The settled strip and tune frames are also checked for glyph pixels in the
header row, the card row and the slider band.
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

TAP_DRIVER = r'''    if((argc==4 && !strcmp(argv[1],"tap"))||(argc==5 && !strcmp(argv[1],"swipe"))) {
        XWindowAttributes a;if(!XGetWindowAttributes(d,w,&a))return 6;
        XEvent e={0};e.xbutton.display=d;e.xbutton.window=w;e.xbutton.button=Button1;
        e.xbutton.x=a.width-1-atoi(argv[3]);e.xbutton.y=atoi(argv[2]);
        e.type=ButtonPress;XSendEvent(d,w,False,ButtonPressMask,&e);XSync(d,False);
        usleep(120000);
        if(argc==5)e.xbutton.y=atoi(argv[4]);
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
    if(argc==2 && !strcmp(argv[1],"mapped")) {
        XWindowAttributes a;
        Window panel=find_panel(d,DefaultRootWindow(d),0);
        int visible=panel && XGetWindowAttributes(d,panel,&a) && a.map_state==IsViewable;
        XCloseDisplay(d);return visible?0:1;
    }
    if(argc==2 && !strcmp(argv[1],"burst")) {
        XEvent press={0};press.xkey.display=d;press.xkey.window=w;
        press.xkey.keycode=XKeysymToKeycode(d,XK_Right);press.xkey.same_screen=True;
        for(int i=0;i<9;i++){
            press.type=KeyPress;XSendEvent(d,w,False,KeyPressMask,&press);
            press.type=KeyRelease;XSendEvent(d,w,False,KeyReleaseMask,&press);
        }
        XSync(d,False);XCloseDisplay(d);return 0;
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
case "$1:$#" in
    preview-hot:10|preview-hot-off:1|preview-hot-restore:3) ;;
    preview-hot*) printf 'bad HUD engine arguments: %s %s\n' "$1" "$#" >&2; exit 2 ;;
esac
if [ "$1" = apply ] && [ -f /perf/hold-apply ]; then
    : > /perf/apply-started
    while [ -f /perf/hold-apply ]; do /rescue/busybox usleep 100000; done
    [ ! -e /perf/fail-apply ] || exit 4
fi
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
    : > /var/run/hud-$label.log
    rm -f /var/run/nx300m-preview-backend
    rm -f /perf/mod/.state/lut-choice
    rm -rf /perf/mod/looks/nx-tune-*
    [ "$preview" = off ] || printf 'smartfilter\n' > /var/run/nx300m-preview-backend
    NX300M_MOD_ROOT=/perf/mod NX_STATE_DIR=/tmp/hud-$label NX_LUT_UI_LOG=/var/run/hud-$label.log /rescue/busybox timeout 30 \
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
    # Only the two frames used for the offline composite keep their alpha.
    case $label in wide|hud|drawer|peek) /perf/close.arm snapshot /perf/$label-after.pam ;;
        *) /perf/close.arm snapshot /perf/$label-after.ppm ;; esac
    # MENU now mirrors the footer: in the 344 px tune state it returns to the
    # card strip (keeping the draft), and only the strip exits. Send it
    # twice so both states close the same way, then drain the save question.
    /perf/close.arm key Menu
    /rescue/busybox usleep 300000
    /perf/close.arm key Menu
    /rescue/busybox usleep 300000
    grep -q '^LUT_HUD ' /perf/$label.log || true
    # A variant that touched a tune value leaves the panel dirty: MENU opens
    # the save question, so discard explicitly to close. On a clean panel the
    # extra edges are inert.
    /perf/close.arm key Left
    /perf/close.arm key Return
    attempt=0
    while kill -0 "$panel" 2>/dev/null; do
        attempt=$((attempt+1)); [ "$attempt" -lt 200 ] || { cat /perf/$label.log; exit 1; }
        /rescue/busybox usleep 100000
    done
    wait "$panel" || true
    cp /perf/actions.txt /perf/$label-actions.txt
    cp /var/run/hud-$label.log /perf/$label-ui.log
    [ ! -e /perf/mod/.state/lut-choice ] || echo "CHOICE-WRITTEN $label"
    set -- /perf/mod/looks/nx-tune-*
    [ ! -d "$1" ] || echo "TUNE-DIR $label"
    case $label in wide|hud|drawer|peek) gzip -f /perf/$label.ppm /perf/$label-after.pam ;;
        *) gzip -f /perf/$label.ppm /perf/$label-after.ppm ;; esac
}
noop() { :; }
# Tap the next look in the right-hand lane and use the bottom Fn action.
tap_first_look() {
    # Capturing the first frame can outlast the idle timer under QEMU.
    # Space wakes the carousel without choosing a look or changing a setting.
    /perf/close.arm key space
    /rescue/busybox usleep 300000
    for press in 1 2; do
        /perf/close.arm tap "$1" "$2"
        for attempt in 1 2 3 4 5 6; do
            if grep -q 'LUT_CHOICE event=select index=1 ' "/var/run/hud-$label.log"; then return; fi
            /rescue/busybox usleep 80000
        done
    done
    echo "The next carousel card was not selected ($label)"
    cat "/var/run/hud-$label.log"
    exit 1
}
pick_card() { tap_first_look 650 82; }
pick_wide_card() { tap_first_look 493 166; }
open_drawer() { pick_card; /rescue/busybox usleep 260000; /perf/close.arm tap 700 132; }
step_card() { /perf/close.arm key Right; }
step_group() { /perf/close.arm key Down; }
browse() {
    /perf/close.arm key Left
    /perf/close.arm key Right
    step_card
    step_group
    /perf/close.arm key Up
    /perf/close.arm key Left
    /perf/close.arm key Return
    /perf/close.arm burst
    /rescue/busybox usleep 260000
    /perf/close.arm swipe 120 94 740
    /perf/close.arm key Left
    /perf/close.arm key Right
}
legacy_idle() {
    /rescue/busybox usleep 1900000
    /perf/close.arm geometry /perf/legacy-idle.geometry
    read idle rest < /perf/legacy-idle.geometry
    [ "$idle" = 224 ] || { echo "legacy strip changed height: $idle"; exit 1; }
    /perf/close.arm tap 400 99
}
immersive() {
    /rescue/busybox usleep 1700000
    n=0
    while :; do
        /perf/close.arm geometry /perf/immersive-compact.geometry
        read compact rest < /perf/immersive-compact.geometry
        [ "$compact" != 86 ] || break
        n=$((n+1))
        [ "$n" -lt 15 ] || { cat /perf/$label.log "/var/run/hud-$label.log"; exit 1; }
        /rescue/busybox usleep 100000
    done
    step_card
    /rescue/busybox usleep 260000
    echo "HUD_IMMERSIVE_WAKE=PASS"
}
tune() { open_drawer; /perf/close.arm key Right; /perf/close.arm key Up; /perf/close.arm key Right; }
peek() {
    open_drawer
    /rescue/busybox usleep 400000
    /perf/close.arm tap 675 318
    /rescue/busybox usleep 300000
    /perf/close.arm geometry /perf/peek-folded.geometry
    read folded rest < /perf/peek-folded.geometry
    [ "$folded" = 58 ] || { echo "Touch did not fold the drawer: $folded"; exit 1; }
    /perf/close.arm key Up
    /perf/close.arm key Left
    /perf/close.arm key XF86HomePage
    /rescue/busybox usleep 300000
    /perf/close.arm geometry /perf/peek-expanded.geometry
    read expanded rest < /perf/peek-expanded.geometry
    [ "$expanded" = 344 ] || { echo "Fn did not expand the drawer: $expanded"; exit 1; }
    /perf/close.arm tap 675 318
}
hot() {
    trace=/var/run/hud-hot.log
    previous=$(grep -c 'LUT_PREFETCH group=' "$trace" || true)
    step_card
    worker= attempt=0
    while [ "$attempt" -lt 150 ]; do
        if [ "$(grep -c 'LUT_PREFETCH group=' "$trace" || true)" -gt "$previous" ]; then
            worker=$(sed -n 's/.* LUT_PREFETCH group=.* worker=\([0-9][0-9]*\)$/\1/p' "$trace" | tail -1)
            if [ -n "$worker" ] && kill -STOP "$worker" 2>/dev/null; then break; fi
        fi
        attempt=$((attempt+1)); /rescue/busybox usleep 20000
    done
    [ -n "$worker" ] && [ "$attempt" -lt 150 ] || { echo 'prefetch worker not observed'; exit 1; }
    step_card
    attempt=0
    while [ "$(grep -c '^preview-hot ' /perf/actions.txt || true)" -lt 2 ]; do
        attempt=$((attempt+1)); [ "$attempt" -lt 150 ] || break
        /rescue/busybox usleep 20000
    done
    kill -CONT "$worker" 2>/dev/null || true
    [ "$attempt" -lt 150 ] || { echo 'preview blocked by the prefetch worker'; exit 1; }
    echo 'HUD_PREFETCH_PAUSED_INPUT=PASS'
}
# Bug 1: preview on, step to a look, then step back to card 0. Steps are
# sequential, so two lefts return to the stock card from slot 2.
stock_back() { step_card; /rescue/busybox usleep 1500000; step_card; /rescue/busybox usleep 1500000;
    /perf/close.arm key Left; /perf/close.arm key Left; /rescue/busybox usleep 1500000; }
quick_off() { step_card; /rescue/busybox usleep 900000; /perf/close.arm tap 725 22; }
neighbour_taps() { pick_card; /perf/close.arm tap 145 82; }
# Bug 3: preview on, try a look, then let the emergency S1 channel end the
# session. /tmp/nxui-close is the production alternate path used when the
# evdev node is unavailable; both routes call request_s1_close().
shutter_restore() { step_card; /rescue/busybox usleep 1200000; : > /tmp/nxui-close; }
run_confirm() {
    expected=$1
    rm -f /perf/apply-started /perf/fail-apply
    [ "$expected" = 1 ] || : > /perf/fail-apply
    : > /perf/hold-apply
    NX300M_MOD_ROOT=/perf/mod NX_STATE_DIR=/tmp/hud-confirm-$expected /rescue/busybox timeout 20 \
        /perf/mod/bin/nxui.arm --live --lut --root /perf/mod --recipes /perf/mod/looks.txt \
        --engine /perf/engine.sh --font-file /usr/share/fonts/SDIC_GP_US_20120720.ttf \
        --font-metadata /perf/mod/fonts/mfw-font.charset > /perf/confirm-$expected.log 2>&1 &
    panel=$!
    n=0
    until grep -q '^FIRST_FRAME ' /perf/confirm-$expected.log; do
        n=$((n+1)); [ "$n" -lt 100 ] || { cat /perf/confirm-$expected.log; exit 1; }
        /rescue/busybox usleep 100000
    done
    step_card
    /perf/close.arm key Return
    n=0
    until [ -e /perf/apply-started ]; do
        n=$((n+1)); [ "$n" -lt 60 ] || { cat /perf/confirm-$expected.log; exit 1; }
        /rescue/busybox usleep 100000
    done
    n=0
    while /perf/close.arm mapped; do
        n=$((n+1)); [ "$n" -lt 15 ] || { echo 'Confirm still covers liveview'; exit 1; }
        /rescue/busybox usleep 100000
    done
    rm -f /perf/hold-apply
    n=0
    until grep -q "^BACKEND kind=1 ok=$expected " /perf/confirm-$expected.log; do
        n=$((n+1)); [ "$n" -lt 60 ] || { cat /perf/confirm-$expected.log; exit 1; }
        /rescue/busybox usleep 100000
    done
    if [ "$expected" = 0 ]; then
        /rescue/busybox usleep 400000
        /perf/close.arm mapped || { echo 'Failed confirm did not restore panel'; exit 1; }
        : > /tmp/nxui-close
    fi
    wait "$panel"
    echo "HUD_CONFIRM_$expected=PASS"
}

rm -f /perf/mod/.state/lut-hud-layout
rm -f /perf/mod/.state/lut-hud-theme
run_variant classic off noop
printf '1\n' > /perf/mod/.state/lut-hud-layout
run_variant legacy off legacy_idle
printf '1\n' > /perf/mod/.state/lut-hud-theme
run_variant wide off pick_wide_card
printf '2\n' > /perf/mod/.state/lut-hud-theme
run_variant hud off pick_card
run_variant keys off browse
run_variant immersive off immersive
printf '0\n' > /perf/mod/.state/lut-hud-motion
run_variant motion_off off immersive
rm -f /perf/mod/.state/lut-hud-motion
run_variant drawer off open_drawer
run_variant tune off tune
run_variant peek off peek
run_variant hot on hot
run_variant stock_back on stock_back
run_variant quick_off on quick_off
run_variant neighbours off neighbour_taps
run_variant shutter_restore on shutter_restore
rm -f /var/run/nx300m-preview-backend
run_confirm 1
run_confirm 0
rm -f /perf/mod/.state/lut-hud-layout /perf/mod/.state/lut-hud-theme /var/run/nx300m-preview-backend
printf 'HUD_PROBE_DONE\n'
'''

VARIANTS = ('classic', 'legacy', 'wide', 'hud', 'keys', 'immersive', 'motion_off', 'drawer', 'tune',
            'peek', 'hot', 'stock_back', 'quick_off', 'neighbours', 'shutter_restore')


def collect(out, name):
    # A full-frame PPM is ~1 MB and serial base64 is slow; the shared helper's
    # 120 s budget is too short for the screenshots.
    timeout = 900 if name.endswith(('.ppm.gz', '.pam.gz')) else 180
    command = 'printf "DATA_START\\n"; /rescue/busybox base64 /perf/' + name + '; printf "DATA_END\\n"'
    result = vm.call('exec', command, timeout=timeout)
    match = re.search(r'\r?\nDATA_START\r?\n([A-Za-z0-9+/=\r\n]*)DATA_END', result['output'])
    if not match:
        raise RuntimeError('Cannot collect ' + name)
    (out / name).write_bytes(base64.b64decode(match[1]))


def load_frame(path):
    """Return a PIL-readable path for either a PPM or a Netpbm PAM (P7).

    Pillow has no PAM reader and the HUD frame needs its alpha channel, so the
    P7 header is parsed here and the RGB payload is handed to Pillow through a
    temporary PPM. The composite reads the original .pam for alpha.
    """
    raw = path.read_bytes()
    if not raw.startswith(b'P7' + bytes((10,))):
        return path
    marker = b'ENDHDR' + bytes((10,))
    end = raw.index(marker) + len(marker)
    header = raw[:end].decode('ascii')
    fields = dict(line.split(' ', 1) for line in header.splitlines()[1:]
                  if ' ' in line)
    width, height = int(fields['WIDTH']), int(fields['HEIGHT'])
    depth = int(fields['DEPTH'])
    body = raw[end:]
    rgb = bytearray(width * height * 3)
    for i in range(width * height):
        rgb[i * 3:i * 3 + 3] = body[i * depth:i * depth + 3]
    from PIL import Image as _Image
    image = _Image.frombytes('RGB', (width, height), bytes(rgb))
    target = path.with_suffix('.ppm')
    image.save(target)
    return target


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
                  scope='Native ARM nxui + ARM Xvfb: original HUD 224, carousel 240, slim 160, compact 86, tune 344/58, classic 480; key/touch, boundary, group memory, hot preview and shutter undo',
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
        report['confirm_hidden_until_back_end_result'] = all(
            f'HUD_CONFIRM_{expected}=PASS' in execution['output'] for expected in (0, 1))
        if not report['confirm_hidden_until_back_end_result']:
            raise RuntimeError('Confirm success/failure checks did not run')
        # Full-frame PPMs are ~0.5-1.1 MB and the serial channel is the slow
        # part of this probe. Keep one capture per layout that the task asks
        # about (classic / HUD strip / open drawer) instead of all twelve.
        images = {('legacy', ''), ('wide', '-after'), ('hud', ''), ('hud', '-after'),
                  ('drawer', '-after'), ('peek', '-after')}
        for label in VARIANTS:
            for name in (f'{label}.log', f'{label}-ui.log', f'{label}.geometry',
                         f'{label}-after.geometry', f'{label}-actions.txt'):
                collect(out, name)
            for suffix in ('', '-after'):
                if (label, suffix) not in images:
                    continue
                ext = '.pam' if (suffix == '-after' and label in ('wide', 'hud', 'drawer', 'peek')) else '.ppm'
                collect(out, f'{label}{suffix}{ext}.gz')
                path = out / f'{label}{suffix}{ext}.gz'
                (out / f'{label}{suffix}{ext}').write_bytes(gzip.decompress(path.read_bytes()))
                path.unlink()
            before = (out / f'{label}.geometry').read_text().split()
            after = (out / f'{label}-after.geometry').read_text().split()
            log = (out / f'{label}.log').read_text(errors='replace')
            ui_log = re.sub(r'^\d+ \d+ ', '', (out / f'{label}-ui.log').read_text(errors='replace'), flags=re.M)
            frame = re.search(r'^FIRST_FRAME process_ms=(\d+)', log, re.M)
            report['captures'][label] = dict(
                width=int(before[0]), height=int(before[1]),
                x=int(before[2]), y=int(before[3]),
                after_height=int(after[0]),
                first_frame_ms=int(frame.group(1)) if frame else None,
                key_events=len(re.findall(r'^PANEL_KEY ', log, re.M)),
                confirm_events=len(re.findall(r'^LUT_CHOICE event=confirm', log, re.M)),
                hot_preview=len(re.findall(r'^LUT_HUD_PREVIEW_HOT ok', ui_log, re.M)),
                hot_off=len(re.findall(r'^LUT_HUD_PREVIEW_HOT_OFF ok', ui_log, re.M)),
                drawer_open=bool(re.search(r'^LUT_HUD drawer=1 height=344$', log, re.M)),
                shutter_restore=len(re.findall(r'^LUT_HUD shutter_restore started', log, re.M)),
                engine_calls=len((out / f'{label}-actions.txt').read_text().splitlines()),
                tune_dirs=f'TUNE-DIR {label}' in execution['output'],
                choice_written=f'CHOICE-WRITTEN {label}' in execution['output'],
            )
            if label not in ('hot', 'stock_back', 'quick_off', 'shutter_restore'):
                if report['captures'][label]['engine_calls']:
                    raise RuntimeError(f'{label} reached the engine with the preview off')
                if report['captures'][label]['choice_written'] or report['captures'][label]['tune_dirs']:
                    raise RuntimeError(f'preview-off {label} wrote card state')
        classic, hud, drawer = (report['captures'][name] for name in ('classic', 'hud', 'drawer'))
        if (classic['width'], classic['height']) != (480, 800):
            raise RuntimeError('classic panel is not the full 480x800 surface')
        for label in VARIANTS[1:]:
            capture = report['captures'][label]
            if capture['height'] != 800 or capture['x']:
                raise RuntimeError(f'{label} strip is not a full-width bottom window')
        if hud['width'] != 160:
            raise RuntimeError('Slim carousel is not 160 px')
        wide = report['captures']['wide']
        if wide['width'] != 240 or wide['after_height'] != 240:
            raise RuntimeError('The existing carousel preference did not retain its 240 px layout')
        legacy = report['captures']['legacy']
        if legacy['width'] != 224 or legacy['after_height'] != 224:
            raise RuntimeError('Original floating layout did not retain its 224 px geometry')
        for label in ('immersive', 'motion_off'):
            if report['captures'][label]['after_height'] != 160:
                raise RuntimeError(f'{label} did not restore the carousel')
        report['idle_and_wake'] = execution['output'].count('HUD_IMMERSIVE_WAKE=PASS') == 2
        if not report['idle_and_wake']:
            raise RuntimeError('Idle/wake did not run with animations enabled and disabled')
        keys = (out / 'keys-ui.log').read_text(errors='replace')
        indices = [int(x) for x in re.findall(r'LUT_CHOICE event=select index=(\d+)', keys)]
        if len(indices) < 15 or indices[1:3] != [0, 1] or indices[0] < 2:
            raise RuntimeError(f'Carousel wrap/burst sequence is incomplete: {indices}')
        if indices[-3:] != [0, indices[0], 0]:
            raise RuntimeError(f'Swipe must stop at the first look before the next key wraps: {indices}')
        report['boundary_stops_before_wrap'] = True
        report['group_position_restored'] = 'LUT_HUD group=0 index=1' in keys
        if not report['group_position_restored']:
            raise RuntimeError('Returning to the full list did not restore the previous look')
        for label in ('drawer', 'tune'):
            if report['captures'][label]['after_height'] != 344:
                raise RuntimeError(f'{label} tune window did not expand to 344 px')
        if report['captures']['peek']['after_height'] != 58:
            raise RuntimeError('The one-line tune window did not stay folded')
        if report['captures']['hot']['hot_preview'] == 0:
            raise RuntimeError('preview ON did not take the RAM-only hot path')
        report['input_while_prefetch_paused'] = 'HUD_PREFETCH_PAUSED_INPUT=PASS' in execution['output']
        if not report['input_while_prefetch_paused']:
            raise RuntimeError('prefetch pause did not exercise the hot input path')
        # Bug 1: stepping back to card 0 must publish the stock passthrough.
        # The strip shows three cards per page out of the full list, so two
        # lefts from slot 2 land on slot 0 rather than wrapping into the last
        # look.
        stock_log = (out / 'stock_back-ui.log').read_text(errors='replace')
        if not re.search(r'^\d+ \d+ LUT_CHOICE event=select index=0 ', stock_log, re.M):
            raise RuntimeError('stock_back never returned to the stock card')
        if report['captures']['stock_back']['hot_off'] == 0:
            raise RuntimeError('stock card did not publish the off passthrough')
        shortcut = report['captures']['quick_off']
        shortcut_log = (out / 'quick_off-ui.log').read_text(errors='replace')
        shortcut_indices = [int(i) for i in re.findall(r'LUT_CHOICE event=select index=(\d+)',shortcut_log)]
        if (len(shortcut_indices) != 2 or shortcut_indices[0] <= 0 or shortcut_indices[-1] != 0
                or not shortcut['hot_off'] or shortcut['choice_written'] or shortcut['confirm_events']):
            raise RuntimeError(f'Quick off did not select stock without saving: {shortcut_indices}, {shortcut}')
        report['quick_off_selects_stock_without_saving'] = True
        neighbour_log = (out / 'neighbours-ui.log').read_text(errors='replace')
        neighbour_indices = [int(i) for i in re.findall(r'LUT_CHOICE event=select index=(\d+)', neighbour_log)]
        if neighbour_indices != [1, 0]:
            raise RuntimeError(f'Touching the neighbouring names did not step in both directions: {neighbour_indices}')
        report['left_right_neighbour_taps'] = True
        # Bug 3: a shutter exit must spawn the undo.
        if report['captures']['shutter_restore']['shutter_restore'] == 0:
            raise RuntimeError('shutter exit did not schedule the preview undo')
        restore_log = (out / 'shutter_restore-ui.log').read_text(errors='replace')
        if 'LUT_HUD_PREVIEW_RESTORE ok=1' not in restore_log:
            raise RuntimeError('shutter exit did not complete the preview undo')
        # A strip capture that caught the first partial upload would have no
        # glyphs in the action row even though the geometry is correct. Check
        # the settled frame: the pre-tap snapshot still shows the first draw,
        # which Nuklear emits as a damaged sliver before the full strip exists.
        # Each layout must render its main content and footer.
        from PIL import Image, ImageChops
        with Image.open(out / 'hud.ppm') as raw:
            strip = raw.rotate(90, expand=True).convert('RGB')
            lane = strip.crop((20, 46, 240, 110))
            backdrop = strip.crop((0, 46, 1, 110)).resize(lane.size, Image.Resampling.NEAREST)
            if ImageChops.difference(lane,backdrop).getbbox() is not None:
                raise RuntimeError('Carousel draws a neighbouring card to the left of its first item')
        report['first_item_left_lane_empty'] = True
        for source, bands in (('wide-after.pam', ((0, 13, 800, 50), (0, 64, 800, 152),
                                                     (296, 152, 508, 182), (0, 192, 800, 221))),
                              ('hud-after.pam', ((0, 5, 800, 39), (0, 46, 800, 110),
                                                    (0, 121, 800, 150))),
                              ('drawer-after.pam', ((0, 0, 800, 44), (0, 50, 800, 286),
                                                       (0, 292, 800, 344))),
                              ('peek-after.pam', ((285, 8, 515, 50), (529, 8, 770, 50)))):
            with Image.open(load_frame(out / source)) as raw:
                image = raw.rotate(90, expand=True).convert('RGB')
            for box in bands:
                bright = sum(1 for pixel in image.crop(box).get_flattened_data()
                             if min(pixel[:3]) > 200)
                if bright < 50:
                    raise RuntimeError(f'{source} {box} has no glyph pixels ({bright})')
            if source == 'hud-after.pam':
                centres = []
                for left, right in ((49,129), (498,595), (599,691), (696,767)):
                    rows = [y for y in range(6,38)
                            if any(min(pixel)>145 for pixel in image.crop((left,y,right,y+1)).get_flattened_data())]
                    if not rows:
                        raise RuntimeError(f'Carousel toolbar label {left}:{right} is missing')
                    centres.append((rows[0]+rows[-1])/2)
                if max(centres)-min(centres)>1 or any(abs(y-22)>1 for y in centres):
                    raise RuntimeError(f'Carousel toolbar label centres differ: {centres}')
                report['toolbar_ink_centres_px'] = centres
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
