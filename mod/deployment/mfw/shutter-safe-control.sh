#!/bin/sh
# Acknowledge P/A Auto ISO safe-shutter changes, never a marker alone.
# Usage:
#   shutter-safe-control.sh <0|1|2|3|4|5|read>
# 0=off, 1=1/60, 2=1/125, 3=1/250, 4=1/500, 5=equivalent focal length.
#
# Two live owners, checked in order:
#   1. the shutter_safe.so preload bridge (/var/run request protocol);
#   2. the RAM blob installed on demand by bin/shutter_safe_ram.arm
#      (pure MFW: the app is already running and is never restarted).
# The RAM installer refuses while the preload bridge owns the calls,
# so the two paths can never adjust the same AE result twice.
# Both print the same response line:
#   id code choice threshold_tv16 threshold_us equiv_mm calls adjusted capped last_tv
set -eu
set -f
command=${1:-}
operation=1
requested=0
case "$command" in
    read) operation=0 ;;
    0|1|2|3|4|5) requested=$command ;;
    *) exit 64 ;;
esac
root=${NX300M_MOD_ROOT:-$(dirname "$0")}

validate_line() {
    set -- $line
    [ "$#" -eq 10 ] || { echo "shutter-safe response format invalid" >&2; exit 70; }
    [ "${2:-}" = 0 ] || { echo "shutter-safe bridge returned ${2:-invalid}" >&2; exit 1; }
    choice=$3; tv16=$4; microseconds=$5; equiv_mm=$6
    case "$choice" in 0|1|2|3|4|5) ;; *) echo "shutter-safe readback invalid" >&2; exit 70 ;; esac
    if [ "$operation" = 1 ] && [ "$choice" != "$requested" ]; then
        echo "shutter-safe readback mismatch" >&2; exit 70
    fi
    case "$choice" in
        0) [ "$tv16" = 0 ] && [ "$microseconds" = 0 ] || { echo "shutter-safe off readback invalid" >&2; exit 70; } ;;
        1) [ "$tv16" = 94 ] && [ "$microseconds" = 17039 ] || { echo "shutter-safe readback mismatch" >&2; exit 70; } ;;
        2) [ "$tv16" = 111 ] && [ "$microseconds" = 8158 ] || { echo "shutter-safe readback mismatch" >&2; exit 70; } ;;
        3) [ "$tv16" = 127 ] && [ "$microseconds" = 4079 ] || { echo "shutter-safe readback mismatch" >&2; exit 70; } ;;
        4) [ "$tv16" = 143 ] && [ "$microseconds" = 2039 ] || { echo "shutter-safe readback mismatch" >&2; exit 70; } ;;
        5)
            if [ "$tv16" = -1000000 ]; then
                [ "$equiv_mm" = 0 ] || { echo "shutter-safe focal readback invalid" >&2; exit 70; }
            else
                [ "$equiv_mm" -ge 1 ] && [ "$equiv_mm" -le 32767 ] &&
                [ "$tv16" -ge -80 ] && [ "$tv16" -le 320 ] ||
                    { echo "shutter-safe focal readback invalid" >&2; exit 70; }
            fi ;;
    esac
    printf '%s\n' "$line"
}

prefix=nx300m-shutter-safe
bridge_ready=0
owner=
ready=/var/run/$prefix-ready
if [ -f "$ready" ] && [ ! -L "$ready" ]; then
    IFS= read -r owner < "$ready" || owner=
    case "$owner" in
        ''|*[!0-9]*) owner= ;;
        *)
            if [ "$owner" -gt 1 ] && kill -0 "$owner" 2>/dev/null &&
               [ "$(readlink "/proc/$owner/exe" 2>/dev/null)" = /usr/bin/di-camera-app-nx300 ] &&
               grep -q 'shutter_safe\.so' "/proc/$owner/maps" 2>/dev/null; then
                bridge_ready=1
            fi ;;
    esac
fi

if [ "$bridge_ready" = 1 ]; then
    cd /var/run
    exec 9> "$prefix-lock"
    lock_attempt=0
    while ! flock -n 9; do
        lock_attempt=$((lock_attempt + 1))
        [ "$lock_attempt" -lt 40 ] || { echo "shutter-safe control is busy" >&2; exit 75; }
        sleep 0.05
    done
    now=$(date +%s)
    id=$(( (now + $$) % 2147483646 + 1 ))
    expires=$((now + 6))
    printf '%s %s %s %s\n' "$id" "$expires" "$operation" "$requested" > "$prefix-request.tmp"
    mv "$prefix-request.tmp" "$prefix-request"
    attempt=0
    while [ "$attempt" -lt 180 ]; do
        if [ -f "$prefix-response" ]; then
            line=$(cat "$prefix-response")
            set -- $line
            if [ "${1:-}" = "$id" ]; then
                validate_line
                exit 0
            fi
        fi
        kill -0 "$owner" 2>/dev/null || { echo "camera app exited during shutter-safe request" >&2; exit 69; }
        sleep 0.05
        attempt=$((attempt + 1))
    done
    echo "shutter-safe response timed out" >&2
    exit 124
fi

# Pure MFW: install or update the RAM blob in the running app, then
# read its acknowledged config back through the same 10-field line.
helper=$root/bin/shutter_safe_ram.arm
if [ -f "$helper" ] && [ ! -L "$helper" ] && [ -x "$helper" ]; then
    if [ "$operation" = 1 ]; then
        ram_try=0
        while :; do
            "$helper" "$requested" >/dev/null && break
            rc=$?
            [ "$rc" = 4 ] || exit "$rc"
            ram_try=$((ram_try + 1))
            [ "$ram_try" -lt 5 ] || exit "$rc"
            sleep 0.2
        done
    fi
    if [ "$operation" = 1 ] && [ "$requested" = 5 ]; then
        # Entering equivalent focal length clears the snapshot in the
        # installer and the blob refreshes it on its next main-loop poll;
        # wait briefly for that refresh instead of returning a stale/invalid
        # focal readback on the first status.
        ram_try=0
        while :; do
            line=$("$helper" status) || exit 69
            set -- $line
            if [ "$#" -eq 10 ] && [ "${2:-}" = 0 ] && [ "${3:-}" = 5 ] &&
               [ "${4:-}" != -1000000 ]; then
                break
            fi
            ram_try=$((ram_try + 1))
            [ "$ram_try" -lt 30 ] || break
            sleep 0.05
        done
    else
        line=$("$helper" status) || exit 69
    fi
    validate_line
    exit 0
fi

echo "shutter-safe bridge is not ready and no RAM helper is installed" >&2
exit 69
