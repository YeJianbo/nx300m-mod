#!/bin/sh
# Independent services only: no camera injection, restart, or Wi-Fi setup.
. "${NX300M_MOD_ROOT:-/mnt/mmc/nx300m-mod}/common.sh"
restart_pending=${NX300M_RESTART_PENDING:-0}
unset NX300M_RESTART_PENDING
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
    menu_pid=$!
}
exec 7>"$STATE/mfw-entry.lock" || exit 1
flock -n 7 || { fn_note 'services exit: entry lock busy'; exit 0; }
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
        NX300M_MOD_ROOT="$ROOT" NX_STATE_DIR="$STATE" \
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
lut_first=0
pref=$data_root/.state/capture-boot
if [ -f "$pref" ] && [ ! -L "$pref" ] && [ -f "$ROOT/lut-boot.sh" ] &&
   [ ! -L "$ROOT/lut-boot.sh" ] && IFS= read -r choice < "$pref" && [ "$choice" = 1 ]; then
    lut_first=1
elif [ "$menu_candidate" = 1 ]; then
    start_menu_loader
fi
full_diagnostics=0
if [ -e "$ROOT/TRACE_HTTP" ] || [ "${NX_MFW_FULL_DIAGNOSTICS:-0}" = 1 ]; then
    full_diagnostics=1
    export NX_LUT_COMPAT_POLL=1
fi
# Ordinary wakes reuse one diagnostic directory per boot; full or failed runs
# get their own directory and only the newest two abnormal copies are kept.
DIAG_NORMAL=$STATE/diagnostics-$BOOT_ID
prune_diagnostics() {
    keep=2
    count=0
    for existing in $(ls -1dt "$STATE"/diagnostics-* 2>/dev/null); do
        [ -d "$existing" ] && [ ! -L "$existing" ] || continue
        [ "$existing" != "$DIAG_NORMAL" ] || continue
        count=$((count+1))
        [ "$count" -le "$keep" ] && continue
        rm -rf "$existing" || :
    done
}
retain_abnormal_diag() {
    [ "$DIAG" = "$DIAG_NORMAL" ] || return 0
    retain_base=$DIAG_NORMAL-$$
    retain_path=$retain_base
    retain_suffix=0
    while [ -e "$retain_path" ]; do
        retain_suffix=$((retain_suffix+1))
        retain_path=$retain_base-$retain_suffix
    done
    if mv "$DIAG" "$retain_path"; then
        DIAG=$retain_path
        printf '%s\n' "$DIAG" > "$STATE/latest-diagnostic"
        prune_diagnostics
    else
        fn_note 'services: cannot retain abnormal diagnostics'
    fi
}
if [ "$full_diagnostics" = 1 ]; then
    diag_base=$DIAG_NORMAL-$$
    DIAG=$diag_base
    diag_suffix=0
    while [ -e "$DIAG" ]; do
        diag_suffix=$((diag_suffix+1))
        DIAG=$diag_base-$diag_suffix
    done
    mkdir "$DIAG" || { fn_note 'services exit: diagnostic dir mkdir failed'; exit 1; }
    prune_diagnostics
else
    DIAG=$DIAG_NORMAL
    [ ! -L "$DIAG" ] || { fn_note 'services exit: diagnostic dir is a symbolic link'; exit 1; }
    mkdir -p "$DIAG" || { fn_note 'services exit: diagnostic dir mkdir failed'; exit 1; }
fi
printf '%s\n' "$DIAG" > "$STATE/latest-diagnostic"
printf '\nNX300M MFW independent services v1\n'
date
id
printf 'DISPLAY=%s listen=%s\n' "${DISPLAY:-:0}" "${NX_REMOTE_LISTEN:-127.0.0.1:8781}"
fn_note 'services begin'
if [ "$full_diagnostics" = 1 ]; then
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
    NX300M_REPLACE_SERVICE=1 /bin/sh "$ROOT/stop.sh" 7>&- || { fn_note 'services: stop for restart failed'; exit 1; }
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
    printf '%s\n' "$$" > "$STATE/dial-boot.pending"
    NX_DIAL_BOOT_OWNER=$$ NX_STATE_DIR="$STATE" /bin/sh "$ROOT/mode-dial-restore.sh" </dev/null >> "$STATE/mode-dial-restore.log" 2>&1 7>&- &
fi
# Start LUT restoration before the other workers so animation-restore
# can observe boot-restore.active and defer its own camera access.
if [ -f "$ROOT/lut-boot.sh" ] && [ ! -L "$ROOT/lut-boot.sh" ]; then
    /bin/sh "$ROOT/lut-boot.sh" </dev/null >> "$STATE/lut-boot.log" 2>&1 7>&- &
    lut_pid=$!
