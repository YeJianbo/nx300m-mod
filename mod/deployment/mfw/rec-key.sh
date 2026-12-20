#!/bin/sh
# K01 REC-remap control actions, dispatched by nx-remote-controller's
# rec_key helper (mod/metol/remote/rec_key.h) and usable standalone.
#
#   preview-toggle    delegate to panel-actions.sh preview-toggle
#                     (the proven LUT live-preview switch; same staged
#                     directory, NX300M_MOD_SOURCE_* env preserved)
#   af-centre         delegate to focus_ctl centre (stock OK -> AF
#                     selection state 10 -> stock Custom reset -> stock
#                     OK confirm, every step state-verified)
#   mf-zoom           delegate to focus_ctl mf-zoom (stock OK press;
#                     adapter branch toggles UI_Set_Liveview_Enlarge,
#                     selection branch is confirm-exited untouched)
#   raw-jpeg-toggle   flip the stock still quality between JPEG-only and
#                     RAW+JPEG at the same JPEG grade
#   raw-jpeg-on       ensure a RAW variant (JPEG grade preserved)
#   raw-jpeg-off      ensure a JPEG-only variant (grade preserved;
#                     RAW-only quality 3 falls back to JPEG normal 2)
#   quality-status    print quality=<0..6> raw=<0|1>
#   status            quality-status plus the bound REC actions and the
#                     back-focus enabled-file presence
#   back-focus-press|back-focus-release|back-focus-status
#                     delegate to back-focus-control.sh press|release|
#                     status (resolved next to this script; the camera
#                     stages it as mfw-back-focus-control.sh, the repo
#                     name back-focus-control.sh is accepted too).
#                     The REC helper's serializer worker issues press
#                     on the physical press edge and release on the
#                     release edge, strictly in order; these actions
#                     are also usable standalone.
#
# RAW path (verified against the stock 1.15 ELF): APPPREF_QUALITY is
# pref group 1 offset 0x5c (`prefman info 1`). DB capture menu 14 reads
# it; UI_Set_Attr_Quality maps values 0..6 to record formats
# 0x30001/0x30002/0x30003 (JPEG grades), 0x30000 (RAW only) and
# 0x30004/0x30005/0x30006 (RAW+JPEG at the same three grades), so the
# toggle pairs are 0<->4, 1<->5, 2<->6 and 3 is RAW-only. Writes go
# through the stock prefman CLI exactly like manual_lens_release.sh:
# timeout, failure-string rejection (stock prefman can exit 0 after a
# shared-memory error), readback verification. `prefman save` is never
# called, matching the in-tree preference scripts.
#
# Live apply: after a verified change this writes an atomic nonce file
# /var/run/nx300m-rec-quality-request. When ui_mod.so is loaded, its key
# bridge consumes the nonce on the next stock key event and calls the
# stock UI_Load_Image_Quality_Value(), which re-reads the preference and
# re-applies the capture format immediately. Without ui_mod.so the
# preference still applies at the stock reload points (liveview entry,
# QView exit, file-write callback). Staging must ship this script as
# mfw-rec-key.sh next to mfw-panel-actions.sh.
#
# Environment overrides (camera defaults in brackets):
#   NX_REC_PREFMAN        [/usr/bin/prefman]
#   NX_REC_TIMEOUT_BIN    [timeout -t 3; GNU-style override for host tests]
#   NX_FOCUS_CTL          [focus_ctl binary override for host tests]
#   NX_REC_QUALITY_REQUEST[/var/run/nx300m-rec-quality-request]
#   NX_REC_STATE_DIR      [<data>/.state]
#   NX_BACK_FOCUS_CONTROL [override path to back-focus-control.sh]
#   NX_REC_BF_ENABLED_FILE[/var/run/nx300m-back-focus-enabled]
#   NX300M_MOD_ROOT       [/mnt/mmc/nx300m-mod]
#   NX300M_MOD_SOURCE_ROOT[<data root passed to panel-actions.sh>]
# Exit codes: 0 ok, 64 usage, 69 unavailable, 1 failure.
set -u
PATH=/bin:/usr/bin:/sbin:/usr/sbin
export PATH

action=${1:-status}
[ "$#" -le 1 ] || exit 64
case $action in
    preview-toggle|af-centre|af-center|mf-zoom|raw-jpeg-toggle|raw-jpeg-on|raw-jpeg-off|quality-status|status|back-focus-press|back-focus-release|back-focus-status) ;;
    *) echo 'usage: rec-key.sh [preview-toggle|af-centre|mf-zoom|raw-jpeg-toggle|raw-jpeg-on|raw-jpeg-off|quality-status|status|back-focus-press|back-focus-release|back-focus-status]' >&2; exit 64 ;;
