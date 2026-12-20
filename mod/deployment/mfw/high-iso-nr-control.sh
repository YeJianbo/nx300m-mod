#!/bin/sh
# Acknowledge high-ISO NR (N01) changes, never a marker alone.
# Usage:
#   high-iso-nr-control.sh <0|1|2|read|remove>
# 0=off, 1=mild (previous distinct YNR entry), 2=strong (two distinct
# entries down). read only reports; remove only drops the RAM hooks
# (the preload bridge, if loaded, is switched off instead).
#
# Two live owners, checked in order:
#   1. the high_iso_nr.so preload bridge (/var/run request protocol);
#   2. the RAM blob installed on demand by bin/high_iso_nr_ram.arm
#      (pure MFW: the app is already running and is never restarted).
# The RAM installer refuses while the preload bridge owns the calls,
# so the two paths can never lower the same YNR index twice.
# Both print the same response line:
#   id code level cap_calls cap_adjusted prev_calls prev_adjusted generation pid
# RAM status uses id 0 (it is a direct config readback, not a request).
set -eu
set -f
command=${1:-}
operation=1
requested=0
remove=0
case "$command" in
    read) operation=0 ;;
    remove) operation=0; remove=1 ;;
    0|1|2) requested=$command ;;
    *) exit 64 ;;
esac
root=${NX300M_MOD_ROOT:-$(dirname "$0")}

validate_line() {
    set -- $line
    [ "$#" -eq 9 ] || { echo "high-iso-nr response format invalid" >&2; exit 70; }
    [ "${2:-}" = 0 ] || { echo "high-iso-nr bridge returned ${2:-invalid}" >&2; exit 1; }
    level=$3
    case "$level" in 0|1|2) ;; *) echo "high-iso-nr readback invalid" >&2; exit 70 ;; esac
    if [ "$operation" = 1 ] && [ "$level" != "$requested" ]; then
        echo "high-iso-nr readback mismatch" >&2; exit 70
    fi
    if [ "$remove" = 1 ] && [ "$level" != 0 ]; then
        echo "high-iso-nr remove readback invalid" >&2; exit 70
    fi
    printf '%s\n' "$line"
}

prefix=nx300m-highiso-nr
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
               grep -q 'high_iso_nr\.so' "/proc/$owner/maps" 2>/dev/null; then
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
        [ "$lock_attempt" -lt 40 ] || { echo "high-iso-nr control is busy" >&2; exit 75; }
        sleep 0.05
    done
    now=$(date +%s)
    id=$(( (now + $$) % 2147483646 + 1 ))
    expires=$((now + 6))
    if [ "$remove" = 1 ]; then
        req_op=0; req_level=0
    elif [ "$operation" = 1 ]; then
        req_op=1; req_level=$requested
        [ "$requested" != 0 ] || req_op=0
    else
        req_op=2; req_level=0
    fi
    printf '%s %s %s %s\n' "$id" "$expires" "$req_op" "$req_level" > "$prefix-request.tmp"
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
        kill -0 "$owner" 2>/dev/null || { echo "camera app exited during high-iso-nr request" >&2; exit 69; }
        sleep 0.05
        attempt=$((attempt + 1))
    done
    echo "high-iso-nr response timed out" >&2
    exit 124
fi

# Pure MFW: install or update the RAM blob in the running app, then
# read its acknowledged config back through the same 9-field line.
helper=$root/bin/high_iso_nr_ram.arm
if [ -f "$helper" ] && [ ! -L "$helper" ] && [ -x "$helper" ]; then
    if [ "$remove" = 1 ]; then
        "$helper" remove >/dev/null || exit 69
    elif [ "$operation" = 1 ]; then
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
    line=$("$helper" status) || exit 69
    validate_line
    exit 0
fi

echo "high-iso-nr bridge is not ready and no RAM helper is installed" >&2
exit 69
