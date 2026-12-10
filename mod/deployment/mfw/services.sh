#!/bin/sh
# Independent services only: no camera injection, restart, or Wi-Fi setup.
. "${NX300M_MOD_ROOT:-/mnt/mmc/nx300m-mod}/common.sh"
[ -e "$ROOT/DISABLED" ] && exit 0
# A separate preference controls only the boot-time service start. DISABLED
# remains the full-stop marker (no menu hook, no service, no watcher).
data_root=${NX300M_MOD_SOURCE_ROOT:-$ROOT}
self_start=1
if [ -f "$data_root/.state/nxmod-autostart" ] && [ ! -L "$data_root/.state/nxmod-autostart" ]; then
    IFS= read -r self_start < "$data_root/.state/nxmod-autostart" || self_start=1
fi
case $self_start in 0|1) ;; *) self_start=1 ;; esac
# The menu path is a review candidate until the independent option is
# authorized. Without this explicit marker, auto-start=0 is ignored and the
# ordinary full boot runs, so a 0 preference cannot strand the camera.
menu_candidate=0
[ "${NXMOD_MENU_CANDIDATE:-0}" = 1 ] && menu_candidate=1
if [ -f "$data_root/MENU_CANDIDATE" ] && [ ! -L "$data_root/MENU_CANDIDATE" ]; then
    menu_candidate=1
fi
if [ "$menu_candidate" = 0 ]; then
    if [ "$self_start" = 0 ]; then
        fn_note 'services: menu candidate disabled; ignoring nxmod-autostart=0'
        self_start=1
    fi
    unset NXMOD_MENU_ONLY
fi
# MENU_ONLY is set by the connected front entry; on-demand must win so the
# explicit request still runs the original full service chain.
[ "${NXMOD_MENU_ONLY:-0}" = 1 ] && self_start=0
[ "${NXMOD_ONDEMAND:-0}" = 1 ] && self_start=1
start_menu_loader() {
    [ -f "$ROOT/nxmod-menu-loader.sh" ] && [ ! -L "$ROOT/nxmod-menu-loader.sh" ] || return 0
    /bin/sh "$ROOT/nxmod-menu-loader.sh" </dev/null >>"$STATE/nxmod-menu-loader.log" 2>&1 7>&- &
}
if [ "$self_start" = 0 ]; then
    unset NXMOD_MENU_ONLY
    # Run the registration synchronously here. If the pure-RAM loader cannot
    # attach, open the existing settings page directly: the user can restore
    # auto-start, and no WiFi/remote/LUT service is started. This avoids the
    # ordinary "off" preference becoming an in-machine dead end.
    menu_ok=0
    if [ -f "$ROOT/nxmod-menu-loader.sh" ] && [ ! -L "$ROOT/nxmod-menu-loader.sh" ]; then
        /bin/sh "$ROOT/nxmod-menu-loader.sh" </dev/null >>"$STATE/nxmod-menu-loader.log" 2>&1 7>&-
        if [ -f "$STATE/nxmod-menu-status" ] && grep -q 'menu=1$' "$STATE/nxmod-menu-status" 2>/dev/null; then
            menu_ok=1
        fi
    fi
    if [ "$menu_ok" = 0 ] && [ -x "$ROOT/bin/nxui.arm" ] && [ -f "$ROOT/mfw-panel.sh" ]; then
        NX300M_MOD_ROOT="$ROOT" NX_STATE_DIR="$data_root/.state" \
            NX300M_MOD_SOURCE_ROOT="$data_root" DISPLAY="${DISPLAY:-:0}" \
            LD_PRELOAD= LD_AUDIT= /bin/sh "$ROOT/mfw-panel.sh" settings \
            </dev/null >>"$STATE/nxmod-fallback-panel.log" 2>&1 7>&- &
        fn_note 'services: menu loader unavailable; opened settings fallback'
    fi
    # Keep the stock-menu watcher alive so selecting NXMOD can start the same
    # MFW entry later. No diagnostics, hotspot, LUT or remote service starts.
    if [ -f "$ROOT/nxmod-ondemand.sh" ] && [ ! -L "$ROOT/nxmod-ondemand.sh" ]; then
        /bin/sh "$ROOT/nxmod-ondemand.sh" </dev/null >>"$STATE/nxmod-ondemand.log" 2>&1 7>&- &
    fi
    fn_note 'services: nxmod-autostart=0; watcher only'
    printf 'NXMOD boot auto-start is off; stock menu watcher only.\n'
    exit 0
