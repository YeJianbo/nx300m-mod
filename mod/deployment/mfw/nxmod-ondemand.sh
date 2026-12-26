#!/bin/sh
# On-demand NXMOD launcher. The stock Settings callback only publishes a
# request; this process serializes and consumes it, then runs the same MFW
# service entry used at boot. It is safe to invoke repeatedly.
set -eu
set -f
umask 077
unset NXMOD_MENU_ONLY
. "${NX300M_MOD_ROOT:-/mnt/mmc/nx300m-mod}/common.sh"
request=${NX300M_NXMOD_REQUEST:-/var/run/nx300m-nxmod-request}
request_alt=/tmp/nx300m-nxmod-request
log=$STATE/nxmod-ondemand.log
failure=$STATE/nxmod-last-failure
source_root=${NX300M_MOD_SOURCE_ROOT:-/mnt/mmc/nx300m-mod}

[ ! -e "$ROOT/DISABLED" ] || exit 0
[ ! -e "${NX300M_MOD_SOURCE_ROOT:-$ROOT}/DISABLED" ] || exit 0
mkdir -p "$STATE" || exit 1
exec 9>"$STATE/nxmod-ondemand.lock" || exit 1
flock -n 9 || exit 0
fn_note 'nxmod ondemand watcher begin'

idle_delay=0.500
conf=$source_root/.state/perf-tuning.conf
if [ -f "$conf" ] && [ ! -L "$conf" ] && [ "$(stat -c %s "$conf")" -le 4096 ]; then
    # Read once. Never source card contents as shell commands.
    idle_delay=$(LC_ALL=C awk '
        BEGIN { ms=500 }
        { bytes+=length($0)+1; if (bytes>4097) { ms=500; exit } }
        { sub(/#.*/, "") }
        /^[ \t]*ondemand_poll_ms[ \t]*=[ \t]*[-+]?[0-9]+[ \t\r]*$/ {
            sub(/^[^=]*=/, ""); ms=$0+0
            if (ms<200) ms=200
            if (ms>2000) ms=2000
        }
        END { printf "%d.%03d", int(ms/1000), ms%1000 }
    ' "$conf") || idle_delay=0.500
fi

while :; do
    [ -e "$ROOT/DISABLED" ] && exit 0
    if [ -e "$request" ]; then
        req=$request
    elif [ -e "$request_alt" ]; then
        req=$request_alt
    else
        sleep "$idle_delay" 2>/dev/null || sleep 1
        continue
    fi
    [ -f "$req" ] && [ ! -L "$req" ] || { sleep "$idle_delay" 2>/dev/null || sleep 1; continue; }
    action=
    IFS= read -r action < "$req" || action=
    rm -f "$req" || :
    case $action in
        start*) ;;
        *) fn_note "nxmod ondemand: ignored request '$action'"; continue ;;
    esac
    printf '%s nxmod ondemand request: %s\n' "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" "$action" >> "$log"
    if record_alive; then
        fn_note "nxmod ondemand: already running pid=$REC_PID"
        rm -f "$failure"
        printf 'already running pid=%s\n' "$REC_PID" > "$STATE/nxmod-last-status"
    else
        rm -f "$failure"
        rc=0
        # On-demand follows the original full boot chain: the Wi-Fi admission
        # worker first, then the RAM service entry. Both are idempotent.
        lens=/mnt/mmc/nx300m-lens-debug/autoexec-wifi.sh
        if [ -r "$lens" ] && [ ! -L "$lens" ]; then
            /bin/sh "$lens" </dev/null >> "$log" 2>&1 9>&- ||
                fn_note "nxmod ondemand: wifi admission returned nonzero"
        fi
        NXMOD_ONDEMAND=1 NX300M_AUTO_START=0 \
            /bin/sh "$ROOT/mfw-services.sh" </dev/null >> "$log" 2>&1 9>&- || rc=$?
        rc=${rc:-0}
        if [ "$rc" -ne 0 ] || ! record_alive; then
            printf 'failed rc=%s at %s\n' "$rc" "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" > "$failure"
            fn_note "nxmod ondemand: service entry failed rc=$rc"
            printf 'NXMOD start failed rc=%s; stock menu remains available\n' "$rc" >&2
            continue
        fi
        rm -f "$failure"
        fn_note "nxmod ondemand: service ready pid=$REC_PID"
    fi
    # Open the existing system-settings page, not a new panel. The executable
    # and menu live in the running RAM copy; preferences stay on the SD source
    # root so toggling auto-start from this page survives the next boot.
    if [ -x "$ROOT/bin/nxui.arm" ] && [ -r "$ROOT/mfw-panel.sh" ]; then
        NX300M_MOD_ROOT=$ROOT NX_STATE_DIR=$STATE \
            NX300M_MOD_SOURCE_ROOT=$source_root DISPLAY=${DISPLAY:-:0} \
            LD_PRELOAD= LD_AUDIT= /bin/sh "$ROOT/mfw-panel.sh" settings \
            </dev/null >> "$log" 2>&1 9>&- &
        fn_note 'nxmod ondemand: system settings page requested'
    else
        fn_note 'nxmod ondemand: RAM panel missing; service remains running'
    fi
    # A confirm during a slow service start is one user intent, not a queue of
    # panels. Drain both stable request paths after this round.
    rm -f "$request" "$request_alt" || :
done