esac

ROOT=${NX300M_MOD_ROOT:-/mnt/mmc/nx300m-mod}
DATA=${NX300M_MOD_SOURCE_ROOT:-$ROOT}
STATE_DIR=${NX_REC_STATE_DIR:-$DATA/.state}
PREFMAN=${NX_REC_PREFMAN:-/usr/bin/prefman}
QUALITY_REQUEST=${NX_REC_QUALITY_REQUEST:-/var/run/nx300m-rec-quality-request}
BF_ENABLED_FILE=${NX_REC_BF_ENABLED_FILE:-/var/run/nx300m-back-focus-enabled}

script_dir() {
    _dir=$(CDPATH= cd -- "$(dirname -- "$0")" 2>/dev/null && pwd) || return 1
    printf '%s\n' "$_dir"
}

focus_ctl_path() {
    if [ -n "${NX_FOCUS_CTL:-}" ] && [ -x "$NX_FOCUS_CTL" ]; then
        printf '%s\n' "$NX_FOCUS_CTL"; return 0
    fi
    _dir=$(script_dir) || return 1
    for _cand in "$ROOT/bin/focus_ctl.arm" "$_dir/bin/focus_ctl.arm" "$_dir/focus_ctl.arm"; do
        if [ -x "$_cand" ]; then printf '%s\n' "$_cand"; return 0; fi
    done
    return 1
}
delegate_focus() {
    _bin=$(focus_ctl_path) || { echo 'focus_ctl=unavailable' >&2; return 69; }
    exec "$_bin" "$1"
}

delegate_back_focus() {
    _op=$1
    if [ -n "${NX_BACK_FOCUS_CONTROL:-}" ]; then
        if [ -r "$NX_BACK_FOCUS_CONTROL" ] && [ ! -L "$NX_BACK_FOCUS_CONTROL" ]; then
            exec /bin/sh "$NX_BACK_FOCUS_CONTROL" "$_op"
        fi
        echo 'back-focus-control=unavailable' >&2; return 69
    fi
    _dir=$(script_dir) || { echo 'rec-key: cannot resolve script directory' >&2; return 69; }
    for _cand in "$_dir/mfw-back-focus-control.sh" "$_dir/back-focus-control.sh"; do
        if [ -r "$_cand" ] && [ ! -L "$_cand" ]; then
            exec /bin/sh "$_cand" "$_op"
        fi
    done
    echo 'rec-key: back-focus-control.sh unavailable' >&2
    return 69
}

delegate_preview() {
    _dir=$(script_dir) || { echo 'rec-key: cannot resolve script directory' >&2; return 69; }
    for _cand in "$_dir/mfw-panel-actions.sh" "$_dir/panel-actions.sh"; do
        if [ -r "$_cand" ] && [ ! -L "$_cand" ]; then
            exec /bin/sh "$_cand" preview-toggle
        fi
    done
    echo 'rec-key: panel-actions.sh unavailable' >&2
    return 69
}

have_timeout() {
    # Camera default is BusyBox `timeout -t`; NX_REC_TIMEOUT_BIN overrides
    # for host tests with GNU timeout (`timeout SECS cmd`).
    if [ -n "${NX_REC_TIMEOUT_BIN:-}" ]; then
        [ -x "$NX_REC_TIMEOUT_BIN" ] || command -v "$NX_REC_TIMEOUT_BIN" >/dev/null 2>&1
    else
        command -v timeout >/dev/null 2>&1
    fi
}
run_prefman() {
    # Preserve output and never trust the exit code alone (see
    # manual_lens_release.sh): a shared-memory failure can still exit 0.
    if [ -n "${NX_REC_TIMEOUT_BIN:-}" ]; then
        output=$("$NX_REC_TIMEOUT_BIN" 3 "$PREFMAN" "$@" 2>&1) || {
            printf '%s\n' "$output" >&2; return 1; }
    else
        output=$(timeout -t 3 "$PREFMAN" "$@" 2>&1) || {
            printf '%s\n' "$output" >&2; return 1; }
    fi
    case $output in *[Ff][Aa][Ii][Ll]*|*[Ee][Rr][Rr][Oo][Rr]*)
        printf '%s\n' "$output" >&2; return 1 ;;
    esac
}

read_quality() {
    run_prefman get 1 0x5c l || return 1
    value=$(printf '%s\n' "$output" | sed -n \
        's/^[[:space:]]*value[[:space:]]*=[[:space:]]*\(-\{0,1\}[0-9][0-9]*\)[[:space:]]*(.*/\1/p')
    case $value in
        0|1|2|3|4|5|6) ;;
        *) printf 'invalid quality preference response: %s\n' "$output" >&2; return 1 ;;
    esac
}