fi
wait_lut_admission() {
    waited=0
    while [ -n "${lut_pid:-}" ] && [ "$waited" -lt "$1" ] &&
          [ ! -e "$STATE/lut-admission-prewarmed" ] && kill -0 "$lut_pid" 2>/dev/null; do
        sleep 1
        waited=$((waited+1))
    done
}
# Run non-core restore workers sequentially in one low-priority queue so
# boot does not pile 5-7 scripts onto the single core and SD card at once.
# Keep mode-dial, lut-boot, and auto-iso outside this queue.
run_low_prio() {
    if command -v nice >/dev/null 2>&1; then
        nice -n 10 "$@"
    else
        "$@"
    fi
}
(
    if [ -f "$ROOT/animation-restore.sh" ] && [ ! -L "$ROOT/animation-restore.sh" ]; then
        ui_rc=0
        run_low_prio /bin/sh "$ROOT/animation-restore.sh" > "$STATE/animation-restore.last" 2>&1 || ui_rc=$?
        cat "$STATE/animation-restore.last" >> "$STATE/animation-restore.log" || :
        note=$(grep '^LENS_NOTICE exit=' "$STATE/animation-restore.last" | tail -n 1)
        fn_note "${note:-LENS_NOTICE unavailable} ui_exit=$ui_rc"
        if [ "$ui_rc" != 0 ]; then
            tail -n 3 "$STATE/animation-restore.last" | while IFS= read -r reason; do
                fn_note "UI_RESTORE detail=$reason"
            done
        fi
    fi
    wait_lut_admission 5
    if [ -f "$data_root/.state/fw-shutter-safe" ] && [ -f "$ROOT/shutter-safe-restore.sh" ] && [ ! -L "$ROOT/shutter-safe-restore.sh" ]; then
        run_low_prio /bin/sh "$ROOT/shutter-safe-restore.sh" >> "$STATE/shutter-safe-restore.log" 2>&1 || :
    fi
    if [ -f "$data_root/.state/fw-highiso-nr" ] && [ -f "$ROOT/high-iso-nr-restore.sh" ] && [ ! -L "$ROOT/high-iso-nr-restore.sh" ]; then
        run_low_prio /bin/sh "$ROOT/high-iso-nr-restore.sh" >> "$STATE/high-iso-nr-restore.log" 2>&1 || :
    fi
    if [ -f "$ROOT/firmware-mod-restore.sh" ] && [ ! -L "$ROOT/firmware-mod-restore.sh" ] &&
       { [ -r /usr/lib/nx300m-mod/preload.sh ] || [ -f /var/run/nx300m-firmware-mod-ready ] ||
         [ -f /var/run/nx300m-exposure-ready ]; }; then
        run_low_prio /bin/sh "$ROOT/firmware-mod-restore.sh" >> "$STATE/fw-restore-worker.log" 2>&1 || :
    fi
    if [ -f "$ROOT/VIEW_ASSIST_DISABLED" ]; then
        if [ -e "$STATE/view-assist.pid" ]; then
            run_low_prio /bin/sh "$ROOT/view-assist.sh" stop >/dev/null 2>&1 || :
        fi
    elif [ -f "$ROOT/view-assist.sh" ] && [ ! -L "$ROOT/view-assist.sh" ]; then
        # Start the view-assist daemon only from saved preferences. Judge
        # the saved prefs once: with every aid off and no daemon pidfile
        # there is nothing to do (fresh boot), so skip sync and the retry
        # loop entirely instead of re-reading the SD prefs every second.
        # A stale pidfile (service restart) still gets one sync to stop
        # the daemon. With any aid on, retry briefly because the daemon
        # exits at once without an X display; survived means the pidfile
        # pid still execs view_assist.arm on two checks 1 s apart. Sync
        # never writes preferences, so a manual toggle still wins.
        va_data=${NX300M_MOD_SOURCE_ROOT:-$ROOT}
        va_any=0
        for va_name in view-mask view-zebra view-center view-pip view-ghost; do
            va_pref=$va_data/.state/$va_name
            if [ -f "$va_pref" ] && [ ! -L "$va_pref" ]; then
                IFS= read -r va_value < "$va_pref" || va_value=0
                case $va_name:$va_value in
                    view-mask:[12]|view-zebra:[12]|view-center:1|view-pip:1|view-ghost:1)
                        va_any=1; break ;;
                esac
            fi
        done
        if [ "$va_any" = 1 ] || [ -e "$STATE/view-assist.pid" ]; then
            run_low_prio /bin/sh "$ROOT/view-assist.sh" sync >/dev/null 2>&1 || :
            if [ "$va_any" = 1 ]; then
                va_seen=0; va_i=0
                while [ "$va_i" -lt 30 ]; do
                    va_pid=
                    if [ -f "$STATE/view-assist.pid" ] && [ ! -L "$STATE/view-assist.pid" ]; then
                        IFS= read -r va_pid < "$STATE/view-assist.pid" || va_pid=
                    fi
                    case $va_pid in ''|*[!0-9]*) va_pid= ;; esac
                    if [ -n "$va_pid" ] && [ "$(readlink "/proc/$va_pid/exe" 2>/dev/null)" = "$ROOT/bin/view_assist.arm" ]; then
                        va_seen=$((va_seen+1))
                        [ "$va_seen" -ge 2 ] && break
                    else
                        va_seen=0
                        run_low_prio /bin/sh "$ROOT/view-assist.sh" sync >/dev/null 2>&1 || :
                    fi
                    va_i=$((va_i+1)); sleep 1
                done
            fi
        fi
    fi
) </dev/null >> "$STATE/view-assist-sync.log" 2>&1 7>&- &
restore_iso=0
if [ -f "$data_root/.state/fw-auto-iso-max" ] && [ -f "$ROOT/auto-iso-restore.sh" ] && [ ! -L "$ROOT/auto-iso-restore.sh" ]; then
    restore_iso=1
