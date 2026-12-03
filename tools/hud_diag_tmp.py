import json, time, sys
from pathlib import Path
import probe_menu_startup_vm as vm
from zipfile import ZipFile

ROOT=Path(__file__).resolve().parents[1]
OUT=ROOT/'outputs/review/2026-12-03-hud-diag'
if OUT.exists(): raise SystemExit('exists')
archive=ROOT/'outputs/looks/lightroom-import/on-camera-test/nx300m-lut-color-test.zip'
with ZipFile(archive) as z:
    catalogue=z.read('nx300m-mod/looks.txt').decode().rstrip()
PROBE = r'''#!/bin/sh
set -eu
export DISPLAY=:97 NX300M_LUT_SKIP_PREVIEW_SYNC=1 NX_PANEL_TRACE=1
/perf/close.arm ping
cp /perf/close.arm /usr/bin/di-camera-app-nx300
chmod 755 /usr/bin/di-camera-app-nx300
/usr/bin/di-camera-app-nx300 stock-parent > /perf/stock-parent.log 2>&1 &
stock=$!
trap 'kill "$stock" 2>/dev/null || :' EXIT
attempt=0
until [ -s /perf/stock-parent.ready ]; do attempt=$((attempt+1)); [ "$attempt" -lt 100 ] || exit 1; /rescue/busybox usleep 100000; done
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
NX300M_MOD_ROOT=/perf/mod NX_STATE_DIR=/tmp/hud-classic /rescue/busybox timeout 20 \
  /perf/mod/bin/nxui.arm --live --lut --root /perf/mod --recipes /perf/mod/looks.txt \
  --engine /perf/engine.sh --font-file /usr/share/fonts/SDIC_GP_US_20120720.ttf \
  --font-metadata /perf/mod/fonts/mfw-font.charset > /perf/panel.log 2>&1 &
panel=$!
attempt=0
while ! grep -q '^FIRST_FRAME ' /perf/panel.log; do
  kill -0 "$panel" 2>/dev/null || { echo PANEL-DIED; cat /perf/panel.log; exit 1; }
  attempt=$((attempt+1)); [ "$attempt" -lt 200 ] || { echo FIRST-FRAME-TIMEOUT; cat /perf/panel.log; exit 1; }
  /rescue/busybox usleep 100000
done
echo "PANEL-PID=$panel STOCK-PID=$stock"
/rescue/busybox usleep 400000
echo "--- stock alive? ---"; kill -0 "$stock" && echo STOCK-ALIVE || echo STOCK-DEAD
echo "--- panel alive? ---"; kill -0 "$panel" && echo PANEL-ALIVE || echo PANEL-DEAD
echo "--- focus ---"; /perf/close.arm focus
echo "--- windows ---"; /perf/close.arm windows
echo "--- geometry ---"; /perf/close.arm geometry /perf/classic.geometry; cat /perf/classic.geometry
echo "--- stock log ---"; cat /perf/stock-parent.log || true
echo "--- panel tail ---"; tail -25 /perf/panel.log
/perf/close.arm key Menu || true
wait "$panel" || true
printf 'DIAG_DONE\n'
'''
vm.OUT=OUT
vm.PROBE=PROBE.replace('@CATALOGUE@',catalogue)
FOCUS=r'''    if(argc==2 && !strcmp(argv[1],"focus")) {
        Window f;int r;XGetInputFocus(d,&f,&r);
        XWindowAttributes a;int ok=XGetWindowAttributes(d,f,&a);
        printf("FOCUS 0x%lx revert=%d exists=%d size=%dx%d\n",f,r,ok,a.width,a.height);
        XCloseDisplay(d);return 0;
    }
    if(argc==2 && !strcmp(argv[1],"windows")) {
        Window root,parent,*kids=NULL;unsigned n=0;
        XQueryTree(d,DefaultRootWindow(d),&root,&parent,&kids,&n);
        for(unsigned i=0;i<n;i++){
            XWindowAttributes a;char *name=NULL;
            XFetchName(d,kids[i],&name);
            XGetWindowAttributes(d,kids[i],&a);
            printf("WINDOW 0x%lx %dx%d mapped=%d name=%s\n",kids[i],a.width,a.height,a.map_state,name?name:"-");
            if(name)XFree(name);
        }
        if(kids)XFree(kids);
        XCloseDisplay(d);return 0;
    }
'''
vm.DRIVER=vm.DRIVER.replace('    Window w; int revert; XGetInputFocus(d,&w,&revert);',
  '    int capture_only=argc==3 && !strcmp(argv[1],"snapshot");\n'+FOCUS+'    Window w; int revert; XGetInputFocus(d,&w,&revert);',1)
vm.EXTRA_FILES={'perf/mod/fonts/mfw-font.charset':(ROOT/'outputs/metol/mfw-font.charset').read_bytes()}
with ZipFile(archive) as z:
    vm.EXTRA_FILES.update({'perf/mod/'+n.removeprefix('nx300m-mod/'):z.read(n) for n in z.namelist() if '/looks/' in n and n.endswith('.d4lut')})
vm.prepare()
print(vm.call('start'))
deadline=time.monotonic()+180
while time.monotonic()<deadline:
    if (OUT/'serial.log').exists() and 'MENU_PERF_VM_READY' in (OUT/'serial.log').read_text(errors='replace'): break
    time.sleep(.5)
e=vm.call('exec','/bin/sh /perf/probe.sh',timeout=180)
print(e['exit_code']); print(e['output'][:8000])
print(vm.call('stop'))