fi
unset NXMOD_MENU_ONLY
exec 7>"$STATE/mfw-entry.lock" || exit 1
flock -n 7 || { fn_note 'services exit: entry lock busy'; exit 0; }
[ "$menu_candidate" = 1 ] && start_menu_loader
diag_base=$STATE/diagnostics-$BOOT_ID-$$
DIAG=$diag_base
diag_suffix=0
# Snapshot restore can reuse both boot ID and PID while SD logs survive.
while [ -e "$DIAG" ]; do
    diag_suffix=$((diag_suffix+1))
    DIAG=$diag_base-$diag_suffix
done
mkdir "$DIAG" || { fn_note 'services exit: diagnostic dir mkdir failed'; exit 1; }
printf '%s\n' "$DIAG" > "$STATE/latest-diagnostic"
printf '\nNX300M MFW independent services v1\n'
date
id
printf 'DISPLAY=%s listen=%s\n' "${DISPLAY:-:0}" "${NX_REMOTE_LISTEN:-127.0.0.1:8781}"
fn_note 'services begin'
full_diagnostics=0
if [ -e "$ROOT/TRACE_HTTP" ] || [ "${NX_MFW_FULL_DIAGNOSTICS:-0}" = 1 ]; then
    full_diagnostics=1
    printf 'requested\n' > "$DIAG/full-diagnostics.state"
else
    printf 'skipped\n' > "$DIAG/full-diagnostics.state"
    for skipped in camera-info camera-status mods-status network-status gallery-root camera-loading; do
        printf 'skipped\n' > "$DIAG/$skipped.state"
    done
fi

network_report() {
    printf '\n== Network addresses (read only) ==\n'
    if command -v ip >/dev/null 2>&1; then
        ip addr show
    elif command -v ifconfig >/dev/null 2>&1; then
        ifconfig -a
    fi
    [ ! -r /proc/net/route ] || cat /proc/net/route
}
[ "$full_diagnostics" = 0 ] || network_report

# A deployment marker requests replacement of this service only, including
# an old daemon restored by the camera's snapshot. stop.sh checks its identity.
restart_service=0
if [ -e "$ROOT/RESTART_SERVICE" ]; then
    fn_note 'services: RESTART_SERVICE requested, stopping owned daemon'
    /bin/sh "$ROOT/stop.sh" 7>&- || { fn_note 'services: stop for restart failed'; exit 1; }
    rm -f "$ROOT/RESTART_SERVICE" || { fn_note 'services: restart marker removal failed'; exit 1; }
    fn_note 'services: restart marker cleared'
    restart_service=1
fi
unset NX_REMOTE_TRACE_HTTP http_proxy HTTP_PROXY https_proxy HTTPS_PROXY all_proxy ALL_PROXY
if [ -e "$ROOT/TRACE_HTTP" ]; then
    export NX_REMOTE_TRACE_HTTP=1
fi
# The startup script has its own bounded wait and exact-process ownership.
# Close this worker's entry lock in its descendants.
# Imaging restore does not depend on HTTP readiness. Start it as soon as RAM
# staging/replacement has finished, rather than after the daemon's wait.
if [ -f "$ROOT/mode-dial-restore.sh" ] && [ ! -L "$ROOT/mode-dial-restore.sh" ]; then
    /bin/sh "$ROOT/mode-dial-restore.sh" </dev/null >> "$STATE/mode-dial-restore.log" 2>&1 7>&- &
fi
if [ -f "$ROOT/animation-restore.sh" ] && [ ! -L "$ROOT/animation-restore.sh" ]; then
    /bin/sh "$ROOT/animation-restore.sh" </dev/null >> "$STATE/animation-restore.log" 2>&1 7>&- &
fi
if [ -f "$ROOT/firmware-mod-restore.sh" ] && [ ! -L "$ROOT/firmware-mod-restore.sh" ] &&
   { [ -r /usr/lib/nx300m-mod/preload.sh ] || [ -f /var/run/nx300m-firmware-mod-ready ] ||
     [ -f /var/run/nx300m-exposure-ready ]; }; then
    /bin/sh "$ROOT/firmware-mod-restore.sh" </dev/null >> "$STATE/fw-restore-worker.log" 2>&1 7>&- &
