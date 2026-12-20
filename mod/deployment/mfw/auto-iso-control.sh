#!/bin/sh
# Acknowledge Auto ISO ceiling changes, never a preference file alone.
# Usage:
#   auto-iso-control.sh <3200|6400|12800|25600|read>
#
# Two live owners, checked in order:
#   1. the exposure_controls.so preload bridge (/var/run request
#      protocol, via camera_control.sh auto-iso);
#   2. the RAM blob installed on demand by bin/auto_iso_ram.arm
#      (pure MFW: the app is already running and is never restarted).
# The RAM installer refuses while the preload bridge owns
# SetParameter, so the two paths can never rewrite parameter 37 twice.
# Both print the exposure bridge's response line:
#   id code before actual applied notified ae_mask ae_iso_setting
#   ae_iq_max ae_mode ae_sysinfo_max ae_current_sv stock_actual
#   extended_ready ae_capture_mode
# A set succeeds only when the effective code in field 4 matches the
# request and, on 15-field responses, field 9 holds the real IQ
# parameter 37 value while field 13 holds the stock UserData value
# (003b000e for 3200, 003b000f otherwise; the extended codes
# 003b0010/11 are never accepted there).
set -eu
set -f
command=${1:-}
operation=1
requested=0
case "$command" in
    read) operation=0 ;;
    3200|6400|12800|25600) requested=$command ;;
    *) exit 64 ;;
esac
root=${NX300M_MOD_ROOT:-$(dirname "$0")}

validate_line() {
    set -- $line
    case "$#" in 6|12|14|15) ;; *) echo "auto-iso response format invalid" >&2; exit 70 ;; esac
    [ "${2:-}" = 0 ] || { echo "auto-iso bridge returned ${2:-invalid}" >&2; exit 1; }
    if [ "$operation" = 1 ]; then
        case "${4:-}" in 003b000e|003b000f|003b0010|003b0011) ;; *) echo "auto-iso readback invalid" >&2; exit 70 ;; esac
        case "$requested" in
            3200) want_raw=003b000e; want_stock=003b000e ;;
            6400) want_raw=003b000f; want_stock=003b000f ;;
            12800) want_raw=003b0010; want_stock=003b000f ;;
            25600) want_raw=003b0011; want_stock=003b000f ;;
        esac
        [ "$4" = "$want_raw" ] || { echo "auto-iso readback mismatch" >&2; exit 70; }
        if [ "$#" -eq 15 ]; then
            [ "$9" = "$requested" ] || { echo "auto-iso IQ readback mismatch" >&2; exit 70; }
            [ "${13}" = "$want_stock" ] || { echo "auto-iso stock preference readback mismatch" >&2; exit 70; }
        fi
    elif [ "$#" -eq 15 ]; then
        # Read-only, 15 fields: field 4 must name the real IQ parameter
        # 37 value in field 9 -- all sixteen stock codes (auto_iso_stock_max
        # in runtime/auto_iso_ram_blob.c) plus the two extended codes.
        # The legacy extended trajectory (stock code 003b000f while IQ
        # still holds 12800/25600) stays legal; any other pairing is a
        # contradictory read-back. 6/12/14-field lines keep the
        # original four-code contract below (no IQ field to check).
        case "${4:-}" in
            003b0000) read_iq=125 ;;
            003b0001) read_iq=160 ;;
            003b0002) read_iq=200 ;;
            003b0003) read_iq=250 ;;
            003b0004) read_iq=320 ;;
            003b0005) read_iq=400 ;;
            003b0006) read_iq=500 ;;
            003b0007) read_iq=640 ;;
            003b0008) read_iq=800 ;;
            003b0009) read_iq=1000 ;;
            003b000a) read_iq=1250 ;;
            003b000b) read_iq=1600 ;;
            003b000c) read_iq=2000 ;;
            003b000d) read_iq=2500 ;;
            003b000e) read_iq=3200 ;;
            003b000f) read_iq=6400 ;;
            003b0010) read_iq=12800 ;;
            003b0011) read_iq=25600 ;;
            *) echo "auto-iso readback invalid" >&2; exit 70 ;;
        esac
        if [ "$9" != "$read_iq" ] &&
           { [ "$4" != 003b000f ] || { [ "$9" != 12800 ] && [ "$9" != 25600 ]; }; }; then
            echo "auto-iso IQ readback mismatch" >&2; exit 70
        fi
    else
        case "${4:-}" in 003b000e|003b000f|003b0010|003b0011) ;; *) echo "auto-iso readback invalid" >&2; exit 70 ;; esac
    fi
    printf '%s\n' "$line"
}

prefix=nx300m-exposure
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
               grep -q 'exposure_controls\.so' "/proc/$owner/maps" 2>/dev/null; then
                bridge_ready=1
            fi ;;
    esac
fi

if [ "$bridge_ready" = 1 ]; then
    control=$root/camera_control.sh
    [ -f "$control" ] && [ ! -L "$control" ] || { echo "camera_control.sh not in install directory" >&2; exit 69; }
    if [ "$operation" = 1 ]; then
        line=$(/bin/sh "$control" auto-iso "$requested") || exit $?
    else
        line=$(/bin/sh "$control" auto-iso-read) || exit $?
    fi
    validate_line
    exit 0
fi

# Pure MFW: install or reuse the RAM blob, then let its main-loop poll
# apply the ceiling and read the real IQ/UserData values back.
helper=$root/bin/auto_iso_ram.arm
if [ -f "$helper" ] && [ ! -L "$helper" ] && [ -x "$helper" ]; then
    if [ "$operation" = 1 ]; then
        ram_try=0
        while :; do
            if line=$("$helper" "$requested"); then
                break
            else
                rc=$?
            fi
            [ "$rc" = 4 ] || exit "$rc"
            ram_try=$((ram_try + 1))
            [ "$ram_try" -lt 5 ] || exit "$rc"
            sleep 0.2
        done
    else
        line=$("$helper" status) || exit 69
    fi
    validate_line
    exit 0
fi

echo "exposure bridge is not ready and no RAM helper is installed" >&2
exit 69