raw_of() {
    case $1 in 3|4|5|6) printf '1\n' ;; *) printf '0\n' ;; esac
}
raw_on_value() {
    case $1 in
        0) printf '4\n' ;; 1) printf '5\n' ;; 2) printf '6\n' ;;
        3|4|5|6) printf '%s\n' "$1" ;;
        *) return 1 ;;
    esac
}
raw_off_value() {
    case $1 in
        4) printf '0\n' ;; 5) printf '1\n' ;; 6) printf '2\n' ;;
        3) printf '2\n' ;;
        0|1|2) printf '%s\n' "$1" ;;
        *) return 1 ;;
    esac
}

request_reload() {
    # Atomic nonce write for the ui_mod key bridge (tmp + rename in the
    # same directory, like interval_power.sh). Best effort: the
    # preference is already verified persistent, so a failed request
    # only defers the live apply to the next stock reload point.
    # Use only the integer seconds field of /proc/uptime (never the
    # concatenated fraction, which exceeds 32 bits after ~500 s) and
    # keep the mixed value within 31 bits.
    _up=
    IFS=' .' read -r _up _rest < /proc/uptime 2>/dev/null || _up=
    case ${_up:-} in ''|*[!0-9]*) _up=$(date +%s) ;; esac
    _nonce=$(( (_up % 2147418112 + ($$ % 65536)) % 2147483646 + 1 ))
    _tmp="$QUALITY_REQUEST.tmp.$$"
    if printf '%s\n' "$_nonce" > "$_tmp" 2>/dev/null; then
        mv "$_tmp" "$QUALITY_REQUEST" 2>/dev/null || rm -f "$_tmp"
    fi
    return 0
}

print_quality() {
    printf 'quality=%s raw=%s\n' "$value" "$(raw_of "$value")"
}

print_bound_action() {
    _name=$1; _file="$STATE_DIR/$2"; _fallback=$3; _val=
    if [ -f "$_file" ] && [ ! -L "$_file" ]; then
        IFS= read -r _val < "$_file" || _val=
    fi
    case $_val in
        stock|none|preview|raw-jpeg|record|af-on|af-centre|af-center|mf-zoom) ;;
        *) _val=$_fallback ;;
    esac
    printf '%s=%s\n' "$_name" "$_val"
}

case $action in
    preview-toggle)
        delegate_preview ;;
    af-centre|af-center)
        delegate_focus centre ;;
    mf-zoom)
        delegate_focus mf-zoom ;;
    back-focus-press)
        delegate_back_focus press ;;
    back-focus-release)
        delegate_back_focus release ;;
    back-focus-status)
        delegate_back_focus status ;;
    quality-status|status)
        [ -x "$PREFMAN" ] || { echo 'stock prefman is unavailable' >&2; exit 69; }
        have_timeout || { echo 'stock timeout is unavailable' >&2; exit 69; }
        read_quality || exit 1
        print_quality
        if [ "$action" = status ]; then
            print_bound_action rec_short panel-key-rec-short stock
            print_bound_action rec_double panel-key-rec-double stock
            print_bound_action rec_long panel-key-rec-long stock
            if focus_ctl_path >/dev/null; then echo 'focus_ctl=available'; else echo 'focus_ctl=unavailable'; fi
            if [ -f "$BF_ENABLED_FILE" ] && [ ! -L "$BF_ENABLED_FILE" ]; then echo 'back_focus_enabled_file=present'; else echo 'back_focus_enabled_file=absent'; fi
        fi ;;
    raw-jpeg-toggle|raw-jpeg-on|raw-jpeg-off)
        [ -x "$PREFMAN" ] || { echo 'stock prefman is unavailable' >&2; exit 69; }
        have_timeout || { echo 'stock timeout is unavailable' >&2; exit 69; }
        read_quality || exit 1
        before=$value
        case $action in
            raw-jpeg-on)  requested=$(raw_on_value "$before") || exit 1 ;;
            raw-jpeg-off) requested=$(raw_off_value "$before") || exit 1 ;;
            *)
                if [ "$(raw_of "$before")" = 1 ]; then
                    requested=$(raw_off_value "$before") || exit 1
                else
                    requested=$(raw_on_value "$before") || exit 1
                fi ;;
        esac
        if [ "$before" != "$requested" ]; then
            run_prefman set 1 0x5c l "$requested" || exit 1
            read_quality || exit 1
            [ "$value" = "$requested" ] || {
                printf 'quality preference readback differs: expected=%s actual=%s\n' "$requested" "$value" >&2
                exit 1
            }
            request_reload
        fi
        printf 'quality=%s raw=%s previous=%s\n' "$value" "$(raw_of "$value")" "$before" ;;
esac