fi
if [ -f "$ROOT/lut-boot.sh" ] && [ ! -L "$ROOT/lut-boot.sh" ]; then
    /bin/sh "$ROOT/lut-boot.sh" </dev/null >> "$STATE/lut-boot.log" 2>&1 7>&- &
fi
if [ "$restart_service" = 1 ]; then
    NX300M_AUTO_START=0 /bin/sh "$ROOT/start.sh" 7>&-
else
    /bin/sh "$ROOT/start.sh" 7>&-
fi
result=$?
fn_note "services: start exit=$result"
printf 'start_exit=%s\n' "$result"
# Keep the stock-menu request consumer resident even when the first boot
# start failed: selecting NXMOD is the explicit retry path and must not need
# a reboot. It is also resident after a normal boot so selecting NXMOD while
# the service is already running opens its settings.
if [ "$menu_candidate" = 1 ] && [ -f "$ROOT/nxmod-ondemand.sh" ] &&
   [ ! -L "$ROOT/nxmod-ondemand.sh" ]; then
    /bin/sh "$ROOT/nxmod-ondemand.sh" </dev/null >>"$STATE/nxmod-ondemand.log" 2>&1 7>&- &
    fn_note 'services: nxmod watcher started'
fi
if [ "$result" -ne 0 ]; then
    printf 'Startup failed; inspect remote.log and supervisor.log. No camera restart attempted.\n'
    exit "$result"
fi
# Opt-in boot-time hotspot: the camera menu writes .state/hotspot-autostart=1
# under the SD data root. Start only after the HTTP daemon is ready so the
# phone has a service to reach, and never fight the stock RVF for the radio:
# hotspot.sh refuses a foreign interface/daemon owner and reports failed:<stage>
# without killing it. The hotspot seed/password lives on the data root, so the
# same key survives reboots.
data_root=${NX300M_MOD_SOURCE_ROOT:-$ROOT}
hotspot_autostart=$(sed -n '1p' "$data_root/.state/hotspot-autostart" 2>/dev/null) || hotspot_autostart=0
case $hotspot_autostart in
    1)
        hotspot_script=$ROOT/hotspot.sh
        [ -r "$hotspot_script" ] && [ ! -L "$hotspot_script" ] || hotspot_script=$data_root/hotspot.sh
        if [ -r "$hotspot_script" ] && [ ! -L "$hotspot_script" ]; then
            # hotspot.sh keeps its seed/SSID on NX300M_MOD_SOURCE_ROOT, so the
            # WPA key is reused across cold boots while the bytes still come
            # from the verified RAM runtime.
            ( /bin/sh "$hotspot_script" start \
                </dev/null >> "$STATE/hotspot-autostart.log" 2>&1 7>&- ) &
            fn_note 'services: hotspot autostart requested'
        fi ;;
esac

inspect_remote() {
    record_alive || return 0
    printf '\n== Owned remote process %s ==\n' "$REC_PID"
    for item in status wchan syscall stack; do
        printf '\n-- %s --\n' "$item"
        [ ! -r "/proc/$REC_PID/$item" ] || cat "/proc/$REC_PID/$item"
    done
    ls -l "/proc/$REC_PID/fd"
    printf '\n-- TCP sockets --\n'
    cat /proc/net/tcp
}

trace_pid=
if [ -e "$ROOT/TRACE_HTTP" ]; then
    inspect_remote > "$DIAG/http-process-before.log" 2>&1
    if [ -x /usr/bin/strace ] && command -v timeout >/dev/null 2>&1 && record_alive; then
        # Stock BusyBox 1.20.2 requires -t; bare 8 is treated as a program.
        timeout -t 8 -s INT /usr/bin/strace -tt -T -s 128 -p "$REC_PID" -o "$DIAG/http-syscalls.log" 7>&- &
        trace_pid=$!
    else
        printf 'System-call trace unavailable; process snapshots still collected.\n'
    fi