fi
if [ "$menu_candidate:$lut_first" = 1:1 ] || [ "$restore_iso" = 1 ]; then
    # File prewarm ends just before Still takes the camera. Wait for the
    # actual boot process, keeping the menu fallback for non-shooting modes.
    (
        waited=0
        while [ "$waited" -lt 12 ] && [ -n "${lut_pid:-}" ] &&
              kill -0 "$lut_pid" 2>/dev/null; do
            sleep 1
            waited=$((waited+1))
        done
        if [ "$menu_candidate:$lut_first" = 1:1 ]; then
            start_menu_loader
            [ -z "${menu_pid:-}" ] || wait "$menu_pid" || :
        fi
        if [ "$restore_iso" = 1 ]; then
            # A slow S2 startup may outlive the menu fallback. Keep ISO out
            # of that transaction, including the liveview readiness wait.
            while [ -n "${lut_pid:-}" ] && kill -0 "$lut_pid" 2>/dev/null; do
                [ "$waited" -lt 150 ] || { fn_note 'AUTO_ISO deferred too long; LUT boot still running'; exit 75; }
                sleep 1
                waited=$((waited+1))
            done
            iso_rc=0
            iso_attempt="$STATE/auto-iso-restore.last"
            /bin/sh "$ROOT/auto-iso-restore.sh" > "$iso_attempt" 2>&1 || iso_rc=$?
            cat "$iso_attempt" >> "$STATE/auto-iso-restore.log" || :
            fn_note "AUTO_ISO boot exit=$iso_rc"
            if [ "$iso_rc" != 0 ]; then
                tail -n 2 "$iso_attempt" | while IFS= read -r reason; do
                    fn_note "AUTO_ISO detail=$reason"
                done
            fi
        fi
    ) </dev/null >/dev/null 2>&1 7>&- &
fi
if [ "$restart_service" = 1 ]; then
    NX300M_AUTO_START=0 NX300M_RESTART_PENDING="$restart_pending" /bin/sh "$ROOT/start.sh" 7>&-
else
    NX300M_RESTART_PENDING="$restart_pending" /bin/sh "$ROOT/start.sh" 7>&-
fi
result=$?
if [ "$restart_service" = 1 ] && [ "$result" -eq 0 ]; then
    rm -f "$ROOT/RESTART_SERVICE" || fn_note 'services: restart marker removal failed'
    fn_note 'services: restart marker cleared after ready'
fi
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
    retain_abnormal_diag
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
        rm -f "$DIAG/$output" "$DIAG/$output.pending"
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
        rm -f "$DIAG/gallery-root.json" "$DIAG/gallery-root.json.pending"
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
if [ "$full_diagnostics" = 1 ] || [ "$http_failed" -ne 0 ]; then
    cp "$LOG" "$DIAG/remote.log"
fi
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
if [ "$http_failed" -ne 0 ]; then
    retain_abnormal_diag
fi
printf 'Independent service entry finished. This does not verify phone connectivity or imaging.\n'