fi
http_failed=0
if command -v wget >/dev/null 2>&1; then
    probes=health
    if [ "$full_diagnostics" = 1 ]; then probes="$probes camera/info camera/status mods/status network/status"; fi
    for probe in $probes; do
        case "$probe" in
            health) output=health.json ;;
            camera/info) output=camera-info.json ;;
            camera/status) output=camera-status.json ;;
            mods/status) output=mods-status.json ;;
            network/status) output=network-status.json ;;
        esac
        wget -T 3 -Y off -O "$DIAG/$output.pending" "http://127.0.0.1:8781/api/v1/$probe" 7>&- 2>"$DIAG/$output.client.log"
        probe_result=$?
        printf 'http_probe=%s exit=%s\n' "$probe" "$probe_result"
        if [ "$probe_result" = 0 ]; then
            mv "$DIAG/$output.pending" "$DIAG/$output"
        else
            http_failed=1
        fi
    done
    if [ "$full_diagnostics" = 1 ]; then
        wget -T 3 -Y off -O "$DIAG/gallery-root.json.pending" 'http://127.0.0.1:8781/cgi-bin/dirlist' 7>&- 2>"$DIAG/gallery-root.json.client.log"
        probe_result=$?
        printf 'http_probe=gallery-root exit=%s\n' "$probe_result"
        if [ "$probe_result" = 0 ]; then
            mv "$DIAG/gallery-root.json.pending" "$DIAG/gallery-root.json"
        else
            http_failed=1
        fi
    fi
    if [ "$http_failed" = 0 ]; then
        printf 'http-probes-passed\n' > "$DIAG/http-probes.state"
    else
        printf 'http-probes-failed\n' > "$DIAG/http-probes.state"
    fi
else
    printf 'HTTP probes skipped: wget unavailable.\n'
    printf 'http-probes-unavailable\n' > "$DIAG/http-probes.state"
fi
if [ -n "$trace_pid" ]; then
    wait "$trace_pid"
    printf 'trace_exit=%s (inspect trace output; nonzero is not a pass)\n' "$?"
fi
if [ -e "$ROOT/TRACE_HTTP" ]; then
    inspect_remote > "$DIAG/http-process-after.log" 2>&1
    rm -f "$ROOT/TRACE_HTTP"
fi
cp "$LOG" "$DIAG/remote.log"
camera_loading_report() (
    # Capture the installed MFW identity and the actual app's mappings. These
    # small files let offline analysis use this camera's library, not an old mod.
    set -eu
    loading=$DIAG/camera-loading
    mkdir "$loading"
    cp /etc/version.info "$loading/version.info"
    cp /usr/lib/libmisc.so "$loading/libmisc.so"
    cmp -s /usr/lib/libmisc.so "$loading/libmisc.so"
    readlink -f /usr/lib/libmisc.so > "$loading/libmisc.path"
    stat -L -c '%d:%i %s %n' /usr/lib/libmisc.so > "$loading/libmisc.stat"
    cat /proc/uptime > "$loading/uptime"
    count=0
    camera=
    for entry in /proc/[0-9]*/exe; do
        target=$(readlink "$entry" 2>/dev/null) || continue
        case $target in
            /usr/bin/di-camera-app-nx300|/usr/bin/di-camera-app)
                camera=${entry#/proc/}; camera=${camera%/exe}
                count=$((count+1)) ;;
        esac
    done
    printf 'camera_count=%s\n' "$count"
    [ "$count" -eq 1 ] || exit 1
    printf '%s\n' "$camera" > "$loading/camera.pid"
    before=$(cat "/proc/$camera/stat")
    for item in status cmdline stat maps; do
        cat "/proc/$camera/$item" > "$loading/camera.$item"
    done
    readlink "/proc/$camera/exe" > "$loading/camera.exe"
    stat -L -c '%d:%i %s %n' "/proc/$camera/exe" > "$loading/camera-exe.stat"
    after=$(cat "/proc/$camera/stat")
    # Compare starttime only: CPU times and other stat fields change normally.
    before=${before##*) }; after=${after##*) }
    set -- $before; shift 19; before_start=$1
    set -- $after; shift 19
    [ "$before_start" = "$1" ] || exit 1
    printf 'camera_pid=%s starttime=%s\n' "$camera" "$before_start"
    printf 'copied_installed_libmisc=yes camera_commands_sent=no\n'
)
if [ "$full_diagnostics" = 1 ]; then
    camera_loading_report > "$DIAG/camera-loading.log" 2>&1
    loading_result=$?
    if [ "$loading_result" -eq 0 ]; then
        printf 'camera-loading-readonly-captured\n' > "$DIAG/camera-loading.state"
    else
        printf 'camera-loading-capture-failed\n' > "$DIAG/camera-loading.state"
    fi
fi
printf 'Independent service entry finished. This does not verify phone connectivity or imaging.\n'
